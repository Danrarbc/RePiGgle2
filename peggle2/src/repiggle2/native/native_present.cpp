// RePiGgle2 Phase 2b: present mode (REPIGGLE2_NATIVE_PRESENT=1).
//
// The native renderer's frames become what the window shows, and the SDK GPU
// path stops rendering:
//
// - The renderer runs on the SDK's Vulkan device (the presenter's), and each
//   frame is drawn into the presenter's guest output image through
//   Presenter::RefreshGuestOutput, the same entry point the SDK's command
//   processor uses at a swap. The SDK window, overlay, settings menu and
//   scaling effects keep working.
// - Every frame's swap packet is marked "skip", which the SDK already
//   supports for its adaptive frameskip: the command processor still parses
//   the command stream (so fences, interrupts and frame pacing behave as
//   before) but skips draws, resolves and its own present. That needs the
//   adaptive_frameskip setting on, so present mode forces it on.
// - VdSwap itself also calls IGraphicsSystem::set_skip_gpu_draw(false) on most
//   frames, which clears the skip state at once, before the command processor
//   reaches the marked packet; the SDK then still drew and presented most
//   frames (flicker, and a crash when its present raced ours). The function
//   isn't exported, so present mode redirects its vtable slot to a version
//   that always passes true.
//
// Only built with -DREPIGGLE2_NATIVE=ON; without the environment variable the
// native renderer stays in mirror mode and nothing here changes behaviour.

#include "generated/default/peggle2_init.h"

// The SDK's UI library (presenter included) is compiled with this defined,
// and it adds members to the presenter classes, but the SDK doesn't pass it on
// to games. Without it, VulkanPresenter's layout here wouldn't match the
// library's (the first present-mode run crashed reading the device pointer).
#ifndef REX_HAS_FIDELITYFX_SDK
#define REX_HAS_FIDELITYFX_SDK 1
#endif

// SDK headers before native_renderer.h: the SDK's Vulkan header setup
// (VK_NO_PROTOTYPES, beta extensions) has to come first.
#include <rex/cvar.h>
#include <rex/logging/api.h>
#include <rex/runtime.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/ui/flags.h>
#include <rex/ui/presenter.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/instance.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/provider.h>

#include "native_renderer.h"

#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>

#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace repiggle2::native {
namespace {

void Log(const char* msg) {
  std::printf("[RP2-NATIVE] %s\n", msg);
  std::fflush(stdout);
}

rex::system::IGraphicsSystem* VulkanGraphicsSystem() {
  auto* rt = rex::Runtime::instance();
  if (!rt) return nullptr;
  auto* gs = rt->graphics_system();
  if (!gs || gs->name() != "Vulkan") return nullptr;
  return gs;
}

rex::ui::vulkan::VulkanPresenter* SdkPresenter() {
  auto* gs = VulkanGraphicsSystem();
  return gs ? static_cast<rex::ui::vulkan::VulkanPresenter*>(gs->presenter()) : nullptr;
}

// IGraphicsSystem::set_skip_gpu_draw, redirected in present mode.
using SetSkipFn = void (*)(rex::system::IGraphicsSystem*, bool);
SetSkipFn g_original_set_skip = nullptr;

void ForcedSetSkip(rex::system::IGraphicsSystem* self, bool skip) {
  // Only while the native renderer is actually up; otherwise leave the SDK be.
  g_original_set_skip(self, (PresentMode() && Renderer::Get()) ? true : skip);
}

// Replaces the set_skip_gpu_draw slot in the graphics system's vtable. The
// slot index comes from the SDK's public interface header (Itanium ABI: a
// pointer to a virtual member function holds 1 + the slot's byte offset), and
// the current entry must point into the SDK's GPU library before anything is
// written.
bool RedirectSetSkip(rex::system::IGraphicsSystem* gs) {
  auto pmf = &rex::system::IGraphicsSystem::set_skip_gpu_draw;
  struct {
    uintptr_t ptr;
    ptrdiff_t adj;
  } rep;
  static_assert(sizeof(pmf) == sizeof(rep), "unexpected member function pointer size");
  std::memcpy(&rep, &pmf, sizeof(rep));
#if defined(__aarch64__) || defined(__arm__)
  // ARM C++ ABI: the virtual flag is the low bit of adj (adj = 2*this_adjust + 1)
  // and ptr is the plain byte offset into the vtable.
  if (!(rep.adj & 1) || (rep.adj >> 1) != 0) return false;
  const size_t slot = rep.ptr / sizeof(void*);
#else
  // Itanium C++ ABI (x86-64): ptr = 1 + byte offset into the vtable.
  if (!(rep.ptr & 1) || rep.adj != 0) return false;
  const size_t slot = (rep.ptr - 1) / sizeof(void*);
#endif
  void** vtable = *reinterpret_cast<void***>(gs);
  void* current = vtable[slot];
  if (current == reinterpret_cast<void*>(&ForcedSetSkip)) return true;
  Dl_info info{};
  if (!dladdr(current, &info) || !info.dli_fname || !std::strstr(info.dli_fname, "rexgpu")) {
    return false;
  }
  const uintptr_t page_size = uintptr_t(sysconf(_SC_PAGESIZE));
  const uintptr_t entry = reinterpret_cast<uintptr_t>(&vtable[slot]);
  const uintptr_t first = entry & ~(page_size - 1);
  const size_t length = ((entry + sizeof(void*) + page_size - 1) & ~(page_size - 1)) - first;
  if (mprotect(reinterpret_cast<void*>(first), length, PROT_READ | PROT_WRITE) != 0) return false;
  g_original_set_skip = reinterpret_cast<SetSkipFn>(current);
  vtable[slot] = reinterpret_cast<void*>(&ForcedSetSkip);
  mprotect(reinterpret_cast<void*>(first), length, PROT_READ);
  return true;
}

// SIGBUS crash reports. On Linux the SDK records SIGSEGV faults (and writes its
// crash report) but passes SIGBUS straight to its SEH emulation, which re-raises
// it with no record. This records it the same way, then hands it on unchanged.
struct sigaction g_previous_sigbus;

void SigbusReporter(int sig, siginfo_t* info, void* context) {
  uint64_t pc = 0, lr = 0, x0 = 0, x1 = 0, x19 = 0, x20 = 0;
#if defined(__aarch64__)
  const auto& mc = static_cast<ucontext_t*>(context)->uc_mcontext;
  pc = mc.pc;
  lr = mc.regs[30];
  x0 = mc.regs[0];
  x1 = mc.regs[1];
  x19 = mc.regs[19];
  x20 = mc.regs[20];
#elif defined(__x86_64__)
  const auto& mc = static_cast<ucontext_t*>(context)->uc_mcontext;
  pc = uint64_t(mc.gregs[REG_RIP]);
#endif
  // dladdr isn't async-signal-safe, but the process is about to die anyway.
  char sym[256] = {};
  Dl_info di{};
  if (pc && dladdr(reinterpret_cast<void*>(pc), &di) && di.dli_fname) {
    const char* base = std::strrchr(di.dli_fname, '/');
    std::snprintf(sym, sizeof(sym), "%s%s%s+0x%llx", base ? base + 1 : di.dli_fname,
                  di.dli_sname ? ":" : "", di.dli_sname ? di.dli_sname : "",
                  static_cast<unsigned long long>(
                      pc - reinterpret_cast<uintptr_t>(di.dli_sname ? di.dli_saddr
                                                                    : di.dli_fbase)));
  }
  rex::RecordGuestSignalFault(sig, info ? reinterpret_cast<uint64_t>(info->si_addr) : 0, pc, lr,
                              0, 0, 0, sym[0] ? sym : nullptr, nullptr, x0, x1, x19, x20);
  sigaction(SIGBUS, &g_previous_sigbus, nullptr);  // the fault repeats on return
}

void InstallSigbusReporter() {
  static bool installed = false;
  if (installed) return;
  installed = true;
  struct sigaction sa{};
  sa.sa_sigaction = SigbusReporter;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGBUS, &sa, &g_previous_sigbus);
}

}  // namespace

bool GetSdkDevice(ExternalDevice* out) {
  // Installed here, after the SDK's own handlers, so it runs first.
  InstallSigbusReporter();
  auto* presenter = SdkPresenter();
  if (!presenter) {
    Log("present mode: no Vulkan presenter (is the graphics API set to Vulkan?)");
    return false;
  }
  // The device comes from the provider (whose header has no build-dependent
  // members). The presenter must report the same one; if it doesn't, the
  // presenter's layout here doesn't match the SDK library's, and present mode
  // would crash, so refuse instead.
  auto* provider =
      static_cast<rex::ui::vulkan::VulkanProvider*>(VulkanGraphicsSystem()->provider());
  const rex::ui::vulkan::VulkanDevice* dev = provider ? provider->vulkan_device() : nullptr;
  if (!dev) {
    Log("present mode: no Vulkan device from the SDK's graphics provider");
    return false;
  }
  if (presenter->vulkan_device() != dev) {
    Log("present mode: the SDK presenter's layout doesn't match these headers; refusing");
    return false;
  }
  if (!dev->properties().dynamicRendering) {
    Log("present mode: the SDK's Vulkan device doesn't have dynamic rendering enabled");
    return false;
  }
  // The renderer calls the Vulkan loader's exported functions directly, which
  // is only valid if the SDK loaded the same loader library.
  void* loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
  void* ours = loader ? dlsym(loader, "vkGetInstanceProcAddr") : nullptr;
  if (loader) dlclose(loader);
  if (!ours ||
      reinterpret_cast<void*>(dev->vulkan_instance()->functions().vkGetInstanceProcAddr) != ours) {
    Log("present mode: the SDK uses a different Vulkan loader than RePiGgle2");
    return false;
  }
  out->instance = dev->vulkan_instance()->instance();
  out->physical_device = dev->physical_device();
  out->device = dev->device();
  out->queue_family = dev->queue_family_graphics_compute();
  out->with_queue = [dev](const std::function<void(VkQueue)>& fn) {
    const auto acquisition = dev->AcquireQueue(dev->queue_family_graphics_compute(), 0);
    fn(acquisition.queue());
  };
  out->cmd_begin_rendering = dev->functions().vkCmdBeginRendering;
  out->cmd_end_rendering = dev->functions().vkCmdEndRendering;
  // The SDK doesn't enable textureCompressionBC (it decodes BC itself).
  out->bc_textures = false;
  // Without this the SDK keeps drawing and presenting (see the top of file).
  if (!RedirectSetSkip(VulkanGraphicsSystem())) {
    Log("present mode: couldn't redirect set_skip_gpu_draw; refusing");
    return false;
  }
  Log("present mode: the SDK's draws, resolves and presents are skipped from now on");
  return out->cmd_begin_rendering && out->cmd_end_rendering;
}

// Called at the game's Present (8261F990) instead of Renderer::EndFrame.
void PresentFrame(Renderer* r) {
  auto* presenter = SdkPresenter();
  if (!presenter || !r->HasFrame()) {
    r->EndFrame(nullptr);
    return;
  }
  bool ended = false;
  // The presenter's output image at the size frames are drawn at, so a main
  // scale above 1 reaches the screen instead of being scaled back to 720p.
  uint32_t fw = 1280, fh = 720;
  r->FrameSize(&fw, &fh);
  presenter->RefreshGuestOutput(
      fw, fh, 1280, 720, [&](rex::ui::Presenter::GuestOutputRefreshContext& context) {
        auto& vk_context =
            static_cast<rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext&>(
                context);
        context.SetIs8bpc(true);
        PresentTarget t;
        t.image = vk_context.image();
        t.view = vk_context.image_view();
        t.format = rex::ui::vulkan::VulkanPresenter::kGuestOutputFormat;
        t.width = fw;
        t.height = fh;
        t.written_before = vk_context.image_ever_written_previously();
        r->EndFrame(&t);
        ended = true;
        return true;
      });
  if (!ended) r->EndFrame(nullptr);
}

}  // namespace repiggle2::native

// VdSwap (the kernel import) writes the swap packet into the ring buffer; its
// last dword is the "skip this frame's GPU work" flag. In present mode set it
// on every frame, before the command processor can see the packet. The SDK's
// own VdSwap is in librexruntime.so; this definition takes precedence for the
// game's call and reaches the original through RTLD_NEXT.
extern "C" void __imp__VdSwap(PPCContext& __restrict ctx, uint8_t* base) {
  using VdSwapFn = void (*)(PPCContext&, uint8_t*);
  static const VdSwapFn original =
      reinterpret_cast<VdSwapFn>(dlsym(RTLD_NEXT, "__imp__VdSwap"));
  const uint32_t buffer = ctx.r3.u32;
  original(ctx, base);
  if (!repiggle2::native::PresentMode() || !repiggle2::native::Renderer::Get()) return;

  // Packet layout written by VdSwap: [0..6] fetch constant, [7] PM4_XE_SWAP
  // header, [8] 'SWAP', [9] front buffer, [10] width, [11] height, [12] skip.
  constexpr uint32_t kSwapSignature = 0x53574150u;  // 'SWAP'
  if (REX_LOAD_U32(buffer + 8 * 4) != kSwapSignature) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
      std::printf("[RP2-NATIVE] VdSwap packet not where expected; the SDK keeps presenting\n");
      std::fflush(stdout);
    }
    return;
  }
  REXCVAR_SET(adaptive_frameskip, true);
  REX_STORE_U32(buffer + 12 * 4, 1u);
  if (auto* rt = rex::Runtime::instance()) {
    if (auto* gs = rt->graphics_system()) gs->set_skip_gpu_draw(true);
  }
}
