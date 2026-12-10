// RePiGgle2 Phase 1: shadow hooks.
//
// Strong overrides of the Direct3D functions the game uses (found by a
// runtime call trace; see docs/SCOPING.md). Each hook records its arguments
// and then calls the original recompiled function, so rendering still goes
// through the SDK GPU path unchanged. The point is to confirm what every
// function takes, and to list every distinct shader, texture, vertex format
// and render-state value the game uses, before a native renderer relies on
// any of it.
//
// Only built with -DREPIGGLE2_SHADOW_HOOKS=ON.
//
// Output, in the working directory:
//   repiggle2_shadow-<time>.log          NEW lines the first time a distinct
//                                        value appears, plus every call during
//                                        detail frames (one frame every 30 s by
//                                        default).
//   repiggle2_shadow_summary-<time>.txt  Counts per hook and per distinct
//                                        value, rewritten every 30 s.
// <time> is the launch time (YYYYMMDD-HHMMSS), so each run keeps its own pair.
//
// Environment:
//   REPIGGLE2_SHADOW_DETAIL_EVERY  Frames between detail frames (default 1800,
//                                  0 turns detail frames off).
//
// Device layout (360 Direct3D, inferred from the recompiled code):
//   dev+1152   fetch constants, 32 slots x 24 bytes (textures; slot 31 is the
//              vertex stream BeginVertices sets up)
//   dev+1920   vertex shader float constants (c0..c255)
//   dev+6016   pixel shader float constants
//   dev+12280  blend control word (SRCBLEND bits 0-4, DESTBLEND bits 8-12,
//              written by 826182F8 / 82618388)
//   dev+12920  texture object pointer per sampler stage
//   dev+13068  current vertex shader object
//   dev+13072  current pixel shader object
// Vertex shader object: ucode at *(vs+24) + *(vs + *(vs+64) + 40), size in
// bytes at *(vs + *(vs+64) + 44) (from the IM_LOAD in 8262B248).
// Texture object: Xenos fetch constant dwords 0..5 at tex+28..tex+48 (copied
// into the fetch slot by SetTexture 8261D0A0).

#include "generated/default/peggle2_init.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

namespace repiggle2::shadow {
namespace {

std::mutex g_mu;
FILE* g_log = nullptr;
uint64_t g_frame = 0;
uint64_t g_detail_every = 1800;
bool g_detail = false;
std::chrono::steady_clock::time_point g_start;
std::chrono::steady_clock::time_point g_last_summary;
std::string g_log_name, g_summary_name;

// Counts per hook, and per distinct value ("kind|key" -> count).
std::map<std::string, uint64_t> g_hook_counts;
std::unordered_map<std::string, uint64_t> g_seen;

struct PendingDraw {
  uint32_t dev = 0;
  uint32_t vptr = 0;
  uint32_t bytes = 0;
  uint32_t stride = 0;
  uint32_t vs = 0;
  uint32_t caller = 0;
  bool dump_vertex = false;
};
PendingDraw g_pending;

double Ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_start)
      .count();
}

void EnsureOpen() {
  if (g_log) return;
  g_start = std::chrono::steady_clock::now();
  g_last_summary = g_start;
  if (const char* e = std::getenv("REPIGGLE2_SHADOW_DETAIL_EVERY")) {
    g_detail_every = std::strtoull(e, nullptr, 10);
  }
  {
    std::time_t t = std::time(nullptr);
    char stamp[32] = "unknown";
    if (std::tm* tm = std::localtime(&t)) std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", tm);
    g_log_name = std::string("repiggle2_shadow-") + stamp + ".log";
    g_summary_name = std::string("repiggle2_shadow_summary-") + stamp + ".txt";
  }
  g_log = std::fopen(g_log_name.c_str(), "w");
  if (g_log) {
    std::setvbuf(g_log, nullptr, _IOFBF, 1 << 20);
    std::fprintf(g_log, "# RePiGgle2 shadow hooks. detail_every=%" PRIu64 "\n", g_detail_every);
  }
}

void Out(const char* fmt, ...) {
  if (!g_log) return;
  std::fprintf(g_log, "[%10.1f f%-7" PRIu64 "] ", Ms(), g_frame);
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(g_log, fmt, ap);
  va_end(ap);
  std::fputc('\n', g_log);
}

// Returns true the first time kind|key is seen.
bool Note(const char* kind, const std::string& key) {
  std::string k = std::string(kind) + "|" + key;
  return g_seen[k]++ == 0;
}

std::string Fmt(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return buf;
}

void WriteSummary() {
  FILE* f = std::fopen(g_summary_name.c_str(), "w");
  if (!f) return;
  std::fprintf(f, "elapsed_ms %.0f frames %" PRIu64 "\n\n[hooks]\n", Ms(), g_frame);
  for (auto& [name, n] : g_hook_counts) std::fprintf(f, "%-28s %" PRIu64 "\n", name.c_str(), n);
  std::fprintf(f, "\n[distinct values]\n");
  std::map<std::string, uint64_t> sorted(g_seen.begin(), g_seen.end());
  for (auto& [k, n] : sorted) std::fprintf(f, "%12" PRIu64 "  %s\n", n, k.c_str());
  std::fclose(f);
  if (g_log) std::fflush(g_log);
}

void Count(const char* hook) { g_hook_counts[hook]++; }

#define LD32(a) REX_LOAD_U32(a)
#define LD8(a) REX_LOAD_U8(a)

float LdF32(uint8_t* base, uint32_t a) {
  uint32_t u = LD32(a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

uint64_t HashGuest(uint8_t* base, uint32_t addr, uint32_t bytes) {
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i + 4 <= bytes; i += 4) {
    uint32_t v = LD32(addr + i);
    for (int b = 0; b < 4; ++b) {
      h ^= (v >> (24 - 8 * b)) & 0xFF;
      h *= 1099511628211ull;
    }
  }
  return h;
}

bool PlausibleGuest(uint32_t a) { return a >= 0x30000000u && (a & 3u) == 0; }

const char* PrimName(uint32_t p) {
  switch (p) {
    case 1: return "pointlist";
    case 2: return "linelist";
    case 3: return "linestrip";
    case 4: return "trilist";
    case 5: return "trifan";
    case 6: return "tristrip";
    case 8: return "rectlist";
    case 13: return "quadlist";
    default: return "?";
  }
}

// Decode a texture object's fetch constant (dwords at tex+28..tex+48).
std::string DescribeTexture(uint8_t* base, uint32_t tex) {
  if (!PlausibleGuest(tex)) return Fmt("tex=%08X", tex);
  uint32_t d[6];
  for (int i = 0; i < 6; ++i) d[i] = LD32(tex + 28 + 4 * i);
  uint32_t type = d[0] & 3;
  uint32_t pitch = ((d[0] >> 22) & 0x1FF) << 5;
  uint32_t tiled = d[0] >> 31;
  uint32_t fmt = d[1] & 0x3F;
  uint32_t endian = (d[1] >> 6) & 3;
  uint32_t addr = d[1] & 0xFFFFF000u;
  uint32_t dim = (d[5] >> 9) & 3;
  uint32_t w = (d[2] & 0x1FFF) + 1;
  uint32_t h = ((d[2] >> 13) & 0x1FFF) + 1;
  return Fmt("tex=%08X type=%u fmt=%u %ux%u dim=%u pitch=%u tiled=%u endian=%u addr=%08X "
             "fc=%08X,%08X,%08X,%08X,%08X,%08X",
             tex, type, fmt, w, h, dim, pitch, tiled, endian, addr, d[0], d[1], d[2], d[3], d[4],
             d[5]);
}

void NoteShaders(uint8_t* base, uint32_t vs, uint32_t ps) {
  if (PlausibleGuest(vs) && Note("vs", Fmt("%08X", vs))) {
    uint32_t bind = vs + LD32(vs + 64);
    uint32_t ucode = LD32(vs + 24) + LD32(bind + 40);
    uint32_t bytes = LD32(bind + 44);
    std::string extra;
    if (bytes > 0 && bytes < 0x10000) {
      extra = Fmt(" ucode=%08X bytes=%u hash=%016" PRIx64 " first=%08X,%08X,%08X,%08X", ucode,
                  bytes, HashGuest(base, ucode, bytes), LD32(ucode), LD32(ucode + 4),
                  LD32(ucode + 8), LD32(ucode + 12));
    }
    Out("NEW vs obj=%08X%s", vs, extra.c_str());
  }
  if (PlausibleGuest(ps) && Note("ps", Fmt("%08X", ps))) {
    Out("NEW ps obj=%08X hdrhash=%016" PRIx64 " w0..3=%08X,%08X,%08X,%08X", ps,
        HashGuest(base, ps, 1024), LD32(ps), LD32(ps + 4), LD32(ps + 8), LD32(ps + 12));
  }
}

void FrameTick() {
  ++g_frame;
  g_detail = g_detail_every && (g_frame % g_detail_every) == 0;
  if (g_detail) Out("---- detail frame begins ----");
  auto now = std::chrono::steady_clock::now();
  if (now - g_last_summary > std::chrono::seconds(30)) {
    g_last_summary = now;
    WriteSummary();
  }
}

// Generic hook: log raw argument registers.
void Raw(const char* name, const PPCContext& ctx, int nregs, bool note_key) {
  Count(name);
  uint32_t r[8] = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                   ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32};
  std::string args;
  for (int i = 1; i < nregs; ++i) args += Fmt(" r%d=%08X", i + 3, r[i]);
  uint32_t lr = uint32_t(ctx.lr);
  if (note_key && Note(name, Fmt("lr=%08X%s", lr, args.c_str()))) {
    Out("NEW %s lr=%08X%s f1=%g", name, lr, args.c_str(), ctx.f1.f64);
  } else if (g_detail) {
    Out("%s lr=%08X%s f1=%g", name, lr, args.c_str(), ctx.f1.f64);
  }
}

}  // namespace
}  // namespace repiggle2::shadow

using namespace repiggle2::shadow;

#define SHADOW_LOCK()                     \
  std::lock_guard<std::mutex> lk_(g_mu); \
  EnsureOpen()

// ---------------------------------------------------------------------------
// Draws

// BeginVertices(dev, primType, vertexCount, stride) -> vertex data pointer.
// The engine's DrawPrimitiveUP-style wrapper 824A3EB0 memcpys vertices into
// the returned pointer; the video player calls it from 82622660.
DECLARE_REX_FUNC(sub_826221A0);
extern "C" REX_FUNC(sub_826221A0) {
  const uint32_t dev = ctx.r3.u32, prim = ctx.r4.u32, count = ctx.r5.u32, stride = ctx.r6.u32;
  const uint32_t caller = uint32_t(ctx.lr);
  __imp__sub_826221A0(ctx, base);
  SHADOW_LOCK();
  Count("BeginVertices");
  const uint32_t vs = LD32(dev + 13068), ps = LD32(dev + 13072);
  const uint32_t blend = LD32(dev + 12280);
  uint32_t tex[4];
  for (int i = 0; i < 4; ++i) tex[i] = LD32(dev + 12920 + 4 * i);
  NoteShaders(base, vs, ps);
  std::string key = Fmt("vs=%08X ps=%08X prim=%s stride=%u blend=%08X tex0=%08X tex1=%08X "
                        "tex2=%08X caller=%08X",
                        vs, ps, PrimName(prim), stride, blend, tex[0], tex[1], tex[2], caller);
  const bool fresh = Note("draw", key);
  if (fresh || g_detail) Out("%sdraw %s count=%u", fresh ? "NEW " : "", key.c_str(), count);
  // Vertex layout: dump the first vertex once per (vs, stride).
  g_pending = {dev, ctx.r3.u32, count * stride, stride, vs, caller,
               Note("vlayout", Fmt("vs=%08X stride=%u", vs, stride))};
}

// EndVertices(dev). The vertex data is in place by now.
DECLARE_REX_FUNC(sub_82622190);
extern "C" REX_FUNC(sub_82622190) {
  {
    SHADOW_LOCK();
    Count("EndVertices");
    if (g_pending.dump_vertex && g_pending.vptr && g_pending.stride &&
        g_pending.stride <= 128) {
      std::string words;
      const uint32_t n = std::min<uint32_t>(g_pending.stride, 64) / 4;
      for (uint32_t i = 0; i < n; ++i) words += Fmt(" %08X", LD32(g_pending.vptr + 4 * i));
      std::string floats;
      for (uint32_t i = 0; i < n; ++i) floats += Fmt(" %g", LdF32(base, g_pending.vptr + 4 * i));
      Out("NEW vlayout vs=%08X stride=%u caller=%08X v0 words:%s | as floats:%s", g_pending.vs,
          g_pending.stride, g_pending.caller, words.c_str(), floats.c_str());
      // The 4x4 matrix in c0..c3 the main sprite shader multiplies by.
      const uint32_t c = g_pending.dev + 1920;
      Out("    vs c0..c3: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g",
          LdF32(base, c), LdF32(base, c + 4), LdF32(base, c + 8), LdF32(base, c + 12),
          LdF32(base, c + 16), LdF32(base, c + 20), LdF32(base, c + 24), LdF32(base, c + 28),
          LdF32(base, c + 32), LdF32(base, c + 36), LdF32(base, c + 40), LdF32(base, c + 44),
          LdF32(base, c + 48), LdF32(base, c + 52), LdF32(base, c + 56), LdF32(base, c + 60));
    }
    g_pending = {};
  }
  __imp__sub_82622190(ctx, base);
}

// Video player draw (calls BeginVertices itself).
DECLARE_REX_FUNC(sub_82622660);
extern "C" REX_FUNC(sub_82622660) {
  {
    SHADOW_LOCK();
    Raw("VideoDraw", ctx, 8, true);
  }
  __imp__sub_82622660(ctx, base);
}

// ---------------------------------------------------------------------------
// State

// SetTexture(dev, stage, texture, dirtyMask).
DECLARE_REX_FUNC(sub_8261D0A0);
extern "C" REX_FUNC(sub_8261D0A0) {
  {
    SHADOW_LOCK();
    Count("SetTexture");
    const uint32_t stage = ctx.r4.u32, tex = ctx.r5.u32;
    if (tex && Note("texture", Fmt("%08X", tex))) {
      Out("NEW texture stage=%u lr=%08X %s", stage, uint32_t(ctx.lr),
          DescribeTexture(base, tex).c_str());
    } else if (g_detail) {
      Out("SetTexture stage=%u tex=%08X", stage, tex);
    }
    Note("tex_stage", Fmt("stage=%u lr=%08X", stage, uint32_t(ctx.lr)));
  }
  __imp__sub_8261D0A0(ctx, base);
}

// SetViewport(dev, const D3DVIEWPORT9*): X, Y, Width, Height, MinZ, MaxZ.
DECLARE_REX_FUNC(sub_8261AD10);
extern "C" REX_FUNC(sub_8261AD10) {
  {
    SHADOW_LOCK();
    Count("SetViewport");
    const uint32_t v = ctx.r4.u32;
    std::string key = Fmt("x=%u y=%u w=%u h=%u z=%g..%g", LD32(v), LD32(v + 4), LD32(v + 8),
                          LD32(v + 12), LdF32(base, v + 16), LdF32(base, v + 20));
    if (Note("viewport", key)) Out("NEW viewport %s lr=%08X", key.c_str(), uint32_t(ctx.lr));
    else if (g_detail) Out("SetViewport %s", key.c_str());
  }
  __imp__sub_8261AD10(ctx, base);
}

// Render-state setters reached through the device's function table (from
// 824CFC84, 8248Exxx video, 82457xxx). Key on (function, value).
#define SHADOW_STATE(addr, label)                                              \
  DECLARE_REX_FUNC(sub_##addr);                                                \
  extern "C" REX_FUNC(sub_##addr) {                                            \
    {                                                                          \
      SHADOW_LOCK();                                                           \
      Count(label);                                                            \
      std::string key = Fmt("value=%08X", ctx.r4.u32);                         \
      if (Note(label, key)) Out("NEW %s %s lr=%08X", label, key.c_str(),       \
                                uint32_t(ctx.lr));                             \
      else if (g_detail) Out("%s %s", label, key.c_str());                     \
    }                                                                          \
    __imp__sub_##addr(ctx, base);                                              \
  }

SHADOW_STATE(826182F8, "RS_SrcBlend_826182F8")
SHADOW_STATE(82618388, "RS_DestBlend_82618388")
SHADOW_STATE(826181D8, "RS_826181D8")
SHADOW_STATE(82618140, "RS_82618140")
SHADOW_STATE(82618868, "RS_82618868")
SHADOW_STATE(826188A8, "RS_826188A8")
SHADOW_STATE(82618660, "RS_82618660")
SHADOW_STATE(826199E0, "RS_826199E0")
SHADOW_STATE(82619B88, "RS_82619B88")

// Fetch-constant / sampler setup that goes with SetTexture.
#define SHADOW_RAW(addr, label, nregs)       \
  DECLARE_REX_FUNC(sub_##addr);              \
  extern "C" REX_FUNC(sub_##addr) {          \
    {                                        \
      SHADOW_LOCK();                         \
      Raw(label, ctx, nregs, true);          \
    }                                        \
    __imp__sub_##addr(ctx, base);            \
  }

// Same, but don't create a NEW entry per argument set (high-volume calls
// whose arguments vary every call); still counted and shown in detail frames.
#define SHADOW_RAW_QUIET(addr, label, nregs) \
  DECLARE_REX_FUNC(sub_##addr);              \
  extern "C" REX_FUNC(sub_##addr) {          \
    {                                        \
      SHADOW_LOCK();                         \
      Raw(label, ctx, nregs, false);         \
    }                                        \
    __imp__sub_##addr(ctx, base);            \
  }

SHADOW_RAW_QUIET(826118F8, "SamplerSetup_826118F8", 5)
SHADOW_RAW_QUIET(82611738, "Sampler_82611738", 5)

// ---------------------------------------------------------------------------
// Render targets, clears, resolves, present

// Surface object (360 D3DSurface), from 8261AE40 / 8261ADB0:
//   +24 RB_SURFACE_INFO (pitch in pixels bits 0-13, MSAA bits 16-17)
//   +28 RB_COLOR_INFO   (EDRAM base in tiles bits 0-11, colour format 16-19)
// The size isn't in those registers, so the whole header is dumped once per
// surface to find it.
std::string DescribeSurface(uint8_t* base, uint32_t surf) {
  if (!PlausibleGuest(surf)) return Fmt("surf=%08X", surf);
  const uint32_t si = LD32(surf + 24), ci = LD32(surf + 28);
  std::string words;
  for (uint32_t i = 0; i < 64; i += 4) words += Fmt("%s%08X", i ? "," : "", LD32(surf + i));
  return Fmt("surf=%08X pitch=%u msaa=%u edram_base=%u fmt=%u hdr=%s", surf, si & 0x3FFF,
             (si >> 16) & 3, ci & 0xFFF, (ci >> 16) & 0xF, words.c_str());
}

// SetRenderTarget(dev, index, surface). 8261B4A8 is a tail branch to it.
// The game calls it from its own wrapper 824A5480, which first resolves the
// previous render-to-texture target into its texture.
DECLARE_REX_FUNC(sub_8261AE40);
extern "C" REX_FUNC(sub_8261AE40) {
  {
    SHADOW_LOCK();
    Count("SetRenderTarget");
    const uint32_t index = ctx.r4.u32, surf = ctx.r5.u32;
    if (surf && Note("rt_surface", Fmt("%08X", surf))) {
      Out("NEW rt_surface index=%u lr=%08X %s", index, uint32_t(ctx.lr),
          DescribeSurface(base, surf).c_str());
    } else if (g_detail) {
      Out("SetRenderTarget index=%u surf=%08X", index, surf);
    }
  }
  __imp__sub_8261AE40(ctx, base);
}

// SetDepthStencilSurface(dev, surface).
DECLARE_REX_FUNC(sub_8261B1D0);
extern "C" REX_FUNC(sub_8261B1D0) {
  {
    SHADOW_LOCK();
    Count("SetDepthStencilSurface");
    const uint32_t surf = ctx.r4.u32;
    if (surf && Note("depth_surface", Fmt("%08X", surf))) {
      Out("NEW depth_surface lr=%08X %s", uint32_t(ctx.lr), DescribeSurface(base, surf).c_str());
    } else if (g_detail) {
      Out("SetDepthStencilSurface surf=%08X", surf);
    }
  }
  __imp__sub_8261B1D0(ctx, base);
}

// Clear(dev, count, rects, flags, color, [f1]=z, stencil...).
SHADOW_RAW(8261EE00, "Clear", 8)

// Resolve(dev, flags, srcRect, destTexture, destPoint, destLevel,
//         destSliceOrFace, clearColor, [f1]=clearZ, stack: stencil, params).
// Called from 8247982C (frame target -> front buffer, before Swap) and
// 824A5560 (render-to-texture target -> its texture, when switching away).
DECLARE_REX_FUNC(sub_82622140);
extern "C" REX_FUNC(sub_82622140) {
  {
    SHADOW_LOCK();
    Count("Resolve");
    const uint32_t dev = ctx.r3.u32, flags = ctx.r4.u32, rect = ctx.r5.u32;
    const uint32_t dest = ctx.r6.u32, point = ctx.r7.u32;
    const uint32_t surf = LD32(dev + 12816);  // current render target 0
    std::string r = rect ? Fmt("rect=%u,%u,%u,%u", LD32(rect), LD32(rect + 4), LD32(rect + 8),
                               LD32(rect + 12))
                         : std::string("rect=full");
    std::string pt = point ? Fmt("point=%u,%u", LD32(point), LD32(point + 4))
                           : std::string("point=0,0");
    std::string key = Fmt("surf=%08X -> dest=%08X flags=%08X %s %s level=%u slice=%u "
                          "clearcolor=%08X lr=%08X",
                          surf, dest, flags, r.c_str(), pt.c_str(), ctx.r8.u32, ctx.r9.u32,
                          ctx.r10.u32, uint32_t(ctx.lr));
    if (Note("resolve", key)) {
      Out("NEW resolve %s", key.c_str());
      Out("    source %s", DescribeSurface(base, surf).c_str());
      Out("    dest   %s", DescribeTexture(base, dest).c_str());
    } else if (g_detail) {
      Out("Resolve %s", key.c_str());
    }
  }
  __imp__sub_82622140(ctx, base);
}

// Present (first half). The swap itself, 8261FE50, is hooked in main.cpp.
DECLARE_REX_FUNC(sub_8261F990);
extern "C" REX_FUNC(sub_8261F990) {
  {
    SHADOW_LOCK();
    Count("Present_8261F990");
    if (g_detail) Out("Present lr=%08X r4=%08X r5=%08X", uint32_t(ctx.lr), ctx.r4.u32,
                      ctx.r5.u32);
    FrameTick();
  }
  __imp__sub_8261F990(ctx, base);
}

// ---------------------------------------------------------------------------
// Device and resources (rare; log every call with its return value)

#define SHADOW_RESOURCE(addr, label, nregs)                                  \
  DECLARE_REX_FUNC(sub_##addr);                                              \
  extern "C" REX_FUNC(sub_##addr) {                                          \
    uint32_t r[8] = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,         \
                     ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32};       \
    const uint32_t lr = uint32_t(ctx.lr);                                    \
    __imp__sub_##addr(ctx, base);                                            \
    SHADOW_LOCK();                                                           \
    Count(label);                                                            \
    std::string args;                                                        \
    for (int i = 0; i < nregs; ++i) args += Fmt(" r%d=%08X", i + 3, r[i]);   \
    Out("%s lr=%08X%s -> r3=%08X", label, lr, args.c_str(), ctx.r3.u32);     \
  }

SHADOW_RESOURCE(8261DAB0, "CreateDevice", 8)
SHADOW_RESOURCE(8261CE48, "Create_8261CE48", 8)
SHADOW_RESOURCE(8261CF68, "Create_8261CF68", 8)
SHADOW_RESOURCE(82611B70, "Res_82611B70", 6)
SHADOW_RESOURCE(82611940, "Res_82611940", 6)
SHADOW_RESOURCE(82611B10, "Res_82611B10", 6)
SHADOW_RESOURCE(82611B58, "Res_82611B58", 6)
SHADOW_RESOURCE(82617860, "Res_82617860", 6)
SHADOW_RESOURCE(82619370, "Res_82619370", 6)
SHADOW_RESOURCE(8261C818, "Lock_8261C818", 6)
SHADOW_RESOURCE(8261CE28, "Unlock_8261CE28", 6)
SHADOW_RESOURCE(8261B5E8, "Lock_8261B5E8", 6)
SHADOW_RESOURCE(82616898, "Unlock_82616898", 6)
