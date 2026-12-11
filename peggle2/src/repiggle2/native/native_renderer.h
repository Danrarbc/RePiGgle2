// RePiGgle2 native renderer.
//
// A small Vulkan backend for exactly what Peggle 2 draws (see
// docs/PHASE1-FINDINGS.md): DrawPrimitiveUP-style sprite batches with one of
// three pixel shaders, three blend states, DXT5 atlases, 8-bit video planes,
// and render-to-texture targets that are resolved into textures.
//
// This header knows nothing about the game or the SDK. native_hooks.cpp reads
// the game's Direct3D state and feeds it in as plain descriptions.
//
// Two modes:
//   mirror (default): the SDK GPU path still renders and presents the game;
//     this renderer draws the same frames offscreen in its own Vulkan device,
//     so they can be compared (REPIGGLE2_NATIVE_DUMP_EVERY writes PPMs).
//   present (REPIGGLE2_NATIVE_PRESENT=1): this renderer runs on the SDK's
//     Vulkan device and its frames are what the window shows; the SDK skips
//     its own draws, resolves and presents (native_present.cpp).

#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <functional>

namespace repiggle2::native {

enum class PixelShader : uint8_t {
  kTextured,  // tfetch2D(tf0) * colour        (E1C8EEFD, 60-byte ucode)
  kColor,     // colour                        (20ECD7C5 / A4A965C1, 36 bytes)
  kVideo,     // YUV planes -> RGB             (F6F47235, 120 bytes)
};

// Xenos texture formats the game uses.
enum TextureFormat : uint32_t {
  kFmt8 = 2,         // k_8: video planes
  kFmt8888 = 6,      // k_8_8_8_8: render-to-texture results (resolved, never read from memory)
  kFmtDxt45 = 20,    // k_DXT4_5: sprite atlases
};

struct TextureDesc {
  uint32_t object = 0;       // guest texture object (identity hint)
  uint32_t address = 0;      // guest address of texel data (from the fetch constant)
  uint32_t format = 0;       // TextureFormat
  uint32_t width = 0, height = 0;
  uint32_t pitch_texels = 0; // row pitch in texels
  bool tiled = false;
  uint32_t endian = 0;
  const uint8_t* host = nullptr;  // host pointer to the texel data
  bool volatile_data = false;     // re-upload every frame it's used (video planes)
};

struct DrawDesc {
  PixelShader ps = PixelShader::kTextured;
  uint32_t topology = 4;      // Xenos primitive type: 4 list, 5 fan, 6 strip
  uint32_t vertex_count = 0;
  uint32_t stride = 0;        // bytes: 32 (sprites) or 20 (video)
  const uint32_t* vertices = nullptr;  // vertex dwords, already in host byte order
  float vs_c[16] = {};        // vertex constants c0..c3
  float ps_c[20] = {};        // pixel constants c0..c4
  uint32_t blend = 0x00010001u;  // RB_BLENDCONTROL0
  TextureDesc tex[3];
  int tex_count = 0;
};

// A Vulkan device owned by someone else (the SDK), for present mode.
struct ExternalDevice {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  // Runs fn with exclusive use of the queue (the owner's queue lock held).
  std::function<void(const std::function<void(VkQueue)>& fn)> with_queue;
  PFN_vkCmdBeginRenderingKHR cmd_begin_rendering = nullptr;
  PFN_vkCmdEndRenderingKHR cmd_end_rendering = nullptr;
  bool bc_textures = false;  // textureCompressionBC enabled on the device
};

// The image the frame is presented into (the SDK presenter's guest output).
struct PresentTarget {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint32_t width = 0, height = 0;
  bool written_before = false;  // else its contents/layout are undefined
};

// Present mode: true if REPIGGLE2_NATIVE_PRESENT=1.
bool PresentMode();
// The size native frames are drawn at: 1280x720 times
// REPIGGLE2_NATIVE_MAIN_SCALE (1.0 to 2.0).
float MainScale();
void NativeFrameSize(uint32_t* width, uint32_t* height);
// True when the native renderer presents every frame (present mode on and
// REPIGGLE2_NATIVE_OFF not set): the SDK draws nothing itself then.
bool NativePresents();
// Present mode: fills in the SDK's device. Implemented in native_present.cpp.
bool GetSdkDevice(ExternalDevice* out);
class Renderer;
// Present mode: ends the frame by drawing it into the SDK presenter's output.
void PresentFrame(Renderer* r);

class Renderer {
 public:
  // Creates the renderer on first use. Returns nullptr if Vulkan setup failed
  // (logged once); callers then skip native rendering.
  static Renderer* Get();

  virtual ~Renderer() = default;
  virtual void SetRenderTarget(uint32_t surface, uint32_t width, uint32_t height) = 0;
  virtual void SetViewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h) = 0;
  virtual void Clear(uint32_t flags, uint32_t argb) = 0;
  virtual void Draw(const DrawDesc& d) = 0;
  // Copies the current render target into the texture at dest_address.
  // is_frame: this is the end-of-frame copy into a front-buffer texture.
  virtual void Resolve(uint32_t dest_address, uint32_t dest_w, uint32_t dest_h,
                       bool is_frame) = 0;
  // Finishes the frame. With a target, first draws the last frame resolve
  // into it and leaves it in SHADER_READ_ONLY_OPTIMAL layout.
  virtual void EndFrame(const PresentTarget* target = nullptr) = 0;
  // Whether there is a finished frame to present.
  virtual bool HasFrame() const = 0;
  // The size frames are drawn at: 1280x720 times REPIGGLE2_NATIVE_MAIN_SCALE.
  virtual void FrameSize(uint32_t* width, uint32_t* height) const = 0;
  // Writes the next presented frame to path as a half-size PPM.
  virtual void RequestScreenshot(const std::string& path) = 0;
};

}  // namespace repiggle2::native
