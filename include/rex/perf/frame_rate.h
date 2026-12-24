/**
 * @file        perf/frame_rate.h
 * @brief       Guest frame rate tracking, available in every build config.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace rex::perf {

// Called once per guest swap (VdSwap) by the command processor.
void RecordGuestSwap();

// Total guest swaps since startup.
uint64_t GetGuestSwapCount();

// Times between the latest guest swaps in milliseconds, oldest first (up to
// the last 255). Returns how many were written.
size_t GetGuestFrameTimes(float* out_ms, size_t max_count);

// Called after each successful host present (the real cadence on the screen,
// what RTSS / PresentMon see). new_guest_frame: it shows a guest frame that
// wasn't presented before (its swap -> present latency is recorded).
void RecordHostPresent(bool new_guest_frame);
uint64_t GetHostPresentCount();
// Times between the latest host presents in milliseconds, oldest first (up to
// the last 255). Returns how many were written.
size_t GetHostPresentIntervals(float* out_ms, size_t max_count);
// Guest swap -> host present latencies of the latest new guest frames in
// milliseconds, oldest first (up to the last 255).
size_t GetGuestToPresentLatencies(float* out_ms, size_t max_count);

// Input latency probe (debug cvar latency_log): "[Latency] <event>" log lines
// with the steady clock in milliseconds (QPC milliseconds on Windows, the
// clock PresentMon --qpc_time_ms uses), for a press's way to the screen.
// Lines are written for 400 ms after a new button press the guest read
// (LatencyOpenWindow), so a whole session doesn't flood the log.
bool IsLatencyLogging();
void LatencyOpenWindow();
bool IsLatencyWindowOpen();
void LatencyLog(const char* event, uint64_t a = 0, uint64_t b = 0);
// Guest VdSwap calls (the guest thread's end of a frame), for the probe.
uint64_t RecordGuestVdSwap();
// Called after every guest VdSwap, on its thread (the game measures its pictures with it); nullptr = off.
void SetGuestVdSwapHook(void (*hook)());
uint64_t GetGuestVdSwapCount();

// Guest frontbuffer size (before resolution scaling) of the latest swap.
void RecordGuestFrontbuffer(uint32_t width, uint32_t height);

// Draw resolution scale the GPU backend renders with, and the one the config
// asked for (higher when an upscaler quality mode renders below it).
void SetDrawResolutionScale(uint32_t x, uint32_t y, uint32_t requested_x, uint32_t requested_y);
// Rendering below 1x: the percent of the 1x resolution the game is drawn at
// (100 = off).
void SetDrawResolutionPercent(uint32_t percent);
// The output the GPU backend presents (DLSS / FSR upscale the scene to it), in
// hundredths of the guest frontbuffer size (any resolution isn't a whole scale).
void SetDrawResolutionOutputE100(uint32_t x, uint32_t y);
// The native renderer was latched on at startup (gpu_native_renderer).
void SetNativeRendererActive(bool active);

struct RenderInfo {
  uint32_t frontbuffer_width = 0;
  uint32_t frontbuffer_height = 0;
  uint32_t scale_x = 0;
  uint32_t scale_y = 0;
  uint32_t requested_scale_x = 0;
  uint32_t requested_scale_y = 0;
  uint32_t percent = 100;
  // 0 = not known (requested_scale then).
  uint32_t output_e100_x = 0;
  uint32_t output_e100_y = 0;
  bool native_renderer = false;

  // The pixels the game renders at (below 1x: the part of the 1x frame it's
  // drawn in) and the output the backend presents (NVIDIA DLSS / AMD FSR
  // upscale the scene to it) - what the F3 overlay and the settings menu show.
  uint32_t render_width() const { return frontbuffer_width * scale_x * percent / 100; }
  uint32_t render_height() const { return frontbuffer_height * scale_y * percent / 100; }
  uint32_t output_width() const {
    return output_e100_x ? uint32_t((uint64_t(frontbuffer_width) * output_e100_x + 50) / 100)
                         : frontbuffer_width * (requested_scale_x > scale_x ? requested_scale_x
                                                                            : scale_x);
  }
  uint32_t output_height() const {
    return output_e100_y ? uint32_t((uint64_t(frontbuffer_height) * output_e100_y + 50) / 100)
                         : frontbuffer_height * (requested_scale_y > scale_y ? requested_scale_y
                                                                             : scale_y);
  }
};
RenderInfo GetRenderInfo();

// Texture cache activity, for the perf_report debug command (totals since
// startup; the reader takes differences). Written by the GPU thread.
struct TextureCacheStats {
  std::atomic<uint64_t> created{0};             // host textures created
  std::atomic<uint64_t> destroyed{0};           // destroyed by the memory limits
  std::atomic<uint64_t> loaded{0};              // texture data uploads (guest or replacement)
  std::atomic<uint64_t> replacement_uploads{0}; // uploads from replacement images
  std::atomic<uint64_t> replacement_lookups{0}; // texture lookups checked for a replacement
  std::atomic<uint64_t> replacement_hashes{0};  // full replacement key hashes of guest data
  std::atomic<uint64_t> replacement_hash_ns{0};
  std::atomic<uint64_t> replacement_decodes{0}; // image files decoded on the GPU thread
  std::atomic<uint64_t> replacement_decode_ns{0};
  // Replacements decoded in the background (texture_replace_async).
  std::atomic<uint64_t> replacement_async_loads{0};
  std::atomic<uint64_t> replacement_async_ns{0};
  // Current values.
  std::atomic<uint64_t> memory_bytes{0};        // host memory of the cached textures
  std::atomic<uint32_t> limit_soft_mb{0};
  std::atomic<uint32_t> limit_hard_mb{0};
  std::atomic<uint64_t> vram_usage_bytes{0};    // the process's local video memory use
  std::atomic<uint64_t> vram_budget_bytes{0};   // the OS budget for it
};
TextureCacheStats& GetTextureCacheStats();

// Shader translations and pipeline (PSO) creations since startup, and how many
// of them the startup storage warm-up did (the rest happened at first use).
struct PipelineCacheStats {
  std::atomic<uint64_t> shader_translations{0};
  std::atomic<uint64_t> pipelines_created{0};
  std::atomic<uint64_t> storage_shader_translations{0};
  std::atomic<uint64_t> storage_pipelines_created{0};
  std::atomic<uint64_t> storage_ms{0};
  // Ahead-of-time (XenosRecomp) pipelines created, and pipelines not eligible.
  std::atomic<uint64_t> aot_pipelines{0};
  std::atomic<uint64_t> aot_ineligible{0};
  std::atomic<uint64_t> storage_aot_pipelines{0};
  // Draws with an ahead-of-time pipeline vs the runtime translation.
  std::atomic<uint64_t> aot_draws{0};
  std::atomic<uint64_t> runtime_draws{0};
};
PipelineCacheStats& GetPipelineCacheStats();

// Native render target pool (gpu_native_rt_pool): render target updates that
// took the surface-keyed fast path vs the EDRAM ownership map, and direct
// resolves whose source came from the pool vs the ownership walk.
struct RenderTargetPoolStats {
  std::atomic<uint64_t> pool_updates{0};
  std::atomic<uint64_t> edram_updates{0};
  std::atomic<uint64_t> resolve_pool_hits{0};
  std::atomic<uint64_t> resolve_pool_misses{0};
  std::atomic<uint64_t> ownership_changes{0};
};
RenderTargetPoolStats& GetRenderTargetPoolStats();

// GPU time per part of a frame, from timestamp queries (gpu_profile debug
// command). Off unless a measurement is running.
enum class GpuPass : uint32_t {
  kOther,          // everything not below (uploads, index conversion, barriers)
  kDraw,           // the game's draws
  kDrawMemexport,  // the game's draws exporting to memory (with their barriers)
  kRenderTargets,  // render target cache: ownership transfers between host RTs (color)
  kRtTransferDepth,    // ownership transfers into depth render targets (depth part)
  kRtTransferStencil,  // ... their stencil, bit by bit (no stencil reference output)
  kResolve,        // resolves: render target dump to the EDRAM buffer
  kResolveCopy,    // resolves: EDRAM buffer -> (scaled) resolve memory
  kResolveClear,   // clears done as part of resolves
  kTextureLoad,    // texture loading / untiling (incl. resolved textures)
  kSharedMemory,   // guest memory uploads for vertex buffers etc.
  kDlssInputs,     // DLSS/FSR: depth + motion vector compute
  kDlssEvaluate,   // NGX evaluate / FSR dispatch
  kDlssCopyBack,   // upscaler output back into the render target (+ downsample)
  kDlssMirror,     // HUD draws mirrored into the output-size picture
  kDlssFreezeHud,  // copy of the render target at its first resolve
  kDlssCompose,    // compose of the upscaled picture with the presented frame
  kSwap,           // gamma ramp / FXAA of the frontbuffer
  kPresenterGuest, // presenter: guest output effects (CAS, FSR, bilinear)
  kPresenterUi,    // presenter: overlays and UI
  kDrawFocus,      // the game's draws with a pixel shader in gpu_profile_focus_ps
  kCount,
};
const char* GetGpuPassName(GpuPass pass);

struct GpuProfileStats {
  std::atomic<bool> enabled{false};
  std::atomic<uint64_t> pass_ns[size_t(GpuPass::kCount)] = {};
  std::atomic<uint64_t> pass_count[size_t(GpuPass::kCount)] = {};  // timestamped intervals
  // GPU time from the first to the last timestamp of each command processor
  // submission / presenter paint.
  std::atomic<uint64_t> submission_ns{0};
  std::atomic<uint64_t> submissions{0};
  std::atomic<uint64_t> submissions_unprofiled{0};
  std::atomic<uint64_t> paint_ns{0};
  std::atomic<uint64_t> paints{0};
  // GPU idle time between consecutive command processor submissions (presenter
  // paints in between included).
  std::atomic<uint64_t> gap_ns{0};
  // CPU side, command processor thread.
  std::atomic<uint64_t> fence_waits{0};      // waits for the GPU (submission fences)
  std::atomic<uint64_t> fence_wait_ns{0};
  std::atomic<uint64_t> occlusion_queries{0};
  std::atomic<uint64_t> draws{0};
  std::atomic<uint64_t> resolves{0};
  std::atomic<uint64_t> clears_in_place{0};
  std::atomic<uint64_t> memory_upload_batches{0};  // shared memory UploadRanges with work
  std::atomic<uint64_t> memory_upload_bytes{0};
  std::atomic<uint64_t> texture_loads{0};
  std::atomic<uint64_t> texture_load_bytes{0};  // host texture bytes written by loads  // clear draws done as clears (gpu_clear_draws_in_place)
  std::atomic<uint64_t> cp_submissions{0};
  // Presenter (UI thread): time in PaintAndPresent, and in Present itself.
  std::atomic<uint64_t> present_calls{0};
  std::atomic<uint64_t> present_cpu_ns{0};
};
GpuProfileStats& GetGpuProfileStats();
// What the command processor (GPU) thread is doing, for the gpu_state debug
// command (finding where a stall is: waiting for the game, for the GPU, or
// stuck in between). Written by the GPU thread, read by anyone.
enum class GpuThreadWhere : uint32_t {
  kStarting,
  kIdle,          // waiting for the game to submit commands
  kExecuting,     // executing commands
  kWaitRegMem,    // PM4 WAIT_REG_MEM: waiting for a memory / register value
  kFenceWait,     // waiting for a GPU submission to complete
  kQueueOpsWait,  // waiting for out-of-submission queue operations
  kCount,
};
struct GpuThreadState {
  std::atomic<uint32_t> where{0};
  std::atomic<uint64_t> where_since_ms{0};  // host uptime when `where` last changed
  std::atomic<uint64_t> primary_buffers{0}; // ExecutePrimaryBuffer calls
  std::atomic<uint32_t> read_ptr{0};
  std::atomic<uint32_t> write_ptr{0};
  std::atomic<uint32_t> wait_reg_mem_address{0};  // dword address (register or memory)
  std::atomic<uint32_t> wait_reg_mem_ref{0};
  std::atomic<uint32_t> wait_reg_mem_value{0};
  std::atomic<uint32_t> wait_reg_mem_flags{0};
  std::atomic<uint64_t> fence_await{0};
  std::atomic<uint64_t> fence_completed{0};
};
GpuThreadState& GetGpuThreadState();
void SetGpuThreadWhere(GpuThreadWhere where);
const char* GetGpuThreadWhereName(uint32_t where);
inline bool IsGpuProfiling() {
  return GetGpuProfileStats().enabled.load(std::memory_order_relaxed);
}

}  // namespace rex::perf
