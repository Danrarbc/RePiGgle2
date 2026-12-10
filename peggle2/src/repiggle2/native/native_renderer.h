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
// Phase 2a ("mirror" mode): the SDK GPU path still renders and presents the
// game. This renderer draws the same frames offscreen, headless, so its output
// can be compared (REPIGGLE2_NATIVE_DUMP_EVERY writes the frame as a PPM).

#pragma once

#include <cstdint>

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
  virtual void EndFrame() = 0;
};

}  // namespace repiggle2::native
