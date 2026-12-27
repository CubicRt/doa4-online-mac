#include "render/doa4_native_driver.h"

#include <cstdlib>
#include <format>
#include <string>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_video.h>
#include <backends/imgui_impl_sdlgpu3.h>
#include <imgui.h>

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/ui/ui_system.h>

#include "render/doa4_native_config.h"

namespace doa4::native_render {

namespace {

std::atomic<Doa4NativeGraphicsDriver*> g_active_driver{nullptr};

constexpr Platform CurrentPlatform() noexcept {
#if defined(_WIN32)
  return Platform::kWindows;
#elif defined(__APPLE__)
  return Platform::kMacOS;
#else
  return Platform::kLinux;
#endif
}

constexpr SDL_GPUShaderFormat ToSdlShaderFormat(ShaderFormatKind kind) noexcept {
  switch (kind) {
    case ShaderFormatKind::kDxbc:
      return SDL_GPU_SHADERFORMAT_DXBC;
    case ShaderFormatKind::kSpirv:
      return SDL_GPU_SHADERFORMAT_SPIRV;
    case ShaderFormatKind::kMsl:
      // imgui_impl_sdlgpu3 loads precompiled METALLIB shaders on macOS Metal.
      return SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_METALLIB;
  }
  return SDL_GPU_SHADERFORMAT_DXBC;
}

class ScopedImGuiContext {
 public:
  explicit ScopedImGuiContext(ImGuiContext* ctx) : previous_(ImGui::GetCurrentContext()) {
    ImGui::SetCurrentContext(ctx);
  }
  ~ScopedImGuiContext() { ImGui::SetCurrentContext(previous_); }

  ScopedImGuiContext(const ScopedImGuiContext&) = delete;
  ScopedImGuiContext& operator=(const ScopedImGuiContext&) = delete;

 private:
  ImGuiContext* previous_;
};

}  // namespace

Doa4NativeGraphicsDriver::~Doa4NativeGraphicsDriver() {
  Shutdown();
}

std::string_view Doa4NativeGraphicsDriver::GetName() const {
  return kDriverName;
}

rex::Result<void> Doa4NativeGraphicsDriver::Initialize(rex::IDriverContext& context) {
  (void)context;
  frame_ready_.store(false, std::memory_order_release);
  gpu_discard_active_.store(false, std::memory_order_release);
  swap_count_.store(0, std::memory_order_release);
  present_count_.store(0, std::memory_order_release);
  last_swap_qpc_.store(0, std::memory_order_release);
  last_swap_ordinal_.store(0, std::memory_order_release);
  logged_backend_ = false;
  g_active_driver.store(this, std::memory_order_release);
  return rex::Ok();
}

rex::Result<void> Doa4NativeGraphicsDriver::SetSurface(const rex::NativeWindow& window) {
  if (window.sdl == nullptr) {
    return rex::Err(rex::ErrorCategory::kPlatform,
                    "doa4_native requires an SDL window handle (NativeWindow::sdl is null)");
  }

  // Tear down any previously claimed surface/device before creating a replacement.
  if (device_ || window_ || cmd_ || imgui_initialized_) {
    ReleaseSurfaceResources();
  }

  const SDL_GPUShaderFormat format = ToSdlShaderFormat(DefaultShaderFormat(CurrentPlatform()));
  const char* dbg_env = std::getenv("DOA4_NATIVE_GPU_DEBUG");
  const bool debug_mode = dbg_env != nullptr && dbg_env[0] == '1';

  SDL_GPUDevice* device = SDL_CreateGPUDevice(format, debug_mode, nullptr);
  if (!device) {
    return rex::Err(rex::ErrorCategory::kPlatform,
                    std::format("SDL_CreateGPUDevice failed: {}", SDL_GetError()));
  }

  auto* sdl_window = static_cast<SDL_Window*>(window.sdl);
  if (!SDL_ClaimWindowForGPUDevice(device, sdl_window)) {
    const std::string err = std::format("SDL_ClaimWindowForGPUDevice failed: {}", SDL_GetError());
    SDL_DestroyGPUDevice(device);
    window_ = nullptr;
    device_ = nullptr;
    return rex::Err(rex::ErrorCategory::kPlatform, err);
  }

  device_ = device;
  window_ = sdl_window;

  int px_w = 0;
  int px_h = 0;
  if (SDL_GetWindowSizeInPixels(window_, &px_w, &px_h) && px_w > 0 && px_h > 0) {
    surface_w_ = static_cast<rex::u32>(px_w);
    surface_h_ = static_cast<rex::u32>(px_h);
  }

  if (!logged_backend_) {
    logged_backend_ = true;
    const char* backend_name = SDL_GetGPUDeviceDriver(device_);
    const SDL_GPUTextureFormat swap_fmt = SDL_GetGPUSwapchainTextureFormat(device_, window_);
    REXLOG_INFO("[doa4][NATIVE] SDL_GPU backend='{}' swapchain_format={} debug={} msaa=1",
                backend_name ? backend_name : "unknown", static_cast<int>(swap_fmt), debug_mode);
  }

  return rex::Ok();
}

rex::gpu::FrameStatus Doa4NativeGraphicsDriver::WaitForFrame(rex::u32 timeout_ms) {
  (void)timeout_ms;
  return rex::gpu::FrameStatus{.new_frame = frame_ready_.exchange(false, std::memory_order_acq_rel)};
}

void Doa4NativeGraphicsDriver::ResizeSurface(rex::u32 width, rex::u32 height) {
  surface_w_ = width;
  surface_h_ = height;
}

bool Doa4NativeGraphicsDriver::BeginPresent() {
  if (!device_ || !window_) {
    return false;
  }
  cmd_ = SDL_AcquireGPUCommandBuffer(device_);
  if (!cmd_) {
    return false;
  }

  swapchain_tex_ = nullptr;
  swap_w_ = 0;
  swap_h_ = 0;
  const bool ok =
      SDL_WaitAndAcquireGPUSwapchainTexture(cmd_, window_, &swapchain_tex_, &swap_w_, &swap_h_);
  // Review Focus #1 guard: always submit an acquired command buffer even when the swapchain
  // texture is unavailable (e.g., minimized or zero-sized window) so SDL never leaks it.
  if (!IsSwapchainDrawable(ok, swapchain_tex_ != nullptr, swap_w_, swap_h_)) {
    SDL_SubmitGPUCommandBuffer(cmd_);
    cmd_ = nullptr;
    swapchain_tex_ = nullptr;
    swap_w_ = 0;
    swap_h_ = 0;
    return false;
  }

  SDL_GPUColorTargetInfo color_target{};
  color_target.texture = swapchain_tex_;
  color_target.clear_color = SDL_FColor{0.06f, 0.08f, 0.12f, 1.0f};
  color_target.load_op = SDL_GPU_LOADOP_CLEAR;
  color_target.store_op = SDL_GPU_STOREOP_STORE;

  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd_, &color_target, 1, nullptr);
  if (!pass) {
    SDL_SubmitGPUCommandBuffer(cmd_);
    cmd_ = nullptr;
    swapchain_tex_ = nullptr;
    swap_w_ = 0;
    swap_h_ = 0;
    return false;
  }
  // End the clear pass immediately so RenderOverlays can call ImGui_ImplSDLGPU3_PrepareDrawData
  // (which opens a copy pass) outside any active render pass.
  SDL_EndGPURenderPass(pass);
  return true;
}

void Doa4NativeGraphicsDriver::RenderOverlays(ImDrawData& draw_data) {
  if (!cmd_ || !swapchain_tex_ || draw_data.CmdListsCount == 0) {
    return;
  }

  // ImGuiHost::BuildFrame restores the caller's ImGui context (typically null) before
  // UISystem::DrawOverlays calls RenderOverlays, so fall back to IUISystem's IO context pointer.
  ImGuiContext* ctx = ImGui::GetCurrentContext();
  if (!ctx) {
    if (auto* ui = REX_INTERFACE(rex::ui::IUISystem);
        ui && !ui->IsHeadless() && ui->HasWindow()) {
      ctx = ui->GetImGuiIO().Ctx;
    }
  }
  if (!ctx) {
    return;
  }

  ScopedImGuiContext scope(ctx);

  if (!imgui_initialized_) {
    const SDL_GPUTextureFormat swap_fmt = SDL_GetGPUSwapchainTextureFormat(device_, window_);
    if (swap_fmt == SDL_GPU_TEXTUREFORMAT_INVALID) {
      return;
    }
    ImGui_ImplSDLGPU3_InitInfo init_info{};
    init_info.Device = device_;
    init_info.ColorTargetFormat = swap_fmt;
    init_info.MSAASamples = SDL_GPU_SAMPLECOUNT_1;
    if (!ImGui_ImplSDLGPU3_Init(&init_info)) {
      return;
    }
    imgui_ctx_ = ctx;
    imgui_initialized_ = true;
  } else if (imgui_ctx_ != ctx) {
    return;
  }

  // Lazily creates the sampler and graphics pipeline on first use (no-op once created).
  ImGui_ImplSDLGPU3_NewFrame();
  ImGui_ImplSDLGPU3_PrepareDrawData(&draw_data, cmd_);

  SDL_GPUColorTargetInfo color_target{};
  color_target.texture = swapchain_tex_;
  color_target.load_op = SDL_GPU_LOADOP_LOAD;
  color_target.store_op = SDL_GPU_STOREOP_STORE;

  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd_, &color_target, 1, nullptr);
  if (!pass) {
    return;
  }
  ImGui_ImplSDLGPU3_RenderDrawData(&draw_data, cmd_, pass);
  SDL_EndGPURenderPass(pass);
}

void Doa4NativeGraphicsDriver::EndPresent() {
  if (!cmd_) {
    return;
  }
  SDL_SubmitGPUCommandBuffer(cmd_);
  cmd_ = nullptr;
  swapchain_tex_ = nullptr;
  swap_w_ = 0;
  swap_h_ = 0;
  present_count_.fetch_add(1, std::memory_order_relaxed);
}

void Doa4NativeGraphicsDriver::ReleaseSurfaceResources() {
  if (cmd_) {
    SDL_SubmitGPUCommandBuffer(cmd_);
    cmd_ = nullptr;
    swapchain_tex_ = nullptr;
    swap_w_ = 0;
    swap_h_ = 0;
  }

  if (device_) {
    SDL_WaitForGPUIdle(device_);
  }

  // Review Focus #2 guard: shut down ImGui_ImplSDLGPU3 only when initialized, IUISystem is still
  // alive with an open window, and its live ImGuiContext matches imgui_ctx_.
  if (ShouldShutdownImGuiBackend(imgui_initialized_, imgui_ctx_ != nullptr)) {
    auto* ui = REX_INTERFACE(rex::ui::IUISystem);
    const bool ctx_alive =
        ui && !ui->IsHeadless() && ui->HasWindow() && ui->GetImGuiIO().Ctx == imgui_ctx_;
    if (ctx_alive) {
      ScopedImGuiContext scope(imgui_ctx_);
      ImGui_ImplSDLGPU3_Shutdown();
    }
    imgui_initialized_ = false;
    imgui_ctx_ = nullptr;
  }

  if (device_ && window_) {
    SDL_ReleaseWindowFromGPUDevice(device_, window_);
  }
  window_ = nullptr;

  if (device_) {
    SDL_DestroyGPUDevice(device_);
    device_ = nullptr;
  }

  surface_w_ = 0;
  surface_h_ = 0;
  logged_backend_ = false;
}

void Doa4NativeGraphicsDriver::Shutdown() {
  Doa4NativeGraphicsDriver* expected = this;
  g_active_driver.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
  ReleaseSurfaceResources();
}

rex::u64 Doa4NativeGraphicsDriver::GetSwapCount() const {
  return swap_count_.load(std::memory_order_acquire);
}

rex::u32 Doa4NativeGraphicsDriver::GetLastGuestSwap(rex::i64* qpc_out) const {
  if (qpc_out) {
    *qpc_out = last_swap_qpc_.load(std::memory_order_acquire);
  }
  return last_swap_ordinal_.load(std::memory_order_acquire);
}

rex::savestate::GpuDrain Doa4NativeGraphicsDriver::DrainGpu(rex::u32 timeout_ms) {
  (void)timeout_ms;
  if (!device_) {
    return rex::savestate::GpuDrain::kNoGpu;
  }
  return SDL_WaitForGPUIdle(device_) ? rex::savestate::GpuDrain::kIdle
                                     : rex::savestate::GpuDrain::kTimeout;
}

void Doa4NativeGraphicsDriver::BeginGpuDiscard() {
  gpu_discard_active_.store(true, std::memory_order_release);
}

void Doa4NativeGraphicsDriver::EndGpuDiscard() {
  gpu_discard_active_.store(false, std::memory_order_release);
}

void Doa4NativeGraphicsDriver::ResetGpuDiscard() {
  gpu_discard_active_.store(false, std::memory_order_release);
}

rex::savestate::GpuDiscardStats Doa4NativeGraphicsDriver::GetGpuDiscardStats() const {
  return {};
}

bool Doa4NativeGraphicsDriver::CaptureGuestOutput(rex::gpu::CapturedFrame& out) {
  (void)out;
  return false;
}

bool Doa4NativeGraphicsDriver::GetGpuTimingStats(rex::pace_stats::GpuTimingStats* out) const {
  if (!out) {
    return false;
  }
  rex::pace_stats::GpuTimingStats stats{};
  stats.guest_swap_count = swap_count_.load(std::memory_order_acquire);
  stats.host_present_count = present_count_.load(std::memory_order_acquire);
  stats.gpu_timestamps_valid = false;
  *out = stats;
  return true;
}

std::unique_ptr<rex::IDriver> CreateDoa4NativeDriver() {
  return std::make_unique<Doa4NativeGraphicsDriver>();
}

Doa4NativeGraphicsDriver* ActiveNativeDriver() noexcept {
  return g_active_driver.load(std::memory_order_acquire);
}

}  // namespace doa4::native_render
