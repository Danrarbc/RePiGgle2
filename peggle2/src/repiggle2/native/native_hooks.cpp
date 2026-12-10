// RePiGgle2 Phase 2: feed the game's Direct3D calls to the native renderer.
//
// Strong overrides of the same functions the Phase 1 shadow hooks decoded
// (docs/PHASE1-FINDINGS.md). Each one calls the original (the guest Direct3D
// code still builds its command stream), then hands the same work to
// repiggle2::native::Renderer. In mirror mode the SDK GPU path still renders
// and presents; in present mode (native_present.cpp) the SDK skips its GPU
// work and the native frames are presented instead.
//
// Only built with -DREPIGGLE2_NATIVE=ON.
//
// Device layout used here (dev = Direct3D device):
//   dev+1920   vertex shader constants (c0..c3: the sprite transform)
//   dev+6016   pixel shader constants  (c0..c4: video colour conversion)
//   dev+10552  RB_BLENDCONTROL0 as the hardware would see it
//   dev+12920  texture object per sampler stage
//   dev+13068  current pixel shader object
// Pixel shader object: ucode size at *(ps + *(ps+64) + 44); 60 bytes is the
// textured sprite shader, 36 the colour-only one, 120 the video shader.

#include "generated/default/peggle2_init.h"

#include "native_renderer.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace repiggle2::native {
namespace {

std::mutex g_mu;

#define LD32(a) REX_LOAD_U32(a)

float LdF32(uint8_t* base, uint32_t a) {
  uint32_t u = LD32(a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

bool Plausible(uint32_t a) { return a >= 0x30000000u && (a & 3u) == 0; }

void Note(uint32_t key, const char* fmt, uint32_t a = 0, uint32_t b = 0) {
  static std::unordered_set<uint32_t> seen;
  if (!seen.insert(key).second) return;
  std::printf("[RP2-NATIVE] ");
  std::printf(fmt, a, b);
  std::printf("\n");
  std::fflush(stdout);
}

// Decode a texture object's fetch constant (dwords at tex+28..tex+48).
TextureDesc ReadTexture(uint8_t* base, uint32_t tex) {
  TextureDesc t;
  if (!Plausible(tex)) return t;
  const uint32_t d0 = LD32(tex + 28), d1 = LD32(tex + 32), d2 = LD32(tex + 36);
  t.object = tex;
  t.address = d1 & 0xFFFFF000u;
  t.format = d1 & 0x3F;
  t.endian = (d1 >> 6) & 3;
  t.width = (d2 & 0x1FFF) + 1;
  t.height = ((d2 >> 13) & 0x1FFF) + 1;
  t.pitch_texels = ((d0 >> 22) & 0x1FF) << 5;
  t.tiled = (d0 >> 31) != 0;
  t.host = t.address ? reinterpret_cast<const uint8_t*>(REX_RAW_ADDR(t.address)) : nullptr;
  t.volatile_data = t.format == kFmt8;  // video planes change every frame
  return t;
}

// A draw between BeginVertices and the point its vertices are in place.
struct Pending {
  bool active = false;
  uint32_t dev = 0, prim = 0, count = 0, stride = 0, vptr = 0;
};
Pending g_pending;
std::vector<uint32_t> g_vertex_scratch;

void SubmitPending(uint8_t* base) {
  if (!g_pending.active) return;
  const Pending p = g_pending;
  g_pending = {};
  Renderer* r = Renderer::Get();
  if (!r || !p.vptr || !p.count || !p.stride || (p.stride & 3)) return;

  DrawDesc d;
  d.topology = p.prim;
  d.vertex_count = p.count;
  d.stride = p.stride;

  // Pixel shader kind from the current pixel shader's ucode size.
  const uint32_t ps = LD32(p.dev + 13068);
  uint32_t ucode_bytes = 0;
  if (Plausible(ps)) ucode_bytes = LD32(ps + LD32(ps + 64) + 44);
  if (p.stride == 20) {
    d.ps = PixelShader::kVideo;
  } else if (ucode_bytes == 36) {
    d.ps = PixelShader::kColor;
  } else {
    d.ps = PixelShader::kTextured;
    if (ucode_bytes != 60) {
      Note(0x10000000u | ucode_bytes, "unknown pixel shader (%u bytes of ucode, object %08X); "
           "drawing it as the textured sprite shader", ucode_bytes, ps);
    }
  }

  // Vertex data: guest dwords are big-endian.
  const uint32_t ndw = p.count * p.stride / 4;
  g_vertex_scratch.resize(ndw);
  for (uint32_t i = 0; i < ndw; ++i) g_vertex_scratch[i] = LD32(p.vptr + 4 * i);
  d.vertices = g_vertex_scratch.data();
  if (d.ps == PixelShader::kVideo) {
    static bool logged = false;
    if (!logged && ndw >= 20) {
      logged = true;
      float f[20];
      std::memcpy(f, d.vertices, sizeof(f));
      std::printf("[RP2-NATIVE] first video quad (x y z u v): %g %g %g %g %g | %g %g %g %g %g | "
                  "%g %g %g %g %g | %g %g %g %g %g\n",
                  f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12],
                  f[13], f[14], f[15], f[16], f[17], f[18], f[19]);
    }
  }

  for (int i = 0; i < 16; ++i) d.vs_c[i] = LdF32(base, p.dev + 1920 + 4 * i);
  for (int i = 0; i < 20; ++i) d.ps_c[i] = LdF32(base, p.dev + 6016 + 4 * i);
  d.blend = LD32(p.dev + 10552);

  const int ntex = d.ps == PixelShader::kVideo ? 3 : (d.ps == PixelShader::kTextured ? 1 : 0);
  for (int i = 0; i < ntex; ++i) d.tex[i] = ReadTexture(base, LD32(p.dev + 12920 + 4 * i));
  d.tex_count = ntex;
  r->Draw(d);
}

}  // namespace
}  // namespace repiggle2::native

using namespace repiggle2::native;

// ---------------------------------------------------------------------------
// Draws

// BeginVertices(dev, primType, vertexCount, stride) -> vertex data pointer.
DECLARE_REX_FUNC(sub_826221A0);
extern "C" REX_FUNC(sub_826221A0) {
  const uint32_t dev = ctx.r3.u32, prim = ctx.r4.u32, count = ctx.r5.u32, stride = ctx.r6.u32;
  __imp__sub_826221A0(ctx, base);
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_pending.active) {
    Note(0x20000000u, "BeginVertices without a matching end; dropping the earlier draw");
  }
  g_pending = {true, dev, prim, count, stride, ctx.r3.u32};
}

// EndVertices(dev): the engine's batches (824A3EB0) have copied their vertices.
DECLARE_REX_FUNC(sub_82622190);
extern "C" REX_FUNC(sub_82622190) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    SubmitPending(base);
  }
  __imp__sub_82622190(ctx, base);
}

// DrawPrimitiveUP(dev, primType, count, vertices, stride), used by the video
// player. It calls BeginVertices and copies the vertices itself, but finishes
// inline instead of through EndVertices.
DECLARE_REX_FUNC(sub_82622660);
extern "C" REX_FUNC(sub_82622660) {
  __imp__sub_82622660(ctx, base);
  std::lock_guard<std::mutex> lk(g_mu);
  SubmitPending(base);
}

// ---------------------------------------------------------------------------
// State

// SetViewport(dev, const D3DVIEWPORT9*): X, Y, Width, Height, MinZ, MaxZ.
DECLARE_REX_FUNC(sub_8261AD10);
extern "C" REX_FUNC(sub_8261AD10) {
  const uint32_t v = ctx.r4.u32;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (Renderer* r = Renderer::Get()) r->SetViewport(LD32(v), LD32(v + 4), LD32(v + 8), LD32(v + 12));
  }
  __imp__sub_8261AD10(ctx, base);
}

// SetRenderTarget(dev, index, surface). The surface's padded size is in
// surf+36: bits 3-15 height - 1, bits 16-31 row bytes - 4 (32-bit pixels).
DECLARE_REX_FUNC(sub_8261AE40);
extern "C" REX_FUNC(sub_8261AE40) {
  const uint32_t index = ctx.r4.u32, surf = ctx.r5.u32;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    Renderer* r = Renderer::Get();
    if (r && index == 0) {
      if (Plausible(surf)) {
        const uint32_t sz = LD32(surf + 36);
        const uint32_t h = ((sz >> 3) & 0x1FFF) + 1;
        const uint32_t w = ((sz >> 16) + 4) / 4;
        r->SetRenderTarget(surf, w, h);
      } else {
        r->SetRenderTarget(0, 0, 0);
      }
    }
  }
  __imp__sub_8261AE40(ctx, base);
}

// Clear(dev, count, rects, flags, color, [f1]=z, stencil). The game only
// clears whole viewports (count 0), with flags 0xF or 0x31; bit 0 is colour.
DECLARE_REX_FUNC(sub_8261EE00);
extern "C" REX_FUNC(sub_8261EE00) {
  const uint32_t flags = ctx.r6.u32, color = ctx.r7.u32;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (Renderer* r = Renderer::Get()) r->Clear(flags, color);
  }
  __imp__sub_8261EE00(ctx, base);
}

// Resolve(dev, flags, srcRect, destTexture, ...). Always a full copy of the
// current render target. From 8247982C it's the frame going to a front buffer.
DECLARE_REX_FUNC(sub_82622140);
extern "C" REX_FUNC(sub_82622140) {
  const uint32_t dest = ctx.r6.u32;
  const bool is_frame = uint32_t(ctx.lr) == 0x8247982Cu;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (Renderer* r = Renderer::Get()) {
      const TextureDesc t = ReadTexture(base, dest);
      if (t.address) r->Resolve(t.address, t.width, t.height, is_frame);
    }
  }
  __imp__sub_82622140(ctx, base);
}

// Present (first half); the swap itself, 8261FE50, is hooked in main.cpp. In
// present mode this is where the native frame goes to the window.
DECLARE_REX_FUNC(sub_8261F990);
extern "C" REX_FUNC(sub_8261F990) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (Renderer* r = Renderer::Get()) {
      if (PresentMode()) {
        PresentFrame(r);
      } else {
        r->EndFrame();
      }
    }
  }
  __imp__sub_8261F990(ctx, base);
}
