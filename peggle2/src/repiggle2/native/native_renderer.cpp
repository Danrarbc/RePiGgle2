// RePiGgle2 native renderer: Vulkan implementation. See native_renderer.h.
//
// Two frame slots (command buffer, fence, descriptor pools): a submit doesn't
// wait for the GPU, so the game records frame N+1 while the GPU draws frame N.
// Staging and vertex memory are rings shared by the slots; an allocation that
// would overwrite memory the other slot's submission still reads waits for it.
// Conservative barriers; dedicated allocations.
// It only has to match what the game draws, and the Pi's V3DV limits are
// respected from the start: no bindless, no descriptor indexing, no geometry
// or tessellation, 160 bytes of push constants, dynamic rendering.
//
// Environment:
//   REPIGGLE2_NATIVE_DUMP_EVERY  write the frame as a PPM every N frames
//                                (default 0 = off; at most 40 files)
//   REPIGGLE2_NATIVE_HALF_PIXEL  1 (default) shifts by half a pixel so the
//                                game's D3D9-style -0.5 offsets land on
//                                pixel edges; 0 turns it off
//   REPIGGLE2_NATIVE_DXT_SWAP    byte order for DXT5 atlas data: 0 as stored
//                                (default), 1 swap bytes in 16-bit units,
//                                2 swap bytes in 32-bit units
//   REPIGGLE2_NATIVE_NO_BC=1     decode DXT5 to RGBA8 on the CPU even when the
//                                device can sample BC3 (always the case in
//                                present mode: the SDK's device has BC off)
//   REPIGGLE2_NATIVE_ETC2        1 (default) transcodes DXT5 to ETC2 where the
//                                device samples ETC2 but not BC3 (the Pi): a
//                                quarter of the memory of RGBA8; 0 turns it off
//   REPIGGLE2_NATIVE_TEXCACHE    keep transcoded ETC2 textures on disk: a folder,
//                                or "on" for the default one (default off: see
//                                DefaultEtc2CacheDir)
//   REPIGGLE2_NATIVE_CLEAR_LOAD  1 (default): a pass that starts with a clear
//                                clears as it loads (no read of the old
//                                contents); 0 loads and then clears
//   REPIGGLE2_NATIVE_DIRECT_PRESENT  1 (default): when the game never samples
//                                the frame's resolve address, present straight
//                                from the render target and skip the copy
//   REPIGGLE2_NATIVE_DRAWLIST_FRAME  log every draw of this frame (default 0 = off)
//   REPIGGLE2_NATIVE_SKIP_UNCHANGED  1 (default): a pass the game resolves into a
//                                texture is held back until the resolve, and
//                                skipped (with the resolve) when everything it
//                                uses is the same as last time; 0 turns it off
//   REPIGGLE2_NATIVE_STATS_FRAMES  log fps, draws, GPU time and uploads every
//                                N frames (default 0 = off)
//   REPIGGLE2_NATIVE_TEX_BUDGET_MB  texture memory to keep (default 1/8 of
//                                RAM); textures not drawn recently are freed
//                                past it, and ones unused for 1800 frames
//                                while over 3/4 of it

#include "native_renderer.h"
#include "../thread_dump.h"
#include "texture_transcode.h"

#include <chrono>
#include <cmath>

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <unistd.h>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace repiggle2::native {
namespace {

// SPIR-V generated at build time from shaders/*.{vert,frag}.
#include "sprite_vert.h"
#include "sprite_tex_frag.h"
#include "sprite_color_frag.h"
#include "video_vert.h"
#include "video_frag.h"
#include "present_vert.h"
#include "present_frag.h"
#include "dxt5_decode_comp.h"

// Log lines are written by a thread of their own: the renderer runs on the
// game's main thread, and a write to the log (on the Pi, an SD card) can
// block for a long time; a 700 KB screenshot write held a frame back for
// ~140 ms. Lines still queued at exit are written then.
class LogWriter {
 public:
  static LogWriter& Get() {
    static LogWriter* w = new LogWriter();  // never destroyed: logging may run during exit
    return *w;
  }
  void Push(std::string line) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (queue_.size() >= 4096) {
        ++dropped_;
        return;
      }
      queue_.push_back(std::move(line));
    }
    cv_.notify_one();
  }
  void Drain() {
    std::vector<std::string> lines;
    size_t dropped;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      lines.swap(queue_);
      dropped = dropped_;
      dropped_ = 0;
    }
    if (lines.empty() && !dropped) return;
    std::lock_guard<std::mutex> write_lock(write_mutex_);  // keep lines in order
    for (const std::string& l : lines) std::fputs(l.c_str(), stdout);
    if (dropped) std::printf("[RP2-NATIVE] (%zu log lines dropped: the log fell behind)\n", dropped);
    std::fflush(stdout);
  }

 private:
  LogWriter() {
    std::thread([this] {
      for (;;) {
        {
          std::unique_lock<std::mutex> lock(mutex_);
          cv_.wait(lock, [this] { return !queue_.empty() || dropped_; });
        }
        Drain();
      }
    }).detach();
    std::atexit([] { LogWriter::Get().Drain(); });
  }
  std::mutex mutex_, write_mutex_;
  std::condition_variable cv_;
  std::vector<std::string> queue_;
  size_t dropped_ = 0;
};

void Log(const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  std::string line = "[RP2-NATIVE] ";
  line += buf;
  line += '\n';
  LogWriter::Get().Push(std::move(line));
}

// Logs a message once per distinct key.
void LogOnce(const std::string& key, const char* fmt, ...) {
  static std::unordered_set<std::string> seen;
  if (!seen.insert(key).second) return;
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Log("%s", buf);
}

int EnvInt(const char* name, int fallback) {
  const char* e = std::getenv(name);
  return (e && *e) ? std::atoi(e) : fallback;
}

// Staging: a 4096x4096 atlas has to fit. As RGBA8 (CPU decode) that's 64 MB;
// as ETC2 or BC3 blocks 16 MB, so the ring can be much smaller.
constexpr VkDeviceSize kStagingSizeRgba = 80ull << 20;
constexpr VkDeviceSize kStagingSizeBlocks = 24ull << 20;
// A frame's vertices are a few hundred KB.
constexpr VkDeviceSize kVertexSize = 8ull << 20;
constexpr uint32_t kMaxSetsPerFrame = 8192;
constexpr uint32_t kMaxDecodesPerFrame = 256;  // GPU DXT5 decodes between submits
constexpr uint32_t kPushSize = 160;
constexpr int kMaxDumps = 40;

struct Buffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  uint8_t* map = nullptr;
  VkDeviceSize size = 0;
};

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint32_t width = 0, height = 0;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  // Render targets: the size the game asked for, and the scale it's drawn
  // at (0.5: background targets, REPIGGLE2_NATIVE_HALF_BG; above 1: the
  // main frame target, REPIGGLE2_NATIVE_MAIN_SCALE).
  uint32_t guest_w = 0, guest_h = 0;
  float scale = 1.0f;
  uint32_t surface = 0;
};

struct TextureEntry {
  Image image;
  uint32_t object = 0;
  uint64_t content_hash = 0;
  uint64_t uploaded_frame = ~0ull;
  uint64_t used_frame = 0;   // last frame a draw sampled it
  uint32_t address = 0;      // guest memory it was uploaded from
  uint32_t data_bytes = 0;
};

// Texel memory of a texture image: RGBA8 4 bytes per texel; BC3, ETC2, R8 1.
uint64_t ImageBytes(const Image& im) {
  return uint64_t(im.width) * im.height * (im.format == VK_FORMAT_R8G8B8A8_UNORM ? 4 : 1);
}

struct PushBlock {
  float vs_c[16];
  float misc[4];
  float ps_c[20];
};
static_assert(sizeof(PushBlock) == kPushSize, "push block size");

uint64_t Fnv(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ull) {
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}

VkBlendFactor XenosBlendFactor(uint32_t f) {
  switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 4: return VK_BLEND_FACTOR_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 8: return VK_BLEND_FACTOR_DST_COLOR;
    case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_DST_ALPHA;
    case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 12: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 13: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 14: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    case 16: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return VK_BLEND_FACTOR_ONE;
  }
}

VkBlendOp XenosBlendOp(uint32_t op) {
  switch (op) {
    case 1: return VK_BLEND_OP_SUBTRACT;
    case 2: return VK_BLEND_OP_MIN;
    case 3: return VK_BLEND_OP_MAX;
    case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
  }
}

class VulkanRenderer final : public Renderer {
 public:
  bool Init(const ExternalDevice* external);
  ~VulkanRenderer() override = default;  // lives for the whole process

  void SetRenderTarget(uint32_t surface, uint32_t width, uint32_t height) override;
  void SetViewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h) override;
  void Clear(uint32_t flags, uint32_t argb) override;
  void Draw(const DrawDesc& d) override;
  void DrawNow(const DrawDesc& d);
  void ClearNow(uint32_t flags, uint32_t argb);
  void Resolve(uint32_t dest_address, uint32_t dest_w, uint32_t dest_h, bool is_frame) override;
  void EndFrame(const PresentTarget* target) override;
  bool HasFrame() const override { return front_address_ != 0; }
  void RequestScreenshot(const std::string& path) override {
    std::lock_guard<std::mutex> lock(shot_mutex_);
    shot_path_ = path;
  }
  void FrameSize(uint32_t* width, uint32_t* height) const override {
    NativeFrameSize(width, height);
  }

 private:
  // Setup helpers.
  bool CreateInstanceAndDevice();
  bool CreateFrameResources();
  bool CreatePipelineObjects();
  uint32_t FindMemoryType(uint32_t bits, VkMemoryPropertyFlags props);
  bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer* out);
  bool CreateImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, Image* out);
  void DestroyImage(Image* im);
  VkShaderModule Module(const uint32_t* code, size_t bytes);
  VkPipeline GetPipeline(PixelShader ps, uint32_t topology, uint32_t blend);
  VkPipeline GetPresentPipeline(VkFormat format);
  void RecordPresent(const PresentTarget& t);
  void QueueSubmit(const VkSubmitInfo& si);

  // Per-frame command flow.
  void BeginCmd();
  void Submit(bool dump, const std::string& shot = std::string());
  void DumpTexture(const TextureDesc& t, const uint8_t* src, uint32_t src_row);
  void SubmitAndWaitIdle();  // before destroying something recorded work may use
  void Flush();
  void WaitSlot(int i);       // wait for slot i's submission and reset its pools
  void WaitOtherSlots();
  void UseSlot(int i);
  using Range = std::pair<VkDeviceSize, VkDeviceSize>;  // [begin, end)
  bool RingAlloc(const Buffer& buf, VkDeviceSize* head, bool vertex_ring,
                 VkDeviceSize size, VkDeviceSize align, VkDeviceSize* offset);
  // area: the pass's render area (default the whole target); clear: start
  // the pass by clearing the area to this colour instead of loading it.
  void BeginRendering(const VkRect2D* area = nullptr, const VkClearColorValue* clear = nullptr);
  VkRect2D TargetRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) const;
  static bool Contains(const VkRect2D& outer, const VkRect2D& inner);
  void EndRendering();
  void Transition(Image& im, VkImageLayout layout);

  // Resources.
  // half: a half-size copy, for drawing into a half-resolution target.
  Image* GetTexture(const TextureDesc& t, bool half = false);
  bool UploadTexture(const TextureDesc& t, TextureEntry& e, bool half);
  // Guest pixels -> the current target's pixels.
  uint32_t Px(uint32_t v) const {
    return rt_ && rt_->scale != 1.0f ? uint32_t(std::lround(double(v) * rt_->scale)) : v;
  }
  float TargetScale(uint32_t surface, uint32_t width) const;
  bool Etc2Supported();
  bool StagingAlloc(VkDeviceSize size, VkDeviceSize* offset, VkDeviceSize align = 16);
  bool CreateDecodeObjects();
  bool RecordGpuDecode(const TextureDesc& t, Image& im, VkDeviceSize off, VkDeviceSize bytes);

  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice phys_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;  // own device only
  uint32_t queue_family_ = 0;
  bool external_ = false;
  ExternalDevice ext_;
  bool bc_ = false;  // upload DXT5 as BC3 (else decode to RGBA8)
  VkPhysicalDeviceMemoryProperties mem_props_{};
  PFN_vkCmdBeginRenderingKHR cmd_begin_rendering_ = nullptr;
  PFN_vkCmdEndRenderingKHR cmd_end_rendering_ = nullptr;

  struct Slot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkDescriptorPool decode_pool = VK_NULL_HANDLE;
    bool pending = false;          // submitted, fence not yet waited on
    VkQueryPool timestamps = VK_NULL_HANDLE;  // [0] start, then one per Mark()
    std::vector<uint8_t> marks;                // category of each interval
    std::vector<int16_t> mark_targets;         // render target id of a pass interval, else -1
    std::vector<Range> staging;    // ring memory its commands read
    std::vector<Range> vertices;
  };
  static constexpr int kSlots = 2;
  Slot slots_[kSlots];
  int cur_ = 0;
  VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
  // The current slot's objects (see UseSlot).
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;
  Buffer staging_, vertices_, readback_;
  VkDeviceSize staging_head_ = 0, vertex_head_ = 0;
  bool cmd_open_ = false;
  // Statistics, logged every kStatsFrames frames.
  uint64_t stat_passes_ = 0, stat_draws_ = 0, stat_submits_ = 0, stat_waits_ = 0;
  double stat_wait_ms_ = 0.0;
  double stat_gpu_ms_ = 0.0;      // GPU time of our command buffers (timestamps)
  // GPU time split by what ended each interval (see Mark).
  enum MarkCat : uint8_t { kMarkMainPass, kMarkOtherPass, kMarkResolve, kMarkUpload,
                           kMarkPresent, kMarkTail, kMarkCats };
  static constexpr uint32_t kMaxMarks = 48;
  double stat_cat_ms_[kMarkCats] = {};
  void Mark(MarkCat cat);
  uint64_t stat_gpu_samples_ = 0;
  double stat_upload_ms_ = 0.0;   // CPU time in texture uploads
  uint64_t stat_uploads_ = 0, stat_upload_bytes_ = 0;
  int stats_frames_ = 0;
  float timestamp_period_ns_ = 0.0f;  // 0: no timestamps
  uint64_t timestamp_mask_ = ~0ull;
  std::chrono::steady_clock::time_point stat_t0_ = std::chrono::steady_clock::now();

  VkSampler sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_sprite_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_video_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_sprite_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_video_ = VK_NULL_HANDLE;
  VkShaderModule mod_sprite_vert_ = VK_NULL_HANDLE, mod_sprite_tex_ = VK_NULL_HANDLE,
                 mod_sprite_color_ = VK_NULL_HANDLE, mod_video_vert_ = VK_NULL_HANDLE,
                 mod_video_frag_ = VK_NULL_HANDLE, mod_present_vert_ = VK_NULL_HANDLE,
                 mod_present_frag_ = VK_NULL_HANDLE;
  std::unordered_map<uint32_t, VkPipeline> present_pipelines_;  // key: format
  std::unordered_map<uint64_t, VkPipeline> pipelines_;

  Image white_, black_;
  std::unordered_map<uint64_t, TextureEntry> textures_;  // key: address, format, size
  uint64_t e_key_ = 0;  // key of the texture being uploaded (never evicted for itself)
  std::unordered_map<uint32_t, Image> resolved_;         // key: texture address
  std::unordered_map<uint32_t, Image> targets_;          // key: guest surface

  Image* rt_ = nullptr;
  bool rendering_ = false;
  VkRect2D pass_area_{};
  bool clear_load_ = true;
  bool direct_present_ = true;
  // Render-to-texture targets at least this wide are drawn at half
  // resolution (0: off). Their large DXT textures are sampled at half size.
  uint32_t half_bg_min_width_ = 640;
  // Targets found to hold the visible frame: never drawn at half resolution.
  std::unordered_set<uint32_t> no_half_surfaces_;
  float main_scale_ = 1.0f;  // targets 1280 or more wide
  bool half_textures_ = true;
  // REPIGGLE2_NATIVE_TEXTURE_LOG=1: a line for every texture upload (not just
  // the first per texture), with why it happened and how often that texture
  // has been uploaded, to find textures uploaded again and again.
  bool texture_log_ = false;
  std::unordered_map<uint64_t, uint32_t> upload_counts_;
  int present_filter_ = 1;  // 0 bilinear, 1 Catmull-Rom
  // Frame presented straight from a render target (direct present), else null.
  Image* front_rt_ = nullptr;
  uint32_t front_w_ = 0, front_h_ = 0;
  std::unordered_set<uint32_t> sampled_resolves_;  // resolve addresses the game samples
  uint64_t stat_clear_passes_ = 0, stat_copies_ = 0, stat_direct_ = 0;
  // Per render target statistics (index from TargetId).
  struct TargetStats {
    uint64_t passes = 0, draws = 0, blended = 0, verts = 0;
    uint64_t tex_dxt = 0, tex_resolved = 0, tex_r8 = 0, untextured = 0, video = 0;
    double pixels = 0.0;  // estimated pixels drawn (triangle areas)
    double gpu_ms = 0.0;
  };
  std::unordered_map<const Image*, int> target_ids_;
  std::vector<TargetStats> target_stats_;
  std::vector<std::string> target_names_;
  int TargetId(const Image* im);
  double EstimatePixels(const DrawDesc& d) const;
  uint64_t drawlist_frame_ = 0;

  // Held-back passes (REPIGGLE2_NATIVE_SKIP_UNCHANGED): the clears and draws
  // into a target that is resolved into a texture are kept, with a hash of
  // everything they use, until the resolve. If the hash matches the one that
  // produced the resolved image last time, nothing is recorded.
  struct CapturedOp {
    bool clear = false;
    uint32_t flags = 0, argb = 0;
    uint32_t vp_x = 0, vp_y = 0, vp_w = 0, vp_h = 0;
    DrawDesc d;
    std::vector<uint32_t> verts;
    uint64_t part[5] = {};  // hashes: header, vs_c, ps_c, vertices, textures
    double pixels = 0.0;    // estimated, when stats are on
  };
  // Per resolve address: the previous held-back pass's ops (for finding
  // what changed between frames), and per op index and part, how often it
  // differed from the previous frame.
  std::unordered_map<uint32_t, std::vector<CapturedOp>> prev_ops_;
  struct DiffCount {
    uint64_t compared = 0, differ[5] = {};
    double pixels = 0.0;
  };
  std::unordered_map<uint32_t, std::vector<DiffCount>> diff_counts_;
  void CompareWithPrevious(uint32_t dest);
  bool skip_unchanged_ = true;
  bool capturing_ = false;
  Image* capture_rt_ = nullptr;
  std::vector<CapturedOp> capture_ops_;
  uint64_t capture_hash_ = 0;
  std::unordered_set<const Image*> deferrable_;             // targets resolved into textures
  std::unordered_map<uint32_t, uint64_t> resolve_hash_;     // dest address -> pass hash
  std::unordered_map<uint32_t, uint64_t> resolve_version_;  // dest address -> times written
  uint64_t stat_held_ = 0, stat_skipped_ = 0;
  // Target -> hash of the held-back pass whose result it holds; erased by
  // anything else drawn into it. A pass is only skipped when the target
  // already holds its result, so later draws into the target still match.
  std::unordered_map<const Image*, uint64_t> rt_content_hash_;
  bool replaying_ = false;
  void StartCapture();
  void FlushCapture();
  uint64_t TextureContentKey(const TextureDesc& t);
  // True if the held-back ops start with a clear covering (0,0,w,h), so the
  // resolved result doesn't depend on what the target held before.
  bool CaptureCovers(uint32_t w, uint32_t h) const;
  uint32_t vp_x_ = 0, vp_y_ = 0, vp_w_ = 1280, vp_h_ = 720;
  uint32_t front_address_ = 0;
  uint64_t frame_ = 0;
  int dumps_written_ = 0;
  // RequestScreenshot: written at the end of the next frame.
  std::mutex shot_mutex_;
  std::string shot_path_;
  int dump_every_ = 0;
  bool half_pixel_ = true;
  int dxt_swap_ = 0;

  // GPU DXT5 decode (compute): used when DXT5 must become RGBA8 and the
  // device can write RGBA8 storage images.
  bool gpu_dxt_ = false;
  // ETC2: DXT5 transcoded on the CPU (cached on disk) where BC3 isn't sampled.
  bool etc2_ = false;
  unsigned etc2_threads_ = 1;
  std::unique_ptr<Etc2DiskCache> etc2_cache_;
  const char* last_upload_path_ = "";
  uint64_t texture_bytes_ = 0;  // texel memory of cached textures (not render targets)
  uint64_t texture_budget_ = 0;
  // Frees textures (never one drawn this frame, which the open command buffer
  // may use; earlier frames have finished: Submit waits). See EvictTextures.
  void EvictTexture(std::unordered_map<uint64_t, TextureEntry>::iterator it, const char* why);
  bool EvictLeastRecent(uint64_t keep_key);
  void EvictTextures(uint64_t keep_key, uint32_t address, uint32_t data_bytes, uint64_t incoming);
  VkDeviceSize storage_align_ = 256, storage_max_range_ = 0;
  VkDescriptorPool decode_pool_ = VK_NULL_HANDLE;
  uint32_t decodes_this_submit_ = 0;
  VkDescriptorSetLayout set_layout_decode_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_decode_ = VK_NULL_HANDLE;
  VkShaderModule mod_decode_ = VK_NULL_HANDLE;
  VkPipeline pipe_decode_ = VK_NULL_HANDLE;
};

// ---------------------------------------------------------------------------
// Setup

bool VulkanRenderer::Init(const ExternalDevice* external) {
  dump_every_ = EnvInt("REPIGGLE2_NATIVE_DUMP_EVERY", 0);  // each dump stalls a frame
  half_pixel_ = EnvInt("REPIGGLE2_NATIVE_HALF_PIXEL", 1) != 0;
  dxt_swap_ = EnvInt("REPIGGLE2_NATIVE_DXT_SWAP", 0);
  if (external) {
    external_ = true;
    ext_ = *external;
    instance_ = ext_.instance;
    phys_ = ext_.physical_device;
    device_ = ext_.device;
    queue_family_ = ext_.queue_family;
    cmd_begin_rendering_ = ext_.cmd_begin_rendering;
    cmd_end_rendering_ = ext_.cmd_end_rendering;
    bc_ = ext_.bc_textures;
    vkGetPhysicalDeviceMemoryProperties(phys_, &mem_props_);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys_, &props);
    Log("using the SDK's Vulkan device: %s", props.deviceName);
  } else if (!CreateInstanceAndDevice()) {
    return false;
  }
  if (EnvInt("REPIGGLE2_NATIVE_NO_BC", 0)) bc_ = false;
  stats_frames_ = EnvInt("REPIGGLE2_NATIVE_STATS_FRAMES", 0);
  drawlist_frame_ = uint64_t(std::max(0, EnvInt("REPIGGLE2_NATIVE_DRAWLIST_FRAME", 0)));
  skip_unchanged_ = EnvInt("REPIGGLE2_NATIVE_SKIP_UNCHANGED", 1) != 0;
  clear_load_ = EnvInt("REPIGGLE2_NATIVE_CLEAR_LOAD", 1) != 0;
  direct_present_ = EnvInt("REPIGGLE2_NATIVE_DIRECT_PRESENT", 1) != 0;
  if (EnvInt("REPIGGLE2_NATIVE_HALF_BG", 1) == 0) half_bg_min_width_ = 0;
  half_textures_ = EnvInt("REPIGGLE2_NATIVE_HALF_BG_TEXTURES", 1) != 0;
  texture_log_ = EnvInt("REPIGGLE2_NATIVE_TEXTURE_LOG", 0) != 0;
  present_filter_ = EnvInt("REPIGGLE2_NATIVE_PRESENT_FILTER", 0);
  main_scale_ = MainScale();
  {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys_, &props);
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qf(n);
    vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, qf.data());
    const uint32_t bits = queue_family_ < n ? qf[queue_family_].timestampValidBits : 0;
    if (bits && props.limits.timestampPeriod > 0.0f) {
      timestamp_period_ns_ = props.limits.timestampPeriod;
      timestamp_mask_ = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
    }
  }
  if (!bc_ && dxt_swap_ == 0 && EnvInt("REPIGGLE2_NATIVE_ETC2", 1) != 0) {
    etc2_ = Etc2Supported();
    if (etc2_) {
      etc2_cache_ = std::make_unique<Etc2DiskCache>(DefaultEtc2CacheDir());
      etc2_threads_ = std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
    }
  }
  // (Before the frame resources: the staging size depends on it.)
  if (!CreateFrameResources() || !CreatePipelineObjects()) return false;
  {
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    const uint64_t ram = pages > 0 && page > 0 ? uint64_t(pages) * uint64_t(page) : (2ull << 30);
    const int mb = EnvInt("REPIGGLE2_NATIVE_TEX_BUDGET_MB", 0);
    texture_budget_ = mb > 0 ? uint64_t(mb) << 20 : std::max<uint64_t>(ram / 8, 64ull << 20);
  }
  if (!bc_ && !etc2_ && dxt_swap_ == 0 && EnvInt("REPIGGLE2_NATIVE_CPU_DXT", 0) == 0) {
    gpu_dxt_ = CreateDecodeObjects();
  }
  std::string dxt = bc_ ? "BC3"
                    : etc2_ ? "transcoded to ETC2, cache " +
                                  (etc2_cache_->enabled() ? etc2_cache_->dir() : std::string("off"))
                    : gpu_dxt_ ? "decoded to RGBA8 on the GPU"
                               : "decoded to RGBA8 on the CPU";
  Log("ready (%s; dump_every=%d half_pixel=%d dxt=%s dxt_swap=%d texture_budget=%llu MB; "
      "half-resolution backgrounds %s%s, main pass at %.2fx, output filter %s)",
      external_ ? "present mode: native frames go to the window"
                : "mirror mode: the SDK still renders the game",
      dump_every_, half_pixel_ ? 1 : 0, dxt.c_str(), dxt_swap_,
      static_cast<unsigned long long>(texture_budget_ >> 20), half_bg_min_width_ ? "on" : "off",
      half_bg_min_width_ && half_textures_ && etc2_ ? " with half-size textures" : "",
      double(main_scale_), present_filter_ == 1 ? "Catmull-Rom" : "bilinear");
  return true;
}

void VulkanRenderer::QueueSubmit(const VkSubmitInfo& si) {
  if (external_) {
    ext_.with_queue([&](VkQueue q) { vkQueueSubmit(q, 1, &si, fence_); });
  } else {
    vkQueueSubmit(queue_, 1, &si, fence_);
  }
}

bool VulkanRenderer::CreateInstanceAndDevice() {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "RePiGgle2";
  // Ask for 1.3 so a 1.3 device exposes vkCmdBeginRendering as core; the
  // device's own version still decides (V3DV on older Mesa is 1.2 and uses
  // the KHR extension instead). Needs a 1.1+ loader, which any target has.
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  if (vkCreateInstance(&ici, nullptr, &instance_) != VK_SUCCESS) {
    Log("vkCreateInstance failed");
    return false;
  }
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(instance_, &n, nullptr);
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(instance_, &n, devs.data());
  // Prefer a discrete GPU, then integrated, then anything with graphics.
  int best_score = -1;
  for (VkPhysicalDevice d : devs) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(d, &p);
    int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU            ? 0
                                                                         : 1;
    if (score > best_score) {
      best_score = score;
      phys_ = d;
    }
  }
  if (!phys_) {
    Log("no Vulkan device");
    return false;
  }
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(phys_, &props);
  vkGetPhysicalDeviceMemoryProperties(phys_, &mem_props_);

  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, nullptr);
  std::vector<VkQueueFamilyProperties> qf(qn);
  vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, qf.data());
  bool found = false;
  for (uint32_t i = 0; i < qn; ++i) {
    if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
      queue_family_ = i;
      found = true;
      break;
    }
  }
  if (!found) {
    Log("no graphics queue");
    return false;
  }

  // Dynamic rendering: core in 1.3, otherwise VK_KHR_dynamic_rendering (the
  // Pi 4's V3DV has it either way).
  std::vector<const char*> exts;
  const bool core13 = props.apiVersion >= VK_API_VERSION_1_3;
  if (!core13) {
    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> ep(en);
    vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, ep.data());
    auto has = [&](const char* name) {
      for (auto& e : ep) if (std::strcmp(e.extensionName, name) == 0) return true;
      return false;
    };
    for (const char* e : {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
                          VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
                          VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
                          VK_KHR_MULTIVIEW_EXTENSION_NAME, VK_KHR_MAINTENANCE_2_EXTENSION_NAME}) {
      if (has(e)) exts.push_back(e);
    }
    if (!has(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
      Log("device lacks dynamic rendering");
      return false;
    }
  }
  VkPhysicalDeviceDynamicRenderingFeaturesKHR dyn{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
  dyn.dynamicRendering = VK_TRUE;
  VkPhysicalDeviceFeatures feats{};
  VkPhysicalDeviceFeatures supported{};
  vkGetPhysicalDeviceFeatures(phys_, &supported);
  feats.textureCompressionBC = supported.textureCompressionBC;
  feats.textureCompressionETC2 = supported.textureCompressionETC2;

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = queue_family_;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.pNext = &dyn;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = uint32_t(exts.size());
  dci.ppEnabledExtensionNames = exts.data();
  dci.pEnabledFeatures = &feats;
  if (vkCreateDevice(phys_, &dci, nullptr, &device_) != VK_SUCCESS) {
    Log("vkCreateDevice failed");
    return false;
  }
  vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
  cmd_begin_rendering_ = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(
      vkGetDeviceProcAddr(device_, core13 ? "vkCmdBeginRendering" : "vkCmdBeginRenderingKHR"));
  cmd_end_rendering_ = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(
      vkGetDeviceProcAddr(device_, core13 ? "vkCmdEndRendering" : "vkCmdEndRenderingKHR"));
  if (!cmd_begin_rendering_ || !cmd_end_rendering_) {
    Log("dynamic rendering entry points missing");
    return false;
  }
  bc_ = supported.textureCompressionBC == VK_TRUE;
  Log("device: %s (Vulkan %u.%u)", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
      VK_API_VERSION_MINOR(props.apiVersion));
  return true;
}

uint32_t VulkanRenderer::FindMemoryType(uint32_t bits, VkMemoryPropertyFlags props) {
  for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i) {
    if ((bits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & props) == props) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool VulkanRenderer::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer* out) {
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = size;
  bci.usage = usage;
  if (vkCreateBuffer(device_, &bci, nullptr, &out->buffer) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(device_, out->buffer, &req);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = FindMemoryType(
      req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX) return false;
  if (vkAllocateMemory(device_, &mai, nullptr, &out->memory) != VK_SUCCESS) return false;
  vkBindBufferMemory(device_, out->buffer, out->memory, 0);
  void* p = nullptr;
  if (vkMapMemory(device_, out->memory, 0, size, 0, &p) != VK_SUCCESS) return false;
  out->map = static_cast<uint8_t*>(p);
  out->size = size;
  return true;
}

bool VulkanRenderer::CreateImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                                 Image* out) {
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = fmt;
  ici.extent = {w, h, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = usage;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(device_, &ici, nullptr, &out->image) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(device_, out->image, &req);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX) {
    mai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, 0);
  }
  if (vkAllocateMemory(device_, &mai, nullptr, &out->memory) != VK_SUCCESS) return false;
  vkBindImageMemory(device_, out->image, out->memory, 0);
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = out->image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = fmt;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(device_, &vci, nullptr, &out->view) != VK_SUCCESS) return false;
  out->format = fmt;
  out->width = w;
  out->height = h;
  out->layout = VK_IMAGE_LAYOUT_UNDEFINED;
  return true;
}

void VulkanRenderer::DestroyImage(Image* im) {
  if (im->view) vkDestroyImageView(device_, im->view, nullptr);
  if (im->image) vkDestroyImage(device_, im->image, nullptr);
  if (im->memory) vkFreeMemory(device_, im->memory, nullptr);
  *im = Image{};
}

bool VulkanRenderer::CreateFrameResources() {
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = queue_family_;
  if (vkCreateCommandPool(device_, &pci, nullptr, &cmd_pool_) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = cmd_pool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxSetsPerFrame * 3};
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.maxSets = kMaxSetsPerFrame;
  dpi.poolSizeCount = 1;
  dpi.pPoolSizes = &ps;
  VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
  qci.queryCount = kMaxMarks + 1;
  for (Slot& sl : slots_) {
    if (timestamp_period_ns_ > 0.0f &&
        vkCreateQueryPool(device_, &qci, nullptr, &sl.timestamps) != VK_SUCCESS) {
      sl.timestamps = VK_NULL_HANDLE;
    }
    if (vkAllocateCommandBuffers(device_, &cai, &sl.cmd) != VK_SUCCESS ||
        vkCreateFence(device_, &fci, nullptr, &sl.fence) != VK_SUCCESS ||
        vkCreateDescriptorPool(device_, &dpi, nullptr, &sl.desc_pool) != VK_SUCCESS) {
      return false;
    }
  }
  UseSlot(0);

  // DXT5 stays blocks with BC3 or ETC2; anything else decodes to RGBA8.
  const VkDeviceSize staging_size = (bc_ || etc2_) ? kStagingSizeBlocks : kStagingSizeRgba;
  if (!CreateBuffer(staging_size,
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                    &staging_) ||
      !CreateBuffer(kVertexSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vertices_) ||
      // Frame dumps only (REPIGGLE2_NATIVE_DUMP_EVERY).
      (dump_every_ > 0 &&
       !CreateBuffer(1280ull * 720 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readback_))) {
    Log("buffer allocation failed");
    return false;
  }

  // 1x1 white (untextured fallback) and black (unresolved render-to-texture).
  const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (!CreateImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM, usage, &white_) ||
      !CreateImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM, usage, &black_)) {
    return false;
  }
  BeginCmd();
  for (Image* im : {&white_, &black_}) {
    Transition(*im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue c{};
    float v = (im == &white_) ? 1.0f : 0.0f;
    c.float32[0] = c.float32[1] = c.float32[2] = v;
    c.float32[3] = 1.0f;
    VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd_, im->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &r);
    Transition(*im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  Submit(false);
  return true;
}

VkShaderModule VulkanRenderer::Module(const uint32_t* code, size_t bytes) {
  VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mci.codeSize = bytes;
  mci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  vkCreateShaderModule(device_, &mci, nullptr, &m);
  return m;
}

bool VulkanRenderer::CreatePipelineObjects() {
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
  sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.maxLod = 0.0f;
  if (vkCreateSampler(device_, &sci, nullptr, &sampler_) != VK_SUCCESS) return false;

  VkDescriptorSetLayoutBinding b[3];
  for (uint32_t i = 0; i < 3; ++i) {
    b[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
            nullptr};
  }
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = 1;
  lci.pBindings = b;
  if (vkCreateDescriptorSetLayout(device_, &lci, nullptr, &set_layout_sprite_) != VK_SUCCESS) {
    return false;
  }
  lci.bindingCount = 3;
  if (vkCreateDescriptorSetLayout(device_, &lci, nullptr, &set_layout_video_) != VK_SUCCESS) {
    return false;
  }
  VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, kPushSize};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pr;
  plci.pSetLayouts = &set_layout_sprite_;
  if (vkCreatePipelineLayout(device_, &plci, nullptr, &layout_sprite_) != VK_SUCCESS) return false;
  plci.pSetLayouts = &set_layout_video_;
  if (vkCreatePipelineLayout(device_, &plci, nullptr, &layout_video_) != VK_SUCCESS) return false;

  mod_sprite_vert_ = Module(spv_sprite_vert, sizeof(spv_sprite_vert));
  mod_sprite_tex_ = Module(spv_sprite_tex_frag, sizeof(spv_sprite_tex_frag));
  mod_sprite_color_ = Module(spv_sprite_color_frag, sizeof(spv_sprite_color_frag));
  mod_video_vert_ = Module(spv_video_vert, sizeof(spv_video_vert));
  mod_video_frag_ = Module(spv_video_frag, sizeof(spv_video_frag));
  mod_present_vert_ = Module(spv_present_vert, sizeof(spv_present_vert));
  mod_present_frag_ = Module(spv_present_frag, sizeof(spv_present_frag));
  return mod_sprite_vert_ && mod_sprite_tex_ && mod_sprite_color_ && mod_video_vert_ &&
         mod_video_frag_ && mod_present_vert_ && mod_present_frag_;
}

VkPipeline VulkanRenderer::GetPipeline(PixelShader ps, uint32_t topology, uint32_t blend) {
  const uint64_t key = (uint64_t(ps) << 56) | (uint64_t(topology & 0xFF) << 48) | blend;
  auto it = pipelines_.find(key);
  if (it != pipelines_.end()) return it->second;

  const bool video = ps == PixelShader::kVideo;
  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
               VK_SHADER_STAGE_VERTEX_BIT, video ? mod_video_vert_ : mod_sprite_vert_, "main",
               nullptr};
  stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
               VK_SHADER_STAGE_FRAGMENT_BIT,
               video ? mod_video_frag_
                     : (ps == PixelShader::kColor ? mod_sprite_color_ : mod_sprite_tex_),
               "main", nullptr};

  VkVertexInputBindingDescription vb{0, video ? 20u : 32u, VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription va[3];
  uint32_t va_count;
  if (video) {
    va[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    va[1] = {1, 0, VK_FORMAT_R32G32_SFLOAT, 12};
    va_count = 2;
  } else {
    va[0] = {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
    va[1] = {1, 0, VK_FORMAT_R32_UINT, 16};
    va[2] = {2, 0, VK_FORMAT_R32G32_SFLOAT, 24};
    va_count = 3;
  }
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vi.vertexBindingDescriptionCount = 1;
  vi.pVertexBindingDescriptions = &vb;
  vi.vertexAttributeDescriptionCount = va_count;
  vi.pVertexAttributeDescriptions = va;

  VkPipelineInputAssemblyStateCreateInfo ia{
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = topology == 6   ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                : topology == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN
                                : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vps.viewportCount = 1;
  vps.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
  rs.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  // RB_BLENDCONTROL: colour src 0-4, op 5-7, dest 8-12; alpha src 16-20,
  // op 21-23, dest 24-28.
  VkPipelineColorBlendAttachmentState ba{};
  ba.srcColorBlendFactor = XenosBlendFactor(blend & 0x1F);
  ba.colorBlendOp = XenosBlendOp((blend >> 5) & 7);
  ba.dstColorBlendFactor = XenosBlendFactor((blend >> 8) & 0x1F);
  ba.srcAlphaBlendFactor = XenosBlendFactor((blend >> 16) & 0x1F);
  ba.alphaBlendOp = XenosBlendOp((blend >> 21) & 7);
  ba.dstAlphaBlendFactor = XenosBlendFactor((blend >> 24) & 0x1F);
  const bool opaque = ba.srcColorBlendFactor == VK_BLEND_FACTOR_ONE &&
                      ba.dstColorBlendFactor == VK_BLEND_FACTOR_ZERO &&
                      ba.colorBlendOp == VK_BLEND_OP_ADD &&
                      ba.srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE &&
                      ba.dstAlphaBlendFactor == VK_BLEND_FACTOR_ZERO &&
                      ba.alphaBlendOp == VK_BLEND_OP_ADD;
  ba.blendEnable = opaque ? VK_FALSE : VK_TRUE;
  ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &ba;

  VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dyn_states;

  VkFormat color_fmt = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfoKHR rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
  rci.colorAttachmentCount = 1;
  rci.pColorAttachmentFormats = &color_fmt;

  VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  gpci.pNext = &rci;
  gpci.stageCount = 2;
  gpci.pStages = stages;
  gpci.pVertexInputState = &vi;
  gpci.pInputAssemblyState = &ia;
  gpci.pViewportState = &vps;
  gpci.pRasterizationState = &rs;
  gpci.pMultisampleState = &ms;
  gpci.pColorBlendState = &cb;
  gpci.pDynamicState = &ds;
  gpci.layout = video ? layout_video_ : layout_sprite_;
  VkPipeline p = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpci, nullptr, &p) != VK_SUCCESS) {
    LogOnce("pipeline-fail", "pipeline creation failed (ps=%d topology=%u blend=%08X)", int(ps),
            topology, blend);
  } else {
    Log("pipeline: ps=%d topology=%u blend=%08X (%zu total)", int(ps), topology, blend,
        pipelines_.size() + 1);
  }
  pipelines_[key] = p;
  return p;
}

// ---------------------------------------------------------------------------
// Command flow

void VulkanRenderer::BeginCmd() {
  if (cmd_open_) return;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd_, &bi);
  if (VkQueryPool q = slots_[cur_].timestamps) {
    vkCmdResetQueryPool(cmd_, q, 0, kMaxMarks + 1);
    vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, q, 0);
    slots_[cur_].marks.clear();
    slots_[cur_].mark_targets.clear();
  }
  cmd_open_ = true;
}

void VulkanRenderer::Submit(bool dump, const std::string& shot) {
  if (!cmd_open_) return;
  EndRendering();
  Image* front = nullptr;
  uint32_t fw = 0, fh = 0;  // the frame's part of front
  if (dump) {
    // The image that was presented: the frame's render target (direct
    // present) or the frame resolve.
    if (front_rt_ && front_rt_->image) {
      front = front_rt_;
      fw = front_w_;
      fh = front_h_;
    } else if (auto it = resolved_.find(front_address_); it != resolved_.end()) {
      front = &it->second;
      fw = front->width;
      fh = front->height;
    }
    const VkDeviceSize need = VkDeviceSize(fw) * fh * 4;
    if (front && readback_.size < need) {
      // Grown (or first made) on demand: only frame dumps use it.
      if (readback_.buffer) {
        vkUnmapMemory(device_, readback_.memory);
        vkDestroyBuffer(device_, readback_.buffer, nullptr);
        vkFreeMemory(device_, readback_.memory, nullptr);
        readback_ = Buffer{};
      }
      if (!CreateBuffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readback_)) front = nullptr;
    }
    if (front && fw && fh) {
      Transition(*front, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      VkBufferImageCopy r{};
      r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      r.imageExtent = {fw, fh, 1};
      vkCmdCopyImageToBuffer(cmd_, front->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             readback_.buffer, 1, &r);
      Transition(*front, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
      front = nullptr;
    }
  }
  Mark(kMarkTail);
  vkEndCommandBuffer(cmd_);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_;
  QueueSubmit(si);
  ++stat_submits_;
  slots_[cur_].pending = true;
  cmd_open_ = false;
  if (front) WaitSlot(cur_);  // the dump reads the copy back now
  // Record into the other slot; its previous submission must be done first.
  UseSlot((cur_ + 1) % kSlots);
  WaitSlot(cur_);
  decodes_this_submit_ = 0;

  if (front) {
    // Screenshots are written at half size (enough to recognise a level);
    // periodic dumps at full size.
    const bool half = !shot.empty();
    const int ri = front->format == VK_FORMAT_B8G8R8A8_UNORM ? 2 : 0, bi = 2 - ri;
    char periodic[64];
    std::snprintf(periodic, sizeof(periodic), "repiggle2_native-f%06llu.ppm",
                  static_cast<unsigned long long>(frame_));
    const char* name = half ? shot.c_str() : periodic;
    const uint32_t ow = half ? fw / 2 : fw, oh = half ? fh / 2 : fh;
    if (FILE* f = std::fopen(name, "wb")) {
      std::fprintf(f, "P6\n%u %u\n255\n", ow, oh);
      std::vector<uint8_t> row(size_t(ow) * 3);
      for (uint32_t y = 0; y < oh; ++y) {
        for (uint32_t x = 0; x < ow; ++x) {
          if (half) {
            const uint8_t* a = readback_.map + (size_t(2 * y) * fw + 2 * x) * 4;
            const uint8_t* b = a + size_t(fw) * 4;
            for (int c = 0; c < 3; ++c) {
              const int k = c == 0 ? ri : c == 2 ? bi : 1;
              row[x * 3 + c] = uint8_t((a[k] + a[4 + k] + b[k] + b[4 + k] + 2) / 4);
            }
          } else {
            const uint8_t* p = readback_.map + (size_t(y) * fw + x) * 4;
            row[x * 3 + 0] = p[ri];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = p[bi];
          }
        }
        std::fwrite(row.data(), 1, row.size(), f);
      }
      std::fclose(f);
      if (!half) ++dumps_written_;
      Log("wrote %s", name);
    } else {
      Log("couldn't write %s", name);
    }
  }
}

void VulkanRenderer::UseSlot(int i) {
  cur_ = i;
  cmd_ = slots_[i].cmd;
  fence_ = slots_[i].fence;
  desc_pool_ = slots_[i].desc_pool;
  decode_pool_ = slots_[i].decode_pool;
}

int VulkanRenderer::TargetId(const Image* im) {
  auto it = target_ids_.find(im);
  if (it != target_ids_.end()) return it->second;
  const int id = int(target_stats_.size());
  target_ids_[im] = id;
  target_stats_.emplace_back();
  uint32_t surface = 0;
  for (const auto& kv : targets_) {
    if (&kv.second == im) surface = kv.first;
  }
  char name[48];
  std::snprintf(name, sizeof(name), "%ux%u@%08X", im->width, im->height, surface);
  target_names_.emplace_back(name);
  return id;
}

// Pixels the draw covers, summed over its triangles (overlaps count twice):
// positions through c0..c3 as the vertex shader does, clamped to the viewport.
double VulkanRenderer::EstimatePixels(const DrawDesc& d) const {
  if (d.ps == PixelShader::kVideo) return double(vp_w_) * vp_h_;
  auto pos = [&](uint32_t i, float* xy) {
    float v[4];
    std::memcpy(v, d.vertices + size_t(i) * (d.stride / 4), sizeof(v));
    float p[4];
    for (int k = 0; k < 4; ++k) {
      p[k] = v[0] * d.vs_c[k] + v[1] * d.vs_c[4 + k] + v[2] * d.vs_c[8 + k] + v[3] * d.vs_c[12 + k];
    }
    const float w = std::fabs(p[3]) > 1e-6f ? p[3] : 1.0f;
    const float nx = std::clamp(p[0] / w, -1.0f, 1.0f), ny = std::clamp(p[1] / w, -1.0f, 1.0f);
    xy[0] = (nx + 1.0f) * 0.5f * float(vp_w_);
    xy[1] = (ny + 1.0f) * 0.5f * float(vp_h_);
  };
  auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
    float pa[2], pb[2], pc[2];
    pos(a, pa);
    pos(b, pb);
    pos(c, pc);
    return 0.5 * std::fabs(double(pb[0] - pa[0]) * (pc[1] - pa[1]) -
                           double(pc[0] - pa[0]) * (pb[1] - pa[1]));
  };
  double sum = 0.0;
  const uint32_t n = d.vertex_count;
  if (d.topology == 4) {
    for (uint32_t i = 0; i + 2 < n; i += 3) sum += tri(i, i + 1, i + 2);
  } else if (d.topology == 5) {
    for (uint32_t i = 1; i + 1 < n; ++i) sum += tri(0, i, i + 1);
  } else {
    for (uint32_t i = 0; i + 2 < n; ++i) sum += tri(i, i + 1, i + 2);
  }
  return sum;
}

// Ends a timed interval: the GPU time since the previous mark is counted
// under cat. Only outside rendering passes.
void VulkanRenderer::Mark(MarkCat cat) {
  Slot& sl = slots_[cur_];
  // The last query is kept for the tail mark at the submit.
  if (!sl.timestamps || !cmd_open_) return;
  if (sl.marks.size() >= (cat == kMarkTail ? kMaxMarks : kMaxMarks - 1)) return;
  sl.marks.push_back(cat);
  sl.mark_targets.push_back(
      int16_t((cat == kMarkMainPass || cat == kMarkOtherPass) && rt_ ? TargetId(rt_) : -1));
  vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sl.timestamps,
                      uint32_t(sl.marks.size()));
}

void VulkanRenderer::WaitSlot(int i) {
  Slot& sl = slots_[i];
  if (!sl.pending) return;
  const auto t0 = std::chrono::steady_clock::now();
  vkWaitForFences(device_, 1, &sl.fence, VK_TRUE, UINT64_MAX);
  stat_wait_ms_ +=
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  ++stat_waits_;
  if (sl.timestamps && !sl.marks.empty()) {
    const uint32_t n = uint32_t(sl.marks.size()) + 1;
    uint64_t ts[kMaxMarks + 1] = {};
    if (vkGetQueryPoolResults(device_, sl.timestamps, 0, n, sizeof(uint64_t) * n, ts,
                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
      const double to_ms = timestamp_period_ns_ * 1e-6;
      stat_gpu_ms_ += double((ts[n - 1] - ts[0]) & timestamp_mask_) * to_ms;
      for (uint32_t i = 1; i < n; ++i) {
        const double ms = double((ts[i] - ts[i - 1]) & timestamp_mask_) * to_ms;
        stat_cat_ms_[sl.marks[i - 1]] += ms;
        const int tid = sl.mark_targets[i - 1];
        if (tid >= 0 && size_t(tid) < target_stats_.size()) target_stats_[tid].gpu_ms += ms;
      }
      ++stat_gpu_samples_;
    }
  }
  vkResetFences(device_, 1, &sl.fence);
  vkResetCommandBuffer(sl.cmd, 0);
  vkResetDescriptorPool(device_, sl.desc_pool, 0);
  if (sl.decode_pool) vkResetDescriptorPool(device_, sl.decode_pool, 0);
  sl.staging.clear();
  sl.vertices.clear();
  sl.pending = false;
}

void VulkanRenderer::WaitOtherSlots() {
  for (int i = 0; i < kSlots; ++i) {
    if (i != cur_) WaitSlot(i);
  }
}

void VulkanRenderer::SubmitAndWaitIdle() {
  Submit(false);
  WaitOtherSlots();
}

// Allocates from the staging or vertex ring for the current slot. Returns
// false if the allocation would overwrite memory the current slot's own
// commands use (the caller flushes and retries); waits for another slot whose
// submission still reads the memory.
bool VulkanRenderer::RingAlloc(const Buffer& buf, VkDeviceSize* head, bool vertex_ring,
                               VkDeviceSize size, VkDeviceSize align, VkDeviceSize* offset) {
  if (size > buf.size) return false;
  VkDeviceSize o = (*head + align - 1) / align * align;
  if (o + size > buf.size) o = 0;  // wrap
  auto overlaps = [&](const std::vector<Range>& rs) {
    for (const Range& r : rs) {
      if (o < r.second && r.first < o + size) return true;
    }
    return false;
  };
  auto ranges = [&](Slot& sl) -> std::vector<Range>& {
    return vertex_ring ? sl.vertices : sl.staging;
  };
  std::vector<Range>& own = ranges(slots_[cur_]);
  if (overlaps(own)) return false;
  for (int i = 0; i < kSlots; ++i) {
    if (i != cur_ && slots_[i].pending && overlaps(ranges(slots_[i]))) WaitSlot(i);
  }
  if (!own.empty() && own.back().second <= o && o - own.back().second < align) {
    own.back().second = o + size;
  } else {
    own.push_back({o, o + size});
  }
  *head = o + size;
  *offset = o;
  return true;
}

void VulkanRenderer::Flush() {
  // Out of per-frame staging, vertex or descriptor space: finish what's
  // recorded and carry on in a fresh command buffer. Render targets keep
  // their contents (rendering resumes with LOAD).
  Submit(false);
  BeginCmd();
}

void VulkanRenderer::Transition(Image& im, VkImageLayout layout) {
  if (im.layout == layout) return;
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  b.oldLayout = im.layout;
  b.newLayout = layout;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = im.image;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  im.layout = layout;
}

VkRect2D VulkanRenderer::TargetRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) const {
  // Scale both edges, so neighbouring rectangles still meet.
  const uint32_t x1 = Px(x + w), y1 = Px(y + h);
  x = Px(x), y = Px(y), w = x1 - x, h = y1 - y;
  const uint32_t cx = std::min(x, rt_->width), cy = std::min(y, rt_->height);
  return {{int32_t(cx), int32_t(cy)}, {std::min(w, rt_->width - cx), std::min(h, rt_->height - cy)}};
}

bool VulkanRenderer::Contains(const VkRect2D& o, const VkRect2D& i) {
  return i.offset.x >= o.offset.x && i.offset.y >= o.offset.y &&
         i.offset.x + int64_t(i.extent.width) <= o.offset.x + int64_t(o.extent.width) &&
         i.offset.y + int64_t(i.extent.height) <= o.offset.y + int64_t(o.extent.height);
}

void VulkanRenderer::BeginRendering(const VkRect2D* area, const VkClearColorValue* clear) {
  if (rendering_ || !rt_) return;
  BeginCmd();
  // A pass that clears its whole area has no use for the old contents there:
  // only those parts of the target are written (Vulkan keeps the rest).
  Transition(*rt_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  VkRenderingAttachmentInfoKHR ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
  ca.imageView = rt_->view;
  ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ca.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
  if (clear) ca.clearValue.color = *clear;
  ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingInfoKHR ri{VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
  pass_area_ = area ? *area : VkRect2D{{0, 0}, {rt_->width, rt_->height}};
  if (clear) ++stat_clear_passes_;
  ri.renderArea = pass_area_;
  ri.layerCount = 1;
  ri.colorAttachmentCount = 1;
  ri.pColorAttachments = &ca;
  cmd_begin_rendering_(cmd_, &ri);
  rendering_ = true;
  ++stat_passes_;
  if (stats_frames_ > 0) ++target_stats_[TargetId(rt_)].passes;
}

void VulkanRenderer::EndRendering() {
  if (!rendering_) return;
  cmd_end_rendering_(cmd_);
  rendering_ = false;
  Mark(rt_ && rt_->guest_w >= 1280 ? kMarkMainPass : kMarkOtherPass);
}

bool VulkanRenderer::StagingAlloc(VkDeviceSize size, VkDeviceSize* offset, VkDeviceSize align) {
  if (size > staging_.size) return false;
  if (RingAlloc(staging_, &staging_head_, false, size, align, offset)) return true;
  Flush();
  return RingAlloc(staging_, &staging_head_, false, size, align, offset);
}

// ---------------------------------------------------------------------------
// Resources

bool VulkanRenderer::CreateDecodeObjects() {
  VkFormatProperties fp;
  vkGetPhysicalDeviceFormatProperties(phys_, VK_FORMAT_R8G8B8A8_UNORM, &fp);
  if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
    Log("GPU DXT5 decode unavailable (no RGBA8 storage images); decoding on the CPU");
    return false;
  }
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(phys_, &props);
  storage_align_ = std::max<VkDeviceSize>(16, props.limits.minStorageBufferOffsetAlignment);
  storage_max_range_ = props.limits.maxStorageBufferRange;

  VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxDecodesPerFrame},
                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kMaxDecodesPerFrame}};
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.maxSets = kMaxDecodesPerFrame;
  dpi.poolSizeCount = 2;
  dpi.pPoolSizes = ps;
  for (Slot& sl : slots_) {
    if (vkCreateDescriptorPool(device_, &dpi, nullptr, &sl.decode_pool) != VK_SUCCESS) return false;
  }
  decode_pool_ = slots_[cur_].decode_pool;

  VkDescriptorSetLayoutBinding b[2] = {
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
  VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lci.bindingCount = 2;
  lci.pBindings = b;
  if (vkCreateDescriptorSetLayout(device_, &lci, nullptr, &set_layout_decode_) != VK_SUCCESS) {
    return false;
  }
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &set_layout_decode_;
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pr;
  if (vkCreatePipelineLayout(device_, &plci, nullptr, &layout_decode_) != VK_SUCCESS) return false;
  mod_decode_ = Module(spv_dxt5_decode_comp, sizeof(spv_dxt5_decode_comp));
  if (!mod_decode_) return false;
  VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
               VK_SHADER_STAGE_COMPUTE_BIT, mod_decode_, "main", nullptr};
  cpi.layout = layout_decode_;
  if (vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe_decode_) !=
      VK_SUCCESS) {
    Log("GPU DXT5 decode pipeline creation failed; decoding on the CPU");
    return false;
  }
  return true;
}

bool VulkanRenderer::RecordGpuDecode(const TextureDesc& t, Image& im, VkDeviceSize off,
                                     VkDeviceSize bytes) {
  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = decode_pool_;
  dai.descriptorSetCount = 1;
  dai.pSetLayouts = &set_layout_decode_;
  VkDescriptorSet ds = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(device_, &dai, &ds) != VK_SUCCESS) return false;
  ++decodes_this_submit_;
  VkDescriptorBufferInfo dbi{staging_.buffer, off, bytes};
  VkDescriptorImageInfo dii{VK_NULL_HANDLE, im.view, VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet w[2]{};
  for (auto& x : w) {
    x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    x.dstSet = ds;
    x.descriptorCount = 1;
  }
  w[0].dstBinding = 0;
  w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  w[0].pBufferInfo = &dbi;
  w[1].dstBinding = 1;
  w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  w[1].pImageInfo = &dii;
  vkUpdateDescriptorSets(device_, 2, w, 0, nullptr);

  const uint32_t bw = (t.width + 3) / 4, bh = (t.height + 3) / 4;
  const uint32_t dims[4] = {bw, bh, t.width, t.height};
  Transition(im, VK_IMAGE_LAYOUT_GENERAL);
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_decode_);
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, layout_decode_, 0, 1, &ds, 0,
                          nullptr);
  vkCmdPushConstants(cmd_, layout_decode_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dims), dims);
  vkCmdDispatch(cmd_, (bw + 7) / 8, (bh + 7) / 8, 1);
  Transition(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  return true;
}

// Our own device enables textureCompressionETC2 when supported, and so does the
// SDK's (a RePiGgle2 patch in ui/vulkan/vulkan_device.cpp).
bool VulkanRenderer::Etc2Supported() {
  VkPhysicalDeviceFeatures f{};
  vkGetPhysicalDeviceFeatures(phys_, &f);
  VkFormatProperties fp{};
  vkGetPhysicalDeviceFormatProperties(phys_, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, &fp);
  const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  return f.textureCompressionETC2 && (fp.optimalTilingFeatures & need) == need;
}

bool VulkanRenderer::UploadTexture(const TextureDesc& t, TextureEntry& e, bool half) {
  if (!t.host || !t.width || !t.height) return false;
  VkFormat fmt;
  uint32_t dst_row, rows, src_row;
  const bool etc2 = t.format == kFmtDxt45 && !bc_ && etc2_;
  const bool decode = t.format == kFmtDxt45 && !bc_ && !etc2;
  if (half && !etc2) return false;  // GetTexture only asks for half-size ETC2
  // The image's size (half: the texture at half width and height).
  const uint32_t tw = half ? t.width / 2 : t.width, th = half ? t.height / 2 : t.height;
  last_upload_path_ = etc2 ? (half ? "ETC2 at half size" : "ETC2")
                      : decode ? (gpu_dxt_ ? "GPU decode" : "CPU decode") : "raw";
  if (t.format == kFmtDxt45) {
    fmt = etc2 ? VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK
               : decode ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_BC3_UNORM_BLOCK;
    const uint32_t bw = (t.width + 3) / 4, bh = (t.height + 3) / 4;
    dst_row = bw * 16;
    rows = bh;
    src_row = t.pitch_texels ? (t.pitch_texels / 4) * 16 : dst_row;
  } else if (t.format == kFmt8) {
    fmt = VK_FORMAT_R8_UNORM;
    dst_row = t.width;
    rows = t.height;
    src_row = t.pitch_texels ? t.pitch_texels : dst_row;
  } else {
    return false;
  }
  if (src_row < dst_row) src_row = dst_row;
  if (t.tiled) {
    LogOnce("tiled-" + std::to_string(t.format),
            "texture format %u is tiled; untiling isn't implemented, so it will look wrong",
            t.format);
  }
  // GPU decode: the raw blocks go up (a quarter of the RGBA8 size) and a
  // compute shader expands them, so the CPU only copies.
  bool gpu = decode && gpu_dxt_;
  if (gpu && VkDeviceSize(dst_row) * rows > storage_max_range_) {
    LogOnce("decode-range", "texture %ux%u too large for one GPU decode; decoding on the CPU",
            t.width, t.height);
    gpu = false;
  }
  if (e.image.image && (e.image.width != tw || e.image.height != th ||
                        e.image.format != fmt)) {
    EndRendering();
    SubmitAndWaitIdle();  // the old image may still be referenced by recorded draws
    BeginCmd();
    texture_bytes_ -= ImageBytes(e.image);
    DestroyImage(&e.image);
  }
  VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (decode && gpu_dxt_) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
  if (!e.image.image) {
    bool created = CreateImage(tw, th, fmt, usage, &e.image);
    // Out of memory: free what wasn't drawn this frame and try again.
    while (!created) {
      DestroyImage(&e.image);  // whatever part was created
      if (!EvictLeastRecent(e_key_)) break;
      created = CreateImage(tw, th, fmt, usage, &e.image);
    }
    if (!created) {
      DestroyImage(&e.image);
      LogOnce("teximg", "texture image creation failed (%ux%u, %.0f MB of textures)", t.width,
              t.height, double(texture_bytes_) / (1024.0 * 1024.0));
      return false;
    }
    texture_bytes_ += ImageBytes(e.image);
  }
  const VkDeviceSize bytes = (decode && !gpu) ? VkDeviceSize(t.width) * t.height * 4
                            : half ? VkDeviceSize(dst_row / 2) * (rows / 2)
                                   : VkDeviceSize(dst_row) * rows;
  EndRendering();
  if (gpu && decodes_this_submit_ >= kMaxDecodesPerFrame) Flush();
  VkDeviceSize off;
  if (!StagingAlloc(bytes, &off, gpu ? storage_align_ : 16)) {
    LogOnce("staging", "texture too large for staging (%llu bytes)",
            static_cast<unsigned long long>(bytes));
    return false;
  }
  uint8_t* dst = staging_.map + off;
  std::vector<uint8_t> swapped;
  const uint8_t* src = t.host;
  if (t.format == kFmtDxt45 && dxt_swap_ != 0 && decode) {
    // Byteswap a copy before decoding (CPU decode only: dxt_swap turns GPU decode off).
    swapped.assign(t.host, t.host + size_t(src_row) * rows);
    for (size_t i = 0; i + 3 < swapped.size(); i += (dxt_swap_ == 1 ? 2 : 4)) {
      if (dxt_swap_ == 1) std::swap(swapped[i], swapped[i + 1]);
      else { std::swap(swapped[i], swapped[i + 3]); std::swap(swapped[i + 1], swapped[i + 2]); }
    }
    src = swapped.data();
  }
  if (t.format == kFmtDxt45 && !half) DumpTexture(t, src, src_row);
  if (etc2 && !etc2_cache_->enabled()) {
    // No disk cache: transcode straight into staging. A separate buffer per
    // upload (2-16 MB) only stayed resident in the allocator afterwards.
    if (half) {
      TranscodeDxt5ToEtc2Half(src, src_row, dst_row / 16, rows, dst, etc2_threads_);
    } else {
      TranscodeDxt5ToEtc2(src, src_row, dst_row / 16, rows, dst, etc2_threads_);
    }
    last_upload_path_ = half ? "ETC2 transcoded at half size" : "ETC2 transcoded";
  } else if (etc2) {
    // The key covers only the texels' blocks, not pitch padding.
    uint64_t hash = 0;
    for (uint32_t y = 0; y < rows; ++y) {
      hash = (hash * 0x100000001B3ull) ^ HashTextureData(src + size_t(y) * src_row, dst_row);
    }
    if (half) hash = ~hash;  // a different file from the full-size one
    if (etc2_cache_->Load(hash, tw, th, dst, bytes)) {
      last_upload_path_ = half ? "ETC2 at half size from the disk cache" : "ETC2 from the disk cache";
    } else {
      // Transcode into ordinary memory (staging may be write-combined, slow
      // to read back for the cache file), then copy.
      std::vector<uint8_t> blocks(bytes);
      if (half) {
        TranscodeDxt5ToEtc2Half(src, src_row, dst_row / 16, rows, blocks.data(), etc2_threads_);
      } else {
        TranscodeDxt5ToEtc2(src, src_row, dst_row / 16, rows, blocks.data(), etc2_threads_);
      }
      std::memcpy(dst, blocks.data(), bytes);
      etc2_cache_->Store(hash, tw, th, std::move(blocks));
      last_upload_path_ = half ? "ETC2 transcoded at half size" : "ETC2 transcoded";
    }
  } else if (decode && !gpu) {
    DecodeDxt5(src, src_row, t.width, t.height, dst, t.width * 4);
  } else {
    for (uint32_t y = 0; y < rows; ++y) {
      std::memcpy(dst + size_t(y) * dst_row, t.host + size_t(y) * src_row, dst_row);
    }
  }
  if (!decode && t.format == kFmtDxt45 && dxt_swap_ == 1) {
    for (VkDeviceSize i = 0; i + 1 < bytes; i += 2) std::swap(dst[i], dst[i + 1]);
  } else if (!decode && t.format == kFmtDxt45 && dxt_swap_ == 2) {
    for (VkDeviceSize i = 0; i + 3 < bytes; i += 4) {
      std::swap(dst[i], dst[i + 3]);
      std::swap(dst[i + 1], dst[i + 2]);
    }
  }
  BeginCmd();
  if (gpu) {
    const bool ok = RecordGpuDecode(t, e.image, off, bytes);
    Mark(kMarkUpload);
    return ok;
  }
  Transition(e.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  VkBufferImageCopy r{};
  r.bufferOffset = off;
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {tw, th, 1};
  vkCmdCopyBufferToImage(cmd_, staging_.buffer, e.image.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
  Transition(e.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  Mark(kMarkUpload);
  return true;
}

// REPIGGLE2_NATIVE_TEX_DUMP=<dir>: write each distinct DXT5 texture as it is
// uploaded to <dir>/tex-<address>-<w>x<h>.pam (RGBA). Investigation only: each
// write stalls the upload.
void VulkanRenderer::DumpTexture(const TextureDesc& t, const uint8_t* src, uint32_t src_row) {
  static const char* dir = [] {
    const char* d = std::getenv("REPIGGLE2_NATIVE_TEX_DUMP");
    return (d && d[0]) ? d : nullptr;
  }();
  if (!dir) return;
  static std::unordered_set<uint64_t> seen;
  static int written = 0;
  if (written >= 2000) return;
  const uint32_t rows = (t.height + 3) / 4;
  uint64_t hash = 1469598103934665603ull;
  for (uint32_t y = 0; y < rows; ++y) {
    hash = (hash * 0x100000001B3ull) ^ HashTextureData(src + size_t(y) * src_row,
                                                        ((t.width + 3) / 4) * 16);
  }
  if (!seen.insert(hash).second) return;
  std::vector<uint8_t> rgba(size_t(t.width) * t.height * 4);
  DecodeDxt5(src, src_row, t.width, t.height, rgba.data(), t.width * 4);
  char path[512];
  std::snprintf(path, sizeof(path), "%s/tex-%08X-%ux%u.pam", dir, t.address, t.width, t.height);
  FILE* f = std::fopen(path, "wb");
  if (!f) return;
  std::fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n",
               t.width, t.height);
  std::fwrite(rgba.data(), 1, rgba.size(), f);
  std::fclose(f);
  ++written;
}

void VulkanRenderer::EvictTexture(std::unordered_map<uint64_t, TextureEntry>::iterator it,
                                  const char* why) {
  TextureEntry& v = it->second;
  // Not drawn in the frame being recorded, but the previous frame's
  // submission may still be sampling it.
  WaitOtherSlots();
  texture_bytes_ -= ImageBytes(v.image);
  Log("texture %08X %ux%u freed (%s; %.0f MB of textures)", v.address, v.image.width,
      v.image.height, why, double(texture_bytes_) / (1024.0 * 1024.0));
  DestroyImage(&v.image);
  textures_.erase(it);
}

bool VulkanRenderer::EvictLeastRecent(uint64_t keep_key) {
  auto victim = textures_.end();
  for (auto it = textures_.begin(); it != textures_.end(); ++it) {
    if (it->first == keep_key || !it->second.image.image || it->second.used_frame >= frame_) {
      continue;
    }
    if (victim == textures_.end() || it->second.used_frame < victim->second.used_frame) {
      victim = it;
    }
  }
  if (victim == textures_.end()) return false;
  EvictTexture(victim, "least recently drawn");
  return true;
}

void VulkanRenderer::EvictTextures(uint64_t keep_key, uint32_t address, uint32_t data_bytes,
                                   uint64_t incoming) {
  // The game reused this memory for another texture: older ones there are gone.
  const uint64_t lo = address, hi = uint64_t(address) + data_bytes;
  for (auto it = textures_.begin(); it != textures_.end();) {
    auto cur = it++;
    const TextureEntry& v = cur->second;
    if (cur->first == keep_key || !v.image.image || v.used_frame >= frame_ || !v.data_bytes) {
      continue;
    }
    // The same texture's full- or half-size copy holds the same data.
    if ((cur->first ^ keep_key) == (1ull << 31)) continue;
    if (v.address < hi && lo < uint64_t(v.address) + v.data_bytes) {
      EvictTexture(cur, "its memory now holds another texture");
    }
  }
  while (texture_bytes_ + incoming > texture_budget_ && EvictLeastRecent(keep_key)) {
  }
}

Image* VulkanRenderer::GetTexture(const TextureDesc& t, bool half) {
  if (t.format == kFmt8888) {
    // A render-to-texture result: whatever was last resolved to that address.
    if (sampled_resolves_.insert(t.address).second && t.address == front_address_ && front_rt_) {
      Log("frame resolve %08X is sampled as a texture: copying it from now on", t.address);
    }
    auto it = resolved_.find(t.address);
    if (it == resolved_.end()) {
      LogOnce("unresolved-" + std::to_string(t.address),
              "texture %08X (%ux%u) sampled before anything was resolved into it", t.address,
              t.width, t.height);
      return &black_;
    }
    return &it->second;
  }
  if (t.format != kFmtDxt45 && t.format != kFmt8) {
    LogOnce("fmt-" + std::to_string(t.format), "unsupported texture format %u (%ux%u)", t.format,
            t.width, t.height);
    return &white_;
  }
  if (!t.host) return &white_;
  // Half size only where it pays: large ETC2 atlases whose halves are still
  // whole blocks.
  half = half && t.format == kFmtDxt45 && etc2_ && !bc_ && !t.volatile_data &&
         t.width >= 256 && t.height >= 256 && t.width % 8 == 0 && t.height % 8 == 0 &&
         (!t.pitch_texels || t.pitch_texels >= t.width);
  uint64_t key = (uint64_t(t.address) << 32) ^ (uint64_t(t.format) << 26) ^
                 (uint64_t(t.width) << 13) ^ t.height;
  if (half) key ^= 1ull << 31;  // formats are below 32: bit 31 is free
  TextureEntry& e = textures_[key];
  e.used_frame = frame_;
  // A sample of the data (start and middle) to notice a different texture
  // loaded at the same address without hashing whole atlases every draw.
  const size_t data_bytes = t.format == kFmtDxt45
                                ? size_t((t.height + 3) / 4) * (std::max(t.pitch_texels, t.width) / 4) * 16
                                : size_t(t.height) * std::max(t.pitch_texels, t.width);
  auto sample_hash = [&] {
    const size_t n = std::min<size_t>(4096, data_bytes / 2);
    return Fnv(t.host + data_bytes / 2, n, Fnv(t.host, n));
  };
  bool upload = !e.image.image;
  if (t.volatile_data) {
    upload = upload || e.uploaded_frame != frame_;
  } else if (!upload && e.object != t.object) {
    upload = sample_hash() != e.content_hash;
  }
  e.object = t.object;
  if (upload) {
    const auto t0 = std::chrono::steady_clock::now();
    const bool had_image = e.image.image != VK_NULL_HANDLE;
    if (!e.image.image) {
      const uint32_t bpt = t.format == kFmtDxt45 && !bc_ && !etc2_ ? 4 : 1;
      EvictTextures(key, t.address, uint32_t(data_bytes),
                    uint64_t(t.width) * t.height * bpt / (half ? 4 : 1));
    }
    e.address = t.address;
    e.data_bytes = uint32_t(data_bytes);
    e_key_ = key;
    const bool uploaded = UploadTexture(t, e, half);
    stat_upload_ms_ +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ++stat_uploads_;
    stat_upload_bytes_ += data_bytes;
    if (!uploaded) return &white_;
    e.content_hash = sample_hash();
    e.uploaded_frame = frame_;
    if (!t.volatile_data && texture_log_) {
      const double ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      const uint32_t n = ++upload_counts_[key];
      // Why: first time; back after eviction (the image was dropped to stay
      // in the texture budget); or new data at the same address.
      const char* why = had_image ? "new data at its address"
                                  : (n == 1 ? "first use" : "evicted earlier");
      Log("frame %llu texture %08X obj %08X fmt=%u %ux%u%s upload #%u (%s): %s, %.1f ms, %u KB "
          "of guest data; %.0f MB of textures",
          static_cast<unsigned long long>(frame_), t.address, t.object, t.format, t.width,
          t.height, half ? " (half)" : "", n, why, last_upload_path_, ms, e.data_bytes >> 10,
          double(texture_bytes_) / (1024.0 * 1024.0));
    } else if (!t.volatile_data) {
      // CPU time spent on this upload (the GPU work runs later, in the submit).
      const double ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      LogOnce("tex-" + std::to_string(key),
              "texture %08X fmt=%u %ux%u pitch=%u uploaded (%s, %.1f ms; %.0f MB of textures)",
              t.address, t.format, t.width, t.height, t.pitch_texels,
              last_upload_path_, ms,
              double(texture_bytes_) / (1024.0 * 1024.0));
    }
  }
  return &e.image;
}

// ---------------------------------------------------------------------------
// Game-facing calls

// Targets 1280 or more wide hold the frame: drawn at the main scale. Those
// from half_bg_min_width_ up to that are the game's render-to-texture
// backgrounds (896x736 in levels): drawn at half resolution, unless one has
// turned out to hold the frame.
float VulkanRenderer::TargetScale(uint32_t surface, uint32_t width) const {
  if (width >= 1280) return main_scale_;
  if (half_bg_min_width_ && width >= half_bg_min_width_ && !no_half_surfaces_.count(surface)) {
    return 0.5f;
  }
  return 1.0f;
}

void VulkanRenderer::SetRenderTarget(uint32_t surface, uint32_t width, uint32_t height) {
  if (capturing_) {
    auto it = surface ? targets_.find(surface) : targets_.end();
    if (it == targets_.end() || &it->second != capture_rt_ || it->second.guest_w != width ||
        it->second.guest_h != height) {
      FlushCapture();
    }
  }
  if (!surface || !width || !height) {
    EndRendering();
    rt_ = nullptr;
    return;
  }
  Image& im = targets_[surface];
  const float scale = TargetScale(surface, width);
  if (rt_ == &im && im.guest_w == width && im.guest_h == height && im.scale == scale) return;
  EndRendering();
  if (im.image && (im.guest_w != width || im.guest_h != height || im.scale != scale)) {
    SubmitAndWaitIdle();
    rt_content_hash_.erase(&im);
    DestroyImage(&im);
  }
  if (!im.image) {
    const uint32_t w = std::max(uint32_t(std::lround(double(width) * scale)), 1u),
                   h = std::max(uint32_t(std::lround(double(height) * scale)), 1u);
    if (!CreateImage(w, h,
                     VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     &im)) {
      LogOnce("rtimg", "render target creation failed");
      rt_ = nullptr;
      return;
    }
    LogOnce("rt-" + std::to_string(surface) + "-" + std::to_string(w),
            "render target %08X %ux%u%s", surface, width, height,
            scale == 1.0f ? ""
                          : (std::string(", drawn at ") + std::to_string(w) + "x" +
                             std::to_string(h)).c_str());
    im.guest_w = width;
    im.guest_h = height;
    im.scale = scale;
    im.surface = surface;
  }
  rt_ = &im;
  vp_x_ = vp_y_ = 0;
  vp_w_ = width;
  vp_h_ = height;
  if (skip_unchanged_ && !capturing_ && deferrable_.count(rt_)) StartCapture();
}

void VulkanRenderer::StartCapture() {
  capturing_ = true;
  capture_rt_ = rt_;
  capture_ops_.clear();
  capture_hash_ = Fnv(reinterpret_cast<const uint8_t*>(&rt_->width), sizeof(uint32_t),
                      Fnv(reinterpret_cast<const uint8_t*>(&rt_->height), sizeof(uint32_t)));
  capture_hash_ = Fnv(reinterpret_cast<const uint8_t*>(&rt_->scale), sizeof(float), capture_hash_);
}

void VulkanRenderer::FlushCapture() {
  if (!capturing_) return;
  capturing_ = false;
  Image* const keep_rt = rt_;
  const uint32_t x = vp_x_, y = vp_y_, w = vp_w_, h = vp_h_;
  rt_ = capture_rt_;
  replaying_ = true;
  for (CapturedOp& op : capture_ops_) {
    vp_x_ = op.vp_x;
    vp_y_ = op.vp_y;
    vp_w_ = op.vp_w;
    vp_h_ = op.vp_h;
    if (op.clear) {
      ClearNow(op.flags, op.argb);
    } else {
      op.d.vertices = op.verts.data();
      DrawNow(op.d);
    }
  }
  replaying_ = false;
  if (!capture_ops_.empty()) rt_content_hash_.erase(capture_rt_);  // Resolve may set it again
  capture_ops_.clear();
  rt_ = keep_rt;
  vp_x_ = x;
  vp_y_ = y;
  vp_w_ = w;
  vp_h_ = h;
}

// Which parts of which ops differ from the previous pass resolved to dest.
// The first few differences in vertices or constants are logged in detail.
void VulkanRenderer::CompareWithPrevious(uint32_t dest) {
  std::vector<CapturedOp>& prev = prev_ops_[dest];
  std::vector<DiffCount>& counts = diff_counts_[dest];
  if (counts.size() < capture_ops_.size()) counts.resize(capture_ops_.size());
  static int detail_logs = 0;
  if (!prev.empty()) {
    for (size_t i = 0; i < capture_ops_.size(); ++i) {
      const CapturedOp& a = capture_ops_[i];
      DiffCount& c = counts[i];
      ++c.compared;
      c.pixels += a.clear ? 0.0 : a.pixels;
      if (i >= prev.size()) {
        for (uint64_t& x : c.differ) ++x;
        continue;
      }
      const CapturedOp& b = prev[i];
      for (int k = 0; k < 5; ++k) {
        if (a.clear != b.clear || (k == 0 && (a.argb != b.argb)) || a.part[k] != b.part[k]) {
          ++c.differ[k];
        }
      }
      if (detail_logs < 12 && !a.clear && !b.clear) {
        if (a.part[1] != b.part[1]) {
          ++detail_logs;
          for (int j = 0; j < 16; ++j) {
            if (a.d.vs_c[j] != b.d.vs_c[j]) {
              Log("pass to %08X op %zu: vs_c[%d] %g -> %g", dest, i, j, b.d.vs_c[j], a.d.vs_c[j]);
            }
          }
        }
        if (a.part[2] != b.part[2]) {
          ++detail_logs;
          for (int j = 0; j < 20; ++j) {
            if (a.d.ps_c[j] != b.d.ps_c[j]) {
              Log("pass to %08X op %zu: ps_c[%d] %g -> %g", dest, i, j, b.d.ps_c[j], a.d.ps_c[j]);
            }
          }
        }
        if (a.part[3] != b.part[3] && a.verts.size() == b.verts.size()) {
          ++detail_logs;
          int shown = 0;
          const size_t stride = a.d.stride / 4;
          for (size_t j = 0; j < a.verts.size() && shown < 4; ++j) {
            if (a.verts[j] == b.verts[j]) continue;
            float fa, fb;
            std::memcpy(&fa, &a.verts[j], 4);
            std::memcpy(&fb, &b.verts[j], 4);
            Log("pass to %08X op %zu: vertex %zu dword %zu %08X (%g) -> %08X (%g)", dest, i,
                j / stride, j % stride, b.verts[j], fb, a.verts[j], fa);
            ++shown;
          }
        }
      }
    }
  }
  prev = capture_ops_;
}

bool VulkanRenderer::CaptureCovers(uint32_t w, uint32_t h) const {
  if (capture_ops_.empty() || !capture_ops_.front().clear) return false;
  const CapturedOp& c = capture_ops_.front();
  return c.vp_x == 0 && c.vp_y == 0 && c.vp_w >= w && c.vp_h >= h;
}

// What decides a texture's contents for a held-back pass: a resolved
// texture's version, else its identity and a sample of its data (as
// GetTexture checks), and keeps the cached texture from looking unused.
uint64_t VulkanRenderer::TextureContentKey(const TextureDesc& t) {
  uint64_t h = Fnv(reinterpret_cast<const uint8_t*>(&t.address), 4);
  h = Fnv(reinterpret_cast<const uint8_t*>(&t.format), 4, h);
  h = Fnv(reinterpret_cast<const uint8_t*>(&t.width), 4, h);
  h = Fnv(reinterpret_cast<const uint8_t*>(&t.height), 4, h);
  h = Fnv(reinterpret_cast<const uint8_t*>(&t.pitch_texels), 4, h);
  if (t.format == kFmt8888) {
    auto it = resolve_version_.find(t.address);
    const uint64_t v = it == resolve_version_.end() ? 0 : it->second;
    return Fnv(reinterpret_cast<const uint8_t*>(&v), 8, h);
  }
  if (t.volatile_data || !t.host) {
    return Fnv(reinterpret_cast<const uint8_t*>(&frame_), 8, h ^ 0x5bd1e995u);  // never equal
  }
  const size_t data_bytes =
      t.format == kFmtDxt45
          ? size_t((t.height + 3) / 4) * (std::max(t.pitch_texels, t.width) / 4) * 16
          : size_t(t.height) * std::max(t.pitch_texels, t.width);
  const size_t n = std::min<size_t>(4096, data_bytes / 2);
  h = Fnv(t.host + data_bytes / 2, n, Fnv(t.host, n, h));
  const uint64_t key = (uint64_t(t.address) << 32) ^ (uint64_t(t.format) << 26) ^
                       (uint64_t(t.width) << 13) ^ t.height;
  auto it = textures_.find(key);
  if (it != textures_.end()) it->second.used_frame = frame_;
  return h;
}

void VulkanRenderer::SetViewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  vp_x_ = x;
  vp_y_ = y;
  vp_w_ = w;
  vp_h_ = h;
}

void VulkanRenderer::Clear(uint32_t flags, uint32_t argb) {
  if (!rt_ || !(flags & 1)) return;  // D3DCLEAR_TARGET
  if (capturing_) {
    CapturedOp op;
    op.clear = true;
    op.flags = flags;
    op.argb = argb;
    op.vp_x = vp_x_, op.vp_y = vp_y_, op.vp_w = vp_w_, op.vp_h = vp_h_;
    const uint32_t key[6] = {1u, argb, vp_x_, vp_y_, vp_w_, vp_h_};
    capture_hash_ = Fnv(reinterpret_cast<const uint8_t*>(key), sizeof(key), capture_hash_);
    capture_ops_.push_back(std::move(op));
    return;
  }
  ClearNow(flags, argb);
}

void VulkanRenderer::ClearNow(uint32_t flags, uint32_t argb) {
  if (!rt_ || !(flags & 1)) return;
  if (!replaying_) rt_content_hash_.erase(rt_);
  const VkRect2D area = TargetRect(vp_x_, vp_y_, vp_w_, vp_h_);
  if (!area.extent.width || !area.extent.height) return;
  if (!rendering_ && clear_load_) {
    VkClearColorValue c{};
    c.float32[0] = float((argb >> 16) & 255) / 255.0f;
    c.float32[1] = float((argb >> 8) & 255) / 255.0f;
    c.float32[2] = float(argb & 255) / 255.0f;
    c.float32[3] = float(argb >> 24) / 255.0f;
    BeginRendering(&area, &c);
    return;
  }
  if (rendering_ && !Contains(pass_area_, area)) EndRendering();
  BeginRendering();
  VkClearAttachment ca{};
  ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  ca.colorAttachment = 0;
  ca.clearValue.color.float32[0] = float((argb >> 16) & 255) / 255.0f;
  ca.clearValue.color.float32[1] = float((argb >> 8) & 255) / 255.0f;
  ca.clearValue.color.float32[2] = float(argb & 255) / 255.0f;
  ca.clearValue.color.float32[3] = float(argb >> 24) / 255.0f;
  VkClearRect r{};
  r.rect = area;
  r.layerCount = 1;
  if (r.rect.extent.width && r.rect.extent.height) vkCmdClearAttachments(cmd_, 1, &ca, 1, &r);
}

void VulkanRenderer::Draw(const DrawDesc& d) {
  if (!rt_ || !d.vertex_count || !d.vertices) return;
  if (capturing_) {
    CapturedOp op;
    op.vp_x = vp_x_, op.vp_y = vp_y_, op.vp_w = vp_w_, op.vp_h = vp_h_;
    op.d = d;
    const size_t dwords = size_t(d.vertex_count) * (d.stride / 4);
    op.verts.assign(d.vertices, d.vertices + dwords);
    if (stats_frames_ > 0) op.pixels = EstimatePixels(d);
    op.d.vertices = nullptr;
    const uint32_t key[10] = {2u, vp_x_, vp_y_, vp_w_, vp_h_, uint32_t(d.ps), d.topology,
                              d.vertex_count, d.stride, d.blend};
    op.part[0] = Fnv(reinterpret_cast<const uint8_t*>(key), sizeof(key));
    op.part[1] = Fnv(reinterpret_cast<const uint8_t*>(d.vs_c), sizeof(d.vs_c));
    op.part[2] = Fnv(reinterpret_cast<const uint8_t*>(d.ps_c), sizeof(d.ps_c));
    op.part[3] = Fnv(reinterpret_cast<const uint8_t*>(op.verts.data()), dwords * 4);
    uint64_t th = 0;
    for (int i = 0; i < d.tex_count && i < 3; ++i) {
      const uint64_t tk = TextureContentKey(d.tex[i]);
      th = Fnv(reinterpret_cast<const uint8_t*>(&tk), 8, th);
    }
    op.part[4] = th;
    capture_hash_ = Fnv(reinterpret_cast<const uint8_t*>(op.part), sizeof(op.part), capture_hash_);
    capture_ops_.push_back(std::move(op));
    return;
  }
  DrawNow(d);
}

void VulkanRenderer::DrawNow(const DrawDesc& d) {
  if (!rt_ || !d.vertex_count || !d.vertices) return;
  if (!replaying_) rt_content_hash_.erase(rt_);
  if (d.topology != 4 && d.topology != 5 && d.topology != 6) {
    LogOnce("topo-" + std::to_string(d.topology), "unsupported primitive type %u", d.topology);
    return;
  }
  const uint32_t expect_stride = d.ps == PixelShader::kVideo ? 20 : 32;
  if (d.stride != expect_stride) {
    LogOnce("stride-" + std::to_string(d.stride), "unexpected vertex stride %u for ps %d",
            d.stride, int(d.ps));
    return;
  }
  BeginCmd();

  // Textures first: uploads can't happen inside a rendering pass.
  Image* tex[3] = {&white_, &white_, &white_};
  const int ntex = d.ps == PixelShader::kVideo ? 3 : 1;
  for (int i = 0; i < ntex && i < d.tex_count; ++i) {
    tex[i] = GetTexture(d.tex[i], rt_->scale < 1.0f && half_textures_);
  }

  // Make room in this frame's vertex ring. A flush resets the ring and the
  // descriptor pool, so it has to happen before the set is allocated.
  const VkDeviceSize vbytes = VkDeviceSize(d.vertex_count) * d.stride;
  if (vbytes > vertices_.size) return;
  VkDeviceSize vertex_offset;
  if (!RingAlloc(vertices_, &vertex_head_, true, vbytes, 16, &vertex_offset)) {
    Flush();
    if (!RingAlloc(vertices_, &vertex_head_, true, vbytes, 16, &vertex_offset)) return;
  }

  // Descriptor set (a failed allocation means the pool is spent: flush to the
  // other slot and retry; the vertices then go in the new slot's ring space).
  const bool video = d.ps == PixelShader::kVideo;
  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorSetCount = 1;
  dai.pSetLayouts = video ? &set_layout_video_ : &set_layout_sprite_;
  dai.descriptorPool = desc_pool_;
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(device_, &dai, &set) != VK_SUCCESS) {
    Flush();
    dai.descriptorPool = desc_pool_;
    if (vkAllocateDescriptorSets(device_, &dai, &set) != VK_SUCCESS) return;
    if (!RingAlloc(vertices_, &vertex_head_, true, vbytes, 16, &vertex_offset)) return;
  }
  ++stat_draws_;
  if (stats_frames_ > 0 || drawlist_frame_) {
    TargetStats& ts = target_stats_[TargetId(rt_)];
    const double px = EstimatePixels(d);
    ++ts.draws;
    ts.verts += d.vertex_count;
    ts.pixels += px;
    const bool opaque = (d.blend & 0x1FFF1FFFu) == 0x00010001u;
    if (!opaque) ++ts.blended;
    if (d.ps == PixelShader::kVideo) ++ts.video;
    else if (d.ps == PixelShader::kColor || d.tex_count == 0) ++ts.untextured;
    else if (d.tex[0].format == kFmt8888) ++ts.tex_resolved;
    else if (d.tex[0].format == kFmt8) ++ts.tex_r8;
    else ++ts.tex_dxt;
    if (drawlist_frame_ && frame_ == drawlist_frame_) {
      const TextureDesc& t0 = d.tex[0];
      Log("draw frame %llu target %s vp %u,%u %ux%u ps=%d topo=%u verts=%u blend=%08X "
          "~%.0f px; tex fmt=%u %ux%u @%08X",
          static_cast<unsigned long long>(frame_), target_names_[TargetId(rt_)].c_str(), vp_x_,
          vp_y_, vp_w_, vp_h_, int(d.ps), d.topology, d.vertex_count, d.blend, px,
          d.tex_count ? t0.format : 0, d.tex_count ? t0.width : 0, d.tex_count ? t0.height : 0,
          d.tex_count ? t0.address : 0);
    }
  }

  std::memcpy(vertices_.map + vertex_offset, d.vertices, vbytes);
  VkDescriptorImageInfo ii[3];
  VkWriteDescriptorSet w[3];
  for (int i = 0; i < ntex; ++i) {
    ii[i] = {sampler_, tex[i]->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, uint32_t(i), 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[i], nullptr, nullptr};
  }
  vkUpdateDescriptorSets(device_, uint32_t(ntex), w, 0, nullptr);

  VkPipeline pipe = GetPipeline(d.ps, d.topology, d.blend);
  if (!pipe) return;

  const VkRect2D sc = TargetRect(vp_x_, vp_y_, vp_w_, vp_h_);
  // Drawing outside a pass's render area is undefined: start a full pass.
  if (rendering_ && !Contains(pass_area_, sc)) EndRendering();
  BeginRendering();
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
  VkPipelineLayout layout = video ? layout_video_ : layout_sprite_;
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);

  // D3D's y axis points up in NDC and Vulkan's down: flip with a negative
  // viewport height.
  const float sc_f = rt_->scale;
  VkViewport vp{float(vp_x_) * sc_f, float(vp_y_ + vp_h_) * sc_f, float(vp_w_) * sc_f,
                -float(vp_h_) * sc_f, 0.0f, 1.0f};
  vkCmdSetViewport(cmd_, 0, 1, &vp);
  vkCmdSetScissor(cmd_, 0, 1, &sc);

  PushBlock pb{};
  std::memcpy(pb.vs_c, d.vs_c, sizeof(pb.vs_c));
  std::memcpy(pb.ps_c, d.ps_c, sizeof(pb.ps_c));
  if (half_pixel_ && Px(vp_w_) && Px(vp_h_)) {
    pb.misc[0] = 1.0f / float(Px(vp_w_));  // half a target pixel
    pb.misc[1] = -1.0f / float(Px(vp_h_));
  }
  pb.misc[2] = float(std::max(vp_w_, 1u));  // video: pixels -> clip space
  pb.misc[3] = float(std::max(vp_h_, 1u));
  vkCmdPushConstants(cmd_, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                     kPushSize, &pb);
  VkBuffer vb = vertices_.buffer;
  vkCmdBindVertexBuffers(cmd_, 0, 1, &vb, &vertex_offset);
  vkCmdDraw(cmd_, d.vertex_count, 1, 0, 0);
}

void VulkanRenderer::Resolve(uint32_t dest_address, uint32_t dest_w, uint32_t dest_h,
                             bool is_frame) {
  if (!rt_ || !dest_address || !dest_w || !dest_h) return;
  if (!is_frame) deferrable_.insert(rt_);
  if (is_frame && rt_->scale < 1.0f && no_half_surfaces_.insert(rt_->surface).second) {
    // Not a background after all: full resolution from the next time the
    // game selects it.
    Log("render target %08X %ux%u holds the frame: drawing it at full resolution from now on",
        rt_->surface, rt_->guest_w, rt_->guest_h);
  }
  // The resolved image's size: in target pixels.
  const uint32_t img_w = std::max(Px(dest_w), 1u), img_h = std::max(Px(dest_h), 1u);
  bool reproducible = false;  // the result depends only on what the hash covers
  if (capturing_) {
    const uint32_t cw = std::min(dest_w, rt_->guest_w), ch = std::min(dest_h, rt_->guest_h);
    reproducible = !is_frame && rt_ == capture_rt_ && CaptureCovers(cw, ch);
    auto hit = resolve_hash_.find(dest_address);
    auto img = resolved_.find(dest_address);
    auto held = rt_content_hash_.find(rt_);
    if (reproducible && hit != resolve_hash_.end() && hit->second == capture_hash_ &&
        held != rt_content_hash_.end() && held->second == capture_hash_ &&
        img != resolved_.end() && img->second.image && img->second.width == img_w &&
        img->second.height == img_h) {
      // Same pass as the one that made this image, and the target still
      // holds its result: nothing to do.
      ++stat_skipped_;
      capture_ops_.clear();
      StartCapture();
      return;
    }
    ++stat_held_;
    if (stats_frames_ > 0 && !is_frame) {
      CompareWithPrevious(dest_address);
    }
    const uint64_t pass_hash = capture_hash_;
    FlushCapture();
    if (reproducible) {
      resolve_hash_[dest_address] = pass_hash;
      rt_content_hash_[rt_] = pass_hash;
    } else {
      resolve_hash_.erase(dest_address);
    }
    StartCapture();
  } else {
    resolve_hash_.erase(dest_address);
  }
  if (!is_frame) ++resolve_version_[dest_address];
  if (is_frame && direct_present_ && !sampled_resolves_.count(dest_address)) {
    // Nothing samples the frame: the present pass reads the target itself.
    front_address_ = dest_address;
    front_rt_ = rt_;
    front_w_ = std::min(img_w, rt_->width);
    front_h_ = std::min(img_h, rt_->height);
    ++stat_direct_;
    return;
  }
  ++stat_copies_;
  BeginCmd();
  EndRendering();
  Image& dst = resolved_[dest_address];
  if (dst.image && (dst.width != img_w || dst.height != img_h)) {
    SubmitAndWaitIdle();
    BeginCmd();
    DestroyImage(&dst);
  }
  if (!dst.image &&
      !CreateImage(img_w, img_h, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   &dst)) {
    LogOnce("resolveimg", "resolve image creation failed");
    return;
  }
  Transition(*rt_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  Transition(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  VkImageCopy r{};
  r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.extent = {std::min(img_w, rt_->width), std::min(img_h, rt_->height), 1};
  vkCmdCopyImage(cmd_, rt_->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
  Transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  Mark(kMarkResolve);
  if (is_frame) {
    front_address_ = dest_address;
    front_rt_ = nullptr;
  }
}

VkPipeline VulkanRenderer::GetPresentPipeline(VkFormat format) {
  auto it = present_pipelines_.find(uint32_t(format));
  if (it != present_pipelines_.end()) return it->second;
  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
               VK_SHADER_STAGE_VERTEX_BIT, mod_present_vert_, "main", nullptr};
  stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
               VK_SHADER_STAGE_FRAGMENT_BIT, mod_present_frag_, "main", nullptr};
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia{
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vps.viewportCount = 1;
  vps.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineColorBlendAttachmentState ba{};
  ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &ba;
  VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dyn_states;
  VkPipelineRenderingCreateInfoKHR rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
  rci.colorAttachmentCount = 1;
  rci.pColorAttachmentFormats = &format;
  VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  gpci.pNext = &rci;
  gpci.stageCount = 2;
  gpci.pStages = stages;
  gpci.pVertexInputState = &vi;
  gpci.pInputAssemblyState = &ia;
  gpci.pViewportState = &vps;
  gpci.pRasterizationState = &rs;
  gpci.pMultisampleState = &ms;
  gpci.pColorBlendState = &cb;
  gpci.pDynamicState = &ds;
  gpci.layout = layout_sprite_;
  VkPipeline p = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpci, nullptr, &p) != VK_SUCCESS) {
    LogOnce("present-pipeline", "present pipeline creation failed (format %d)", int(format));
  }
  present_pipelines_[uint32_t(format)] = p;
  return p;
}

void VulkanRenderer::RecordPresent(const PresentTarget& t) {
  Image* srcp = front_rt_;
  // uv scale (the frame's part of the source), filter (see present.frag).
  float push[4] = {1.0f, 1.0f, float(present_filter_), 0.0f};
  if (srcp) {
    if (!srcp->image) return;
    push[0] = float(front_w_) / float(srcp->width);
    push[1] = float(front_h_) / float(srcp->height);
  } else {
    auto it = resolved_.find(front_address_);
    if (it == resolved_.end()) return;
    srcp = &it->second;
  }
  Image& src = *srcp;
  VkPipeline pipe = GetPresentPipeline(t.format);
  if (!pipe) return;
  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = desc_pool_;
  dai.descriptorSetCount = 1;
  dai.pSetLayouts = &set_layout_sprite_;
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(device_, &dai, &set) != VK_SUCCESS) {
    Flush();
    dai.descriptorPool = desc_pool_;
    if (vkAllocateDescriptorSets(device_, &dai, &set) != VK_SUCCESS) return;
  }
  BeginCmd();
  EndRendering();
  Transition(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  VkDescriptorImageInfo ii{sampler_, src.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr};
  vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);

  // The target isn't ours: borrow it as an Image for the layout transitions.
  Image dst;
  dst.image = t.image;
  dst.layout = t.written_before ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                : VK_IMAGE_LAYOUT_UNDEFINED;
  Transition(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  VkRenderingAttachmentInfoKHR ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
  ca.imageView = t.view;
  ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingInfoKHR ri{VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
  ri.renderArea = {{0, 0}, {t.width, t.height}};
  ri.layerCount = 1;
  ri.colorAttachmentCount = 1;
  ri.pColorAttachments = &ca;
  cmd_begin_rendering_(cmd_, &ri);
  vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_sprite_, 0, 1, &set, 0,
                          nullptr);
  vkCmdPushConstants(cmd_, layout_sprite_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                     0, sizeof(push), push);
  VkViewport vp{0.0f, 0.0f, float(t.width), float(t.height), 0.0f, 1.0f};
  vkCmdSetViewport(cmd_, 0, 1, &vp);
  VkRect2D sc{{0, 0}, {t.width, t.height}};
  vkCmdSetScissor(cmd_, 0, 1, &sc);
  vkCmdDraw(cmd_, 3, 1, 0, 0);
  cmd_end_rendering_(cmd_);
  Transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  Mark(kMarkPresent);
}

void VulkanRenderer::EndFrame(const PresentTarget* target) {
  repiggle2::NotePresent();  // for the stall watcher (REPIGGLE2_STALL_MS)
  FlushCapture();
  ++frame_;
  if (frame_ % 120 == 0) {
    // After ++frame_, nothing has been drawn with the new frame number yet,
    // but this frame's command buffer may still be open: only textures last
    // drawn two or more frames ago are safe here.
    // Textures unused for 1800 frames are freed only while textures fill
    // more than 3/4 of the budget, least recently drawn first. Freeing them
    // regardless dropped atlases the game shows in every level (likely the
    // master's), which it then needed again mid-level: 100-200 ms re-uploads.
    constexpr uint64_t kIdleFrames = 1800;
    while (texture_bytes_ > texture_budget_ / 4 * 3) {
      auto victim = textures_.end();
      for (auto it = textures_.begin(); it != textures_.end(); ++it) {
        if (it->second.image.image && it->second.used_frame + kIdleFrames < frame_ &&
            (victim == textures_.end() || it->second.used_frame < victim->second.used_frame)) {
          victim = it;
        }
      }
      if (victim == textures_.end()) break;
      EvictTexture(victim, "unused for 1800 frames");
    }
  }
  std::string shot;
  {
    std::lock_guard<std::mutex> lock(shot_mutex_);
    shot.swap(shot_path_);
  }
  const bool dump = !shot.empty() ||
                    (dump_every_ > 0 && dumps_written_ < kMaxDumps && front_address_ &&
                     (frame_ % uint64_t(dump_every_)) == 0);
  if (target) RecordPresent(*target);
  if (cmd_open_) Submit(dump, shot);
  if (stats_frames_ > 0 && frame_ % uint64_t(stats_frames_) == 0) {
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - stat_t0_).count();
    const double n = double(stats_frames_);
    // GPU ms is per submit, measured from the first to the last command of
    // our command buffers (not the SDK's paint); the rest are per frame.
    Log("frames %llu: %.1f fps; per frame %.1f draws, %.1f passes, %.2f submits, "
        "GPU %.2f ms, waiting for it %.2f ms; %.2f uploads, %.0f KB, %.2f ms CPU",
        static_cast<unsigned long long>(frame_), secs > 0 ? n / secs : 0.0, stat_draws_ / n,
        stat_passes_ / n, stat_submits_ / n,
        stat_gpu_samples_ ? stat_gpu_ms_ / double(stat_gpu_samples_) * (stat_submits_ / n) : 0.0,
        stat_wait_ms_ / n, stat_uploads_ / n, stat_upload_bytes_ / n / 1024.0,
        stat_upload_ms_ / n);
    Log("  passes started by a clear %.2f, frame copies %.2f, direct presents %.2f per frame",
        stat_clear_passes_ / n, stat_copies_ / n, stat_direct_ / n);
    stat_clear_passes_ = stat_copies_ = stat_direct_ = 0;
    Log("  held-back passes %.2f, skipped as unchanged %.2f per frame", stat_held_ / n,
        stat_skipped_ / n);
    for (auto& kv : diff_counts_) {
      std::string line;
      for (size_t i = 0; i < kv.second.size(); ++i) {
        DiffCount& c = kv.second[i];
        if (!c.compared) continue;
        char buf[96];
        std::snprintf(buf, sizeof(buf), " %zu:%s%s%s%s%s(%.2f)", i,
                      c.differ[0] ? "H" : "", c.differ[1] ? "V" : "", c.differ[2] ? "P" : "",
                      c.differ[3] ? "X" : "", c.differ[4] ? "T" : "",
                      c.pixels / double(c.compared) / 1e6);
        line += buf;
        c = DiffCount{};
      }
      if (!line.empty()) {
        Log("  pass to %08X, ops changed since last frame (H header, V vs consts, P ps consts, "
            "X vertices, T textures; Mpix drawn):%s", kv.first, line.c_str());
      }
    }
    stat_held_ = stat_skipped_ = 0;
    if (stat_gpu_samples_) {
      Log("  GPU per frame: main-target passes %.2f, other passes %.2f, resolves %.2f, "
          "uploads %.2f, present %.2f, rest %.2f ms",
          stat_cat_ms_[kMarkMainPass] / n, stat_cat_ms_[kMarkOtherPass] / n,
          stat_cat_ms_[kMarkResolve] / n, stat_cat_ms_[kMarkUpload] / n,
          stat_cat_ms_[kMarkPresent] / n, stat_cat_ms_[kMarkTail] / n);
    }
    for (size_t i = 0; i < target_stats_.size(); ++i) {
      TargetStats& t = target_stats_[i];
      if (!t.passes && !t.draws) continue;
      const Image* im = nullptr;
      for (const auto& kv : target_ids_) {
        if (kv.second == int(i)) im = kv.first;
      }
      const double area = im && im->width ? double(im->width) * im->height : 1.0;
      Log("  target %s: %.1f passes, %.1f draws (%.1f blended), %.0f verts, ~%.2f Mpix "
          "(%.1fx its area), GPU %.2f ms; textures: DXT %.1f, resolved %.1f, R8 %.1f, "
          "none %.1f, video %.1f",
          target_names_[i].c_str(), t.passes / n, t.draws / n, t.blended / n, t.verts / n,
          t.pixels / n / 1e6, t.pixels / n / area, t.gpu_ms / n, t.tex_dxt / n,
          t.tex_resolved / n, t.tex_r8 / n, t.untextured / n, t.video / n);
      t = TargetStats{};
    }
    for (double& v : stat_cat_ms_) v = 0.0;
    stat_draws_ = stat_passes_ = stat_submits_ = stat_waits_ = 0;
    stat_gpu_samples_ = stat_uploads_ = stat_upload_bytes_ = 0;
    stat_wait_ms_ = stat_gpu_ms_ = stat_upload_ms_ = 0.0;
    stat_t0_ = now;
  }
}

}  // namespace

bool PresentMode() {
  static const bool on = EnvInt("REPIGGLE2_NATIVE_PRESENT", 0) != 0;
  return on;
}

float MainScale() {
  static const float scale = [] {
    const char* e = std::getenv("REPIGGLE2_NATIVE_MAIN_SCALE");
    const double v = e ? std::strtod(e, nullptr) : 1.0;
    return (v >= 1.0 && v <= 2.0) ? float(v) : 1.0f;
  }();
  return scale;
}

bool NativePresents() {
  static const bool on =
      PresentMode() && EnvInt("REPIGGLE2_NATIVE_OFF", 0) == 0;
  return on;
}

void NativeFrameSize(uint32_t* width, uint32_t* height) {
  *width = uint32_t(std::lround(1280.0 * MainScale()));
  *height = uint32_t(std::lround(720.0 * MainScale()));
}

Renderer* Renderer::Get() {
  static Renderer* instance = [] () -> Renderer* {
    // REPIGGLE2_NATIVE_OFF=1: no native renderer at all (the hooks pass
    // straight through), for comparing against the SDK GPU path alone.
    if (EnvInt("REPIGGLE2_NATIVE_OFF", 0) != 0) {
      Log("native renderer off (REPIGGLE2_NATIVE_OFF=1): SDK GPU path only");
      return nullptr;
    }
    ExternalDevice ext;
    const bool external = PresentMode();
    if (external && !GetSdkDevice(&ext)) {
      Log("native renderer disabled: present mode needs the SDK's Vulkan presenter");
      return nullptr;
    }
    auto* r = new VulkanRenderer();
    if (!r->Init(external ? &ext : nullptr)) {
      Log("native renderer disabled: Vulkan setup failed");
      return nullptr;
    }
    return r;
  }();
  return instance;
}

}  // namespace repiggle2::native
