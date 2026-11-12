/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/graphics/graphics_system.h>
#include <rex/system/guest_locks.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

#include <rex/cvar.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/frame_pacing.h>
#include <rex/perf/frame_rate.h>
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/net/session.h>
#include <rex/ppc/context.h>
#include <rex/stream.h>
#include <rex/system/kernel_state.h>
#include <rex/system/thread_state.h>
#include <rex/system/xthread.h>
#include <rex/ui/graphics_provider.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif  // REX_PLATFORM_WIN32

REXCVAR_DEFINE_STRING(swap_post_effect, "none", "GPU",
                      "Anti-aliasing of the final image: none, fxaa, fxaa_extreme")
    .allowed({"none", "fxaa", "fxaa_extreme"});

REXCVAR_DEFINE_BOOL(store_shaders, true, "GPU",
                    "Store shaders persistently and load them when loading games to avoid "
                    "runtime spikes and freezes when playing the game not for the first time.");

namespace {

rex::graphics::CommandProcessor::SwapPostEffect ParseSwapPostEffect(
    const std::string& effect_name) {
  std::string lowered = effect_name;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) {
    c = static_cast<unsigned char>(std::tolower(c));
    return c == '-' ? '_' : char(c);
  });
  if (lowered == "fxaa") {
    return rex::graphics::CommandProcessor::SwapPostEffect::kFxaa;
  }
  if (lowered == "fxaa_extreme" || lowered == "extreme") {
    return rex::graphics::CommandProcessor::SwapPostEffect::kFxaaExtreme;
  }
  return rex::graphics::CommandProcessor::SwapPostEffect::kNone;
}

// The command processor swap_post_effect changes go to while it exists.
std::atomic<rex::graphics::CommandProcessor*> g_swap_post_effect_target{nullptr};
}  // namespace

namespace rex::graphics {

// Nvidia Optimus/AMD PowerXpress support.
// These exports force the process to trigger the discrete GPU in multi-GPU
// systems.
// https://developer.download.nvidia.com/devzone/devcenter/gamegraphics/files/OptimusRenderingPolicies.pdf
// https://stackoverflow.com/questions/17458803/amd-equivalent-to-nvoptimusenablement
#if REX_PLATFORM_WIN32
extern "C" {
__declspec(dllexport) uint32_t NvOptimusEnablement = 0x00000001;
__declspec(dllexport) uint32_t AmdPowerXpressRequestHighPerformance = 1;
}  // extern "C"
#endif  // REX_PLATFORM_WIN32

GraphicsSystem::GraphicsSystem() : vsync_worker_running_(false) {}

GraphicsSystem::~GraphicsSystem() = default;

X_STATUS GraphicsSystem::SetupPresentation(ui::WindowedAppContext* app_context) {
  if (presenter_) {
    return X_STATUS_SUCCESS;
  }

  if (!provider_) {
    CreateProvider(true);
    if (!provider_) {
      REXGPU_ERROR("Unable to create graphics provider");
      return X_STATUS_UNSUCCESSFUL;
    }
    provider_supports_presentation_ = true;
  } else if (!provider_supports_presentation_) {
    // A prior SetupGuestGpu built a headless provider; backends like Vulkan
    // need swapchain support baked in at provider creation time.
    REXGPU_ERROR("SetupPresentation called after headless SetupGuestGpu; call order is reversed");
    return X_STATUS_UNSUCCESSFUL;
  }

  app_context_ = app_context;
  auto loss_cb = [this](bool is_responsible, bool statically_from_ui_thread) {
    OnHostGpuLossFromAnyThread(is_responsible);
  };
  if (app_context_) {
    // Presenter creation must happen on the UI thread.
    app_context_->CallInUIThreadSynchronous(
        [this, loss_cb]() { presenter_ = provider_->CreatePresenter(loss_cb); });
  } else {
    // Offscreen path (e.g. capturing guest output without a window).
    presenter_ = provider_->CreatePresenter(loss_cb);
  }

  if (!presenter_) {
    REXGPU_ERROR("Unable to create presenter");
    return X_STATUS_UNSUCCESSFUL;
  }
  return X_STATUS_SUCCESS;
}

X_STATUS GraphicsSystem::SetupGuestGpu(runtime::FunctionDispatcher* function_dispatcher,
                                       system::KernelState* kernel_state) {
  memory_ = function_dispatcher->memory();
  function_dispatcher_ = function_dispatcher;
  kernel_state_ = kernel_state;

  // Headless path: no one set up presentation, so build a no-presentation
  // provider just for the command processor.
  if (!provider_) {
    CreateProvider(false);
    provider_supports_presentation_ = false;
  }

  // Create command processor. This will spin up a thread to process all
  // incoming ringbuffer packets.
  command_processor_ = CreateCommandProcessor();
  if (!command_processor_->Initialize()) {
    REXGPU_ERROR("Unable to initialize command processor");
    return X_STATUS_UNSUCCESSFUL;
  }
  command_processor_->SetDesiredSwapPostEffect(ParseSwapPostEffect(REXCVAR_GET(swap_post_effect)));
  // Applies live: the command processor switches the effect on its thread.
  g_swap_post_effect_target.store(command_processor_.get(), std::memory_order_release);
  static std::once_flag swap_post_effect_callback_registered;
  std::call_once(swap_post_effect_callback_registered, [] {
    rex::cvar::RegisterChangeCallback(
        "swap_post_effect", [](std::string_view, std::string_view value) {
          if (auto* command_processor = g_swap_post_effect_target.load(std::memory_order_acquire)) {
            command_processor->SetDesiredSwapPostEffect(ParseSwapPostEffect(std::string(value)));
          }
        });
  });

  // Register GPU MMIO handlers
  // GPU registers are at 0x7FC80000-0x7FCFFFFF
  memory_->AddVirtualMappedRange(0x7FC80000,  // base address
                                 0xFFFF0000,  // mask
                                 0x0000FFFF,  // size (64KB)
                                 this,        // context (GraphicsSystem*)
                                 reinterpret_cast<runtime::MMIOReadCallback>(ReadRegisterThunk),
                                 reinterpret_cast<runtime::MMIOWriteCallback>(WriteRegisterThunk));

  // Guest vblank timer based on the configured guest video mode, or the rate a
  // game picked for its frame rate (rex::graphics::SetGuestVblankRate).
  vsync_worker_running_ = true;
  vsync_worker_thread_ = system::object_ref<system::XHostThread>(
      new system::XHostThread(kernel_state_, 128 * 1024, 0, [this]() {
        system::X_VIDEO_MODE video_mode;
        kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
        double refresh_rate_hz = std::max(1.0, double(float(video_mode.refresh_rate)));
        uint64_t guest_tick_frequency = chrono::Clock::guest_tick_frequency();
        uint64_t vsync_interval_ticks =
            std::max(uint64_t(1), uint64_t(double(guest_tick_frequency) / refresh_rate_hz));
        uint64_t no_vsync_interval_ticks = std::max(uint64_t(1), guest_tick_frequency / 1000);
        uint64_t last_frame_time = chrono::Clock::QueryGuestTickCount();
#if REX_PLATFORM_WIN32
        // For the frame rate cap: a high resolution waitable timer sleeps
        // closer to the next vblank than Sleep's milliseconds (Windows 10
        // 1803+; without it, the 1 ms sleeps below as before).
        HANDLE precise_timer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif  // REX_PLATFORM_WIN32
        // Locking to the display: the host vblank last seen, and the one the
        // guest vblank was last fired at.
        uint64_t host_vblank_seen = 0;
        uint64_t host_vblank_fired = 0;
        bool was_locked = false;
        uint32_t logged_divisor = 0;
        int64_t logged_time_ns = 0;
        while (vsync_worker_running_) {
          uint64_t current_time = chrono::Clock::QueryGuestTickCount();
          double game_rate_hz = rex::graphics::GetGuestVblankRate();
          const bool display_rate = game_rate_hz == rex::graphics::kGuestVblankRateDisplay;
          if (display_rate) {
            // The display's refresh rate (60 until it's measured).
            game_rate_hz = rex::graphics::GetHostRefreshRate();
            if (game_rate_hz <= 0.0) {
              game_rate_hz = 60.0;
            }
          }

          // With host vsync, a rate that is the display's refresh rate or a
          // whole fraction of it fires on every k-th display vblank instead
          // of a timer of its own: a timer drifts against the display (60.00
          // vs a 59.95 Hz display, 144.0 vs 143.9), and every so often two
          // frames land in one refresh and none in the next - a skipped and a
          // doubled frame. Not online (the timing there stays as it was), and
          // only while the display's vblanks come steadily.
          uint32_t lock_divisor = 0;
          rex::graphics::HostVblankInfo host = rex::graphics::GetHostVblank();
          const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
          if (game_rate_hz > 0.0 && game_rate_hz < 500.0 && rex::graphics::IsHostVsync() &&
              host.stable && host.period_ns > 0.0 &&
              now_ns - host.time_ns < int64_t(host.period_ns * 3.0) &&
              !rex::net::IsGameSessionOpen()) {
            const double host_hz = 1.0e9 / host.period_ns;
            const double divisor = std::round(host_hz / game_rate_hz);
            if (display_rate) {
              lock_divisor = 1;
            } else if (divisor >= 1.0 && divisor <= 8.0 &&
                       std::abs(host_hz / divisor - game_rate_hz) <= game_rate_hz * 0.015) {
              lock_divisor = uint32_t(divisor);
            }
          }
          if (lock_divisor != logged_divisor && now_ns - logged_time_ns > 2'000'000'000) {
            // Once per change (at most every 2 s), for logs from players.
            if (lock_divisor) {
              REXLOG_INFO("GPU VSync: guest vblank locked to the display ({:.2f} Hz / {})",
                          1.0e9 / host.period_ns, lock_divisor);
            } else if (logged_divisor) {
              REXLOG_INFO("GPU VSync: guest vblank on its own timer ({:.2f} Hz)", game_rate_hz);
            }
            logged_divisor = lock_divisor;
            logged_time_ns = now_ns;
          }
          if (lock_divisor) {
            if (!was_locked) {
              // Fire on the next display vblank.
              host_vblank_seen = host.count;
              host_vblank_fired = host.count >= lock_divisor ? host.count - lock_divisor : 0;
              was_locked = true;
            }
            const auto timeout = std::chrono::nanoseconds(int64_t(host.period_ns * 3.0));
            if (rex::graphics::WaitForHostVblank(host_vblank_seen, timeout, host)) {
              host_vblank_seen = host.count;
              if (host.count - host_vblank_fired >= lock_divisor) {
                MarkVblank();
                host_vblank_fired = host.count;
                last_frame_time = chrono::Clock::QueryGuestTickCount();
              }
              continue;
            }
            // The display's vblanks stopped (minimized, moved, lost): the
            // timer below until they're back.
          }
          if (was_locked) {
            // Back to the timer: go on from now (one vblank, not a burst for
            // the time spent waiting).
            was_locked = false;
            current_time = chrono::Clock::QueryGuestTickCount();
            last_frame_time = current_time;
          }

          uint64_t interval_ticks;
          if (game_rate_hz > 0.0) {
            interval_ticks =
                std::max(uint64_t(1), uint64_t(double(guest_tick_frequency) / game_rate_hz));
          } else {
            interval_ticks = REXCVAR_GET(vsync) ? vsync_interval_ticks : no_vsync_interval_ticks;
          }
          // The guest clock can read a tick lower than before (a re-based
          // snapshot): unsigned, current - last would wrap to ~1.8e19 and this
          // loop would fire vblanks forever (an interrupt storm, FPS < 10).
          if (current_time < last_frame_time) {
            last_frame_time = current_time;
          }
          // After a long stall, catch up a few vblanks, not the whole backlog.
          if (current_time - last_frame_time > 8 * interval_ticks) {
            last_frame_time = current_time - 8 * interval_ticks;
          }
          while (current_time - last_frame_time >= interval_ticks) {
            MarkVblank();
            last_frame_time += interval_ticks;
          }
          if (game_rate_hz > 0.0 && game_rate_hz < 500.0) {
            // A frame rate cap: sleeping is only about millisecond-precise, so
            // get close and yield for the rest to keep the frames evenly
            // spaced (144 Hz is under 7 ms).
            current_time = chrono::Clock::QueryGuestTickCount();
            const uint64_t next_vblank = last_frame_time + interval_ticks;
            const uint64_t remaining = next_vblank > current_time ? next_vblank - current_time : 0;
#if REX_PLATFORM_WIN32
            // With the precise timer only the last 0.2 ms is yielded (it was
            // the last 2 ms, ~12% of a core at 60 Hz).
            if (precise_timer && remaining > guest_tick_frequency / 2500) {
              LARGE_INTEGER due;
              due.QuadPart = -int64_t((remaining - guest_tick_frequency / 5000) * 10000000 /
                                      guest_tick_frequency);
              if (SetWaitableTimerEx(precise_timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                WaitForSingleObject(precise_timer, INFINITE);
                continue;
              }
            }
#endif  // REX_PLATFORM_WIN32
            if (remaining > guest_tick_frequency / 500) {
              rex::thread::Sleep(std::chrono::milliseconds(1));
            } else {
              rex::thread::MaybeYield();
            }
          } else {
            rex::thread::Sleep(std::chrono::milliseconds(1));
          }
        }
#if REX_PLATFORM_WIN32
        if (precise_timer) {
          CloseHandle(precise_timer);
        }
#endif  // REX_PLATFORM_WIN32
        return 0;
      }));
  // TODO: set_can_debugger_suspend not yet ported
  // vsync_worker_thread_->set_can_debugger_suspend(true);
  vsync_worker_thread_->set_name("GPU VSync");
  vsync_worker_thread_->Create();

  return X_STATUS_SUCCESS;
}

void GraphicsSystem::Shutdown() {
  if (command_processor_) {
    g_swap_post_effect_target.store(nullptr, std::memory_order_release);
    command_processor_->Shutdown();
    command_processor_.reset();
  }

  if (vsync_worker_thread_) {
    vsync_worker_running_ = false;
    vsync_worker_thread_->Wait(0, 0, 0, nullptr);
    vsync_worker_thread_.reset();
  }

  if (presenter_) {
    if (app_context_) {
      app_context_->CallInUIThreadSynchronous([this]() { presenter_.reset(); });
    }
    // If there's no app context (thus the presenter is owned by the thread that
    // initialized the GraphicsSystem) or can't be queueing UI thread calls
    // anymore, shutdown anyway.
    presenter_.reset();
  }

  provider_.reset();
}

void GraphicsSystem::OnHostGpuLossFromAnyThread([[maybe_unused]] bool is_responsible) {
  // TODO(Triang3l): Somehow gain exclusive ownership of the Provider (may be
  // used by the command processor, the presenter, and possibly anything else,
  // it's considered free-threaded, except for lifetime management which will be
  // involved in this case) and reset it so a new host GPU API device is
  // created. Then ask the command processor to reset itself in its thread, and
  // ask the UI thread to reset the Presenter (the UI thread manages its
  // lifetime - but if there's no WindowedAppContext, either don't reset it as
  // in this case there's no user who needs uninterrupted gameplay, or somehow
  // protect it with a mutex so any thread can be considered a UI thread and
  // reset).
  if (host_gpu_loss_reported_.test_and_set(std::memory_order_relaxed)) {
    return;
  }
  rex::FatalError("Graphics device lost (probably due to an internal error)");
}

uint32_t GraphicsSystem::ReadRegisterThunk(void* ppc_context, GraphicsSystem* gs, uint32_t addr) {
  return gs->ReadRegister(addr);
}

void GraphicsSystem::WriteRegisterThunk(void* ppc_context, GraphicsSystem* gs, uint32_t addr,
                                        uint32_t value) {
  gs->WriteRegister(addr, value);
}

uint32_t GraphicsSystem::ReadRegister(uint32_t addr) {
  uint32_t r = (addr & 0xFFFF) / 4;

  switch (r) {
    case 0x0F00:  // RB_EDRAM_TIMING
      return 0x08100748;
    case 0x0F01:  // RB_BC_CONTROL
      return 0x0000200E;
    case 0x194C: {  // R500_D1MODE_V_COUNTER
      system::X_VIDEO_MODE video_mode;
      kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
      return std::min(uint32_t(video_mode.display_height), uint32_t(0x0FFF));
    }
    case 0x1951:    // interrupt status
      return 1;     // vblank
    case 0x1961: {  // AVIVO_D1MODE_VIEWPORT_SIZE
      // Maximum [width(0x0FFF), height(0x0FFF)].
      system::X_VIDEO_MODE video_mode;
      kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
      uint32_t viewport_width = std::min(uint32_t(video_mode.display_width), uint32_t(0x0FFF));
      uint32_t viewport_height = std::min(uint32_t(video_mode.display_height), uint32_t(0x0FFF));
      return (viewport_width << 16) | viewport_height;
    }
    default:
      if (!register_file_.GetRegisterInfo(r)) {
        REXGPU_DEBUG("GPU: Read from unknown register ({:04X})", r);
      }
  }

  assert_true(r < RegisterFile::kRegisterCount);
  return register_file_.values[r];
}

void GraphicsSystem::WriteRegister(uint32_t addr, uint32_t value) {
  uint32_t r = (addr & 0xFFFF) / 4;

  switch (r) {
    case 0x01C5:  // CP_RB_WPTR
      command_processor_->UpdateWritePointer(value);
      break;
    case 0x1844:  // AVIVO_D1GRPH_PRIMARY_SURFACE_ADDRESS
      break;
    default:
      REXGPU_WARN("Unknown GPU register {:04X} write: {:08X}", r, value);
      break;
  }

  assert_true(r < RegisterFile::kRegisterCount);
  register_file_.values[r] = value;
}

void GraphicsSystem::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  command_processor_->InitializeRingBuffer(ptr, size_log2);
}

void GraphicsSystem::EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
  command_processor_->EnableReadPointerWriteBack(ptr, block_size_log2);
}

void GraphicsSystem::SetInterruptCallback(uint32_t callback, uint32_t user_data) {
  interrupt_callback_ = callback;
  interrupt_callback_data_ = user_data;
  REXGPU_INFO("SetInterruptCallback({:08X}, {:08X})", callback, user_data);
}

void GraphicsSystem::DispatchInterruptCallback(uint32_t source, uint32_t cpu) {
  if (!interrupt_callback_) {
    return;
  }

  auto thread = system::XThread::GetCurrentThread();
  assert_not_null(thread);

  // Pick a CPU, if needed. We're going to guess 2. Because.
  if (cpu == 0xFFFFFFFF) {
    cpu = 2;
  }
  thread->SetActiveCpu(cpu);

  // REXGPU_INFO("Dispatching GPU interrupt at {:08X} w/ mode {} on cpu {}",
  //          interrupt_callback_, source, cpu);

  uint64_t args[] = {source, interrupt_callback_data_};
  std::unique_lock<std::recursive_mutex> gate;  // rollback3: not while a rewind restores guest memory
  if (rex::system::InterruptGateOn()) gate = std::unique_lock<std::recursive_mutex>(rex::system::InterruptGate());
  function_dispatcher_->ExecuteInterrupt(thread->thread_state(), interrupt_callback_, args,
                                         rex::countof(args));
}

uint32_t GraphicsSystem::DispatchInterruptOnGuestThread(uint32_t source, uint32_t cpu) {
  if (!interrupt_callback_) {
    return 0;
  }
  auto thread = system::XThread::GetCurrentThread();
  if (!thread || !thread->is_guest_thread()) {
    DispatchInterruptCallback(source, cpu);
    return 0;
  }
  if (cpu == 0xFFFFFFFF) {
    cpu = 2;
  }
  PPCContext* context = thread->thread_state()->context();
  // The handler runs on this thread's context: everything the code that was
  // interrupted had in its registers comes back afterwards. Byte copies, so
  // the check below compares exactly what was saved.
  PPCContext saved_context;
  std::memcpy(&saved_context, context, sizeof(PPCContext));
  // The host FP control word (rounding, flush-to-zero) isn't in the copy: the
  // recompiled code caches it in fpscr and only sets it again when the cached
  // value says it changed, so the handler's changes would stay.
  const uint32_t saved_host_fp = context->fpscr.getcsr();
  uint8_t* pcr = memory_->TranslateVirtual(static_cast<uint32_t>(context->r13.u64));
  const uint32_t saved_tls = memory::load_and_swap<uint32_t>(pcr);
  const uint8_t saved_cpu = thread->active_cpu();
  thread->SetGuestActiveCpu(uint8_t(cpu));
  uint64_t args[] = {source, interrupt_callback_data_};
  {
    std::unique_lock<std::recursive_mutex> gate;  // rollback3: not while a rewind restores guest memory
    if (rex::system::InterruptGateOn()) gate = std::unique_lock<std::recursive_mutex>(rex::system::InterruptGate());
    function_dispatcher_->ExecuteInterrupt(thread->thread_state(), interrupt_callback_, args,
                                           rex::countof(args));
  }
  thread->SetGuestActiveCpu(saved_cpu);
  std::memcpy(context, &saved_context, sizeof(PPCContext));
  constexpr uint32_t kHostFpGuestBits = ppc::FPSCRRegister::GuestMask;
  context->fpscr.setcsr((context->fpscr.getcsr() & ~kHostFpGuestBits) |
                        (saved_host_fp & kHostFpGuestBits));
  // ExecuteInterrupt puts the TLS pointer back, except when the handler
  // couldn't run.
  if (memory::load_and_swap<uint32_t>(pcr) != saved_tls) {
    memory::store_and_swap<uint32_t>(pcr, saved_tls);
  }

  // What the interrupted code sees now, against what it had (expected 0).
  uint32_t mismatches = 0;
  if (std::memcmp(context, &saved_context, sizeof(PPCContext)) != 0) {
    mismatches |= 1;
  }
  if ((context->fpscr.getcsr() & kHostFpGuestBits) != (saved_host_fp & kHostFpGuestBits)) {
    mismatches |= 2;
  }
  if (memory::load_and_swap<uint32_t>(pcr) != saved_tls) {
    mismatches |= 4;
  }
  if (thread->active_cpu() != saved_cpu) {
    mismatches |= 8;
  }
  assert_zero(mismatches);
  return mismatches;
}

system::INativeGpu* GraphicsSystem::native_gpu() const {
  if (!command_processor_ || !command_processor_->native_mode()) {
    return nullptr;
  }
  return command_processor_.get();
}

void GraphicsSystem::MarkVblank() {
  // TODO: Enable profiling once ported
  // SCOPE_profile_cpu_f("gpu");

  rex::perf::LatencyLog("vblank");
  // Increment vblank counter (so the game sees us making progress).
  if (command_processor_) {
    command_processor_->increment_counter();
  }

  // TODO(benvanik): we shouldn't need to do the dispatch here, but there's
  //     something wrong and the CP will block waiting for code that
  //     needs to be run in the interrupt.
  DispatchInterruptCallback(0, 2);

  // Native renderer: a drain stopped before the vsync wait may go on now.
  if (command_processor_) {
    command_processor_->SignalNativeRingProgress();
  }
}

void GraphicsSystem::ClearCaches() {
  command_processor_->CallInThread([&]() { command_processor_->ClearCaches(); });
}

void GraphicsSystem::InvalidateGpuMemory() {
  command_processor_->CallInThread([&]() { command_processor_->InvalidateGpuMemory(); });
}

void GraphicsSystem::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                             uint32_t title_id, bool blocking) {
  if (!REXCVAR_GET(store_shaders)) {
    return;
  }
  if (blocking) {
    if (command_processor_->is_paused()) {
      // Safe to run on any thread while the command processor is paused, no
      // race condition.
      command_processor_->InitializeShaderStorage(cache_root, title_id, true);
    } else {
      rex::thread::Fence fence;
      command_processor_->CallInThread([this, cache_root, title_id, &fence]() {
        command_processor_->InitializeShaderStorage(cache_root, title_id, true);
        fence.Signal();
      });
      fence.Wait();
    }
  } else {
    command_processor_->CallInThread([this, cache_root, title_id]() {
      command_processor_->InitializeShaderStorage(cache_root, title_id, false);
    });
  }
}

void GraphicsSystem::Pause() {
  paused_ = true;
  command_processor_->Pause();
}

void GraphicsSystem::Resume() {
  paused_ = false;
  command_processor_->Resume();
}

bool GraphicsSystem::Save(::rex::stream::ByteStream* stream) {
  stream->Write<uint32_t>(interrupt_callback_);
  stream->Write<uint32_t>(interrupt_callback_data_);
  return command_processor_->Save(stream);
}

bool GraphicsSystem::Restore(::rex::stream::ByteStream* stream) {
  interrupt_callback_ = stream->Read<uint32_t>();
  interrupt_callback_data_ = stream->Read<uint32_t>();
  return command_processor_->Restore(stream);
}

}  // namespace rex::graphics
