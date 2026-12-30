// DOA4 native SDL_GPU graphics driver (Phase 1C 2D/3D backend + ImGui overlay backend).
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/gpu/graphics_driver.h>
#include <rex/guest.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "render/doa4_native_2d.h"
#include "render/doa4_native_3d.h"
#include "render/doa4_native_backend.h"
#include "render/doa4_native_capture.h"
#include "render/doa4_native_shader_cache.h"
#include "render/doa4_native_sync.h"

struct ImGuiContext;
struct SDL_GPUCommandBuffer;
struct SDL_GPUDevice;
struct SDL_GPUTexture;
struct SDL_Window;

namespace doa4::native_render {

class Doa4NativeGraphicsDriver final : public rex::gpu::IGraphicsDriver {
 public:
  Doa4NativeGraphicsDriver() = default;
  ~Doa4NativeGraphicsDriver() override;

  Doa4NativeGraphicsDriver(const Doa4NativeGraphicsDriver&) = delete;
  Doa4NativeGraphicsDriver& operator=(const Doa4NativeGraphicsDriver&) = delete;

  // rex::IDriver
  std::string_view GetName() const override;
  [[nodiscard]] rex::Result<void> Initialize(rex::IDriverContext& context) override;
  void Shutdown() override;

  // rex::gpu::IGraphicsDriver
  rex::gpu::IXenosGraphicsDriver* AsXenos() override { return nullptr; }
  bool RequiresMainThreadPresent() const override { return true; }
  [[nodiscard]] rex::Result<void> SetSurface(const rex::NativeWindow& window) override;
  [[nodiscard]] rex::Result<void> AttachTitle(const rex::TitleInfo& info,
                                              rex::IPhysicalMemory& memory,
                                              rex::IPhysicalWriteWatch& watch,
                                              rex::IGuestInterrupts& interrupts) override;
  void DetachTitle() override;
  rex::gpu::FrameStatus WaitForFrame(rex::u32 timeout_ms) override;
  void ResizeSurface(rex::u32 width, rex::u32 height) override;
  [[nodiscard]] bool BeginPresent() override;
  void RenderOverlays(ImDrawData& draw_data) override;
  void EndPresent() override;
  void OnGuestSwap(bool gpu_discard_active);
  rex::IPhysicalMemory* PhysicalMemory() const noexcept;
  void WatchPhysicalRange(uint32_t phys_addr, uint32_t length, bool allow_soft_watch = true);
  void EndSoftWatchFrame(bool advance_age = true);
  PhysicalDirtyPageTracker& WriteTracker() noexcept { return write_tracker_; }

  // Thread-safe guest shader registration and eviction handoff.
  void RegisterGuestShader(uint32_t handle, ParsedGuestShader shader);
  void EvictGuestShader(uint32_t handle);

  // Thread-safe backend->capture cache cap eviction feedback.
  uint64_t EvictedFeedbackGen() const noexcept;
  bool DrainEvictedFeedback(uint64_t& io_last_gen,
                            std::vector<uint64_t>& out_tex_keys,
                            std::vector<uint64_t>& out_vb_keys,
                            std::vector<uint64_t>& out_ib_keys);

  // Phase 1C bundled 2D+3D frame submission.
  bool SubmitNativeFrame(NativeFrameBundle&& bundle,
                         std::vector<TextureUploadCmd>&& tex_uploads,
                         std::vector<BufferUploadCmd>&& buf_uploads,
                         std::vector<EvictResourceCmd>&& evictions,
                         bool gpu_discard_active);
  // Phase 1B backwards-compatible forwarding overload (Pre-flight Ruling #3).
  bool SubmitNativeFrame(NativeFrameCommands&& frame,
                         std::vector<TextureUploadCmd>&& uploads,
                         bool gpu_discard_active);

  // Title-control / telemetry overrides
  void SetPostEffect(NativePostEffect effect) noexcept;
  NativePostEffect GetPostEffect() const noexcept;
  rex::u64 GetSwapCount() const override;
  rex::u32 GetLastGuestSwap(rex::i64* qpc_out) const override;
  rex::savestate::GpuDrain DrainGpu(rex::u32 timeout_ms) override;
  void BeginGpuDiscard() override;
  void EndGpuDiscard() override;
  void ResetGpuDiscard() override;
  bool IsGpuDiscardActive() const noexcept;
  rex::savestate::GpuDiscardStats GetGpuDiscardStats() const override;
  bool CaptureGuestOutput(rex::gpu::CapturedFrame& out) override;
  bool ReadbackRtAliasToRgba8(uint32_t tex_addr,
                              uint32_t target_w,
                              uint32_t target_h,
                              std::vector<uint8_t>& out_rgba8);
  bool ReadbackRtAliasR32FBatch(std::span<const uint32_t> tex_addrs,
                                std::vector<float>& out_values);
  bool ReadbackDepthSampleR32F(uint32_t depth_tex_addr, float u, float v, float& out_depth);
  bool GetGpuTimingStats(rex::pace_stats::GpuTimingStats* out) const override;

 private:
  class WriteWatchListener final : public rex::IPhysicalWriteListener {
   public:
    WriteWatchListener(PhysicalDirtyPageTracker* tracker,
                       std::atomic<uint64_t>* write_faults,
                       std::atomic<uint64_t>* write_faults_total) noexcept
        : tracker_(tracker),
          write_faults_(write_faults),
          write_faults_total_(write_faults_total) {}
    rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool exact) override {
      if (write_faults_total_ != nullptr) {
        write_faults_total_->fetch_add(1u, std::memory_order_relaxed);
      }
      if (tracker_ == nullptr) {
        return rex::PhysicalRange{0u, 0xFFFFFFFFu};
      }
      uint32_t u_addr = 0u;
      uint32_t u_len = 0xFFFFFFFFu;
      const bool hit =
          tracker_->RecordWriteAndUnwatch(range.address, range.length, exact, u_addr, u_len);
      if (hit && write_faults_ != nullptr) {
        write_faults_->fetch_add(1u, std::memory_order_relaxed);
      }
      return rex::PhysicalRange{u_addr, u_len};
    }

   private:
    PhysicalDirtyPageTracker* tracker_ = nullptr;
    std::atomic<uint64_t>* write_faults_ = nullptr;
    std::atomic<uint64_t>* write_faults_total_ = nullptr;
  };

  class NativeCompatSettings final : public rex::SettingOwner {
   public:
    NativeCompatSettings() : rex::SettingOwner("gpu.xenos") {}
    REX_SETTING(bool, present_letterbox, true, "Keep the title's aspect ratio when presenting");
    REX_SETTING(std::string, swap_post_effect, "none", "Swap post effect",
                rex::Allowed("none", "fxaa", "fxaa_extreme"));
  };

  struct PendingCapture {
    enum class Kind : uint8_t {
      kPresentOutput = 0,
      kRtAliasRgba8,
      kRtAliasR32FBatch,
      kDepthSampleR32F,
    };
    Kind kind = Kind::kPresentOutput;
    uint32_t tex_addr = 0u;
    uint32_t target_w = 0u;
    uint32_t target_h = 0u;
    std::vector<uint32_t> batch_tex_addrs;
    float sample_u = 0.0f;
    float sample_v = 0.0f;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> data;
    std::vector<float> floats;
    float depth = 1.0f;
    bool done = false;
    bool ok = false;
  };

  bool DispatchCaptureRequest(const std::shared_ptr<PendingCapture>& req);
  void ExecutePendingFramesOnUiThread();
  void DrainOrphanEvictionsOnUiThread();
  void ServicePendingCaptureOnUiThread();
  void BindOrRefreshAnisoOverride();
  void ReleaseSurfaceResources();

  SDL_GPUDevice* device_ = nullptr;
  SDL_Window* window_ = nullptr;
  SDL_GPUCommandBuffer* cmd_ = nullptr;
  SDL_GPUTexture* swapchain_tex_ = nullptr;
  rex::u32 swap_w_ = 0;
  rex::u32 swap_h_ = 0;
  rex::u32 surface_w_ = 0;
  rex::u32 surface_h_ = 0;

  ImGuiContext* imgui_ctx_ = nullptr;
  bool imgui_initialized_ = false;
  bool logged_backend_ = false;
  struct OverlayTextureInfo {
    int width = 0;
    int height = 0;
  };
  std::unordered_map<SDL_GPUTexture*, OverlayTextureInfo> overlay_textures_;
  std::vector<SDL_GPUTexture*> overlay_tex_snapshot_;

  std::atomic<bool> frame_ready_{false};
  std::atomic<uint8_t> post_effect_{static_cast<uint8_t>(NativePostEffect::kNone)};
  std::atomic<bool> gpu_discard_active_{false};
  std::atomic<rex::u64> gpu_discard_frames_{0};
  std::atomic<rex::u64> gpu_discard_draws_{0};
  std::atomic<rex::u64> gpu_discard_waits_{0};
  std::atomic<rex::u64> swap_count_{0};
  std::atomic<rex::u64> present_count_{0};
  std::atomic<rex::i64> last_swap_qpc_{0};
  std::atomic<rex::u32> last_swap_ordinal_{0};
  std::atomic<rex::u64> detached_tex_failed_cap_{0};
  std::atomic<uint64_t> watch_arms_{0};
  std::atomic<uint64_t> soft_watch_hits_{0};
  std::atomic<uint64_t> write_faults_{0};
  std::atomic<uint64_t> write_faults_total_{0};
  std::atomic<uint64_t> backend_frames_executed_{0};
  NativeFrameTimingWindow timing_window_{};
  mutable std::mutex timing_stats_mutex_;
  NativeTimingWindowSnapshot timing_snapshot_{};
  std::mutex capture_telemetry_mutex_;
  CaptureTelemetry detached_capture_telemetry_{};

  std::mutex capture_caller_mutex_;
  std::mutex capture_mutex_;
  std::condition_variable capture_cv_;
  std::atomic<bool> capture_pending_{false};
  std::thread::id ui_thread_id_{};
  bool capture_device_ready_ = false;
  bool capture_shutdown_ = false;
  bool in_present_ = false;  // UI-thread-only flag set during BeginPresent..EndPresent.
  std::shared_ptr<PendingCapture> active_capture_;

  FramePacer60Hz swap_pacer_{};
  Doa4NativeBackend backend_{};
  std::mutex frame_mutex_;
  PendingNativeFrameQueue pending_queue_{};
  bool has_presented_once_ = false;
  bool was_window_active_ = false;
  bool force_present_ = true;
  int64_t last_present_ns_ = 0;
  std::atomic<rex::IPhysicalMemory*> physical_memory_{nullptr};
  std::mutex watch_range_mutex_;
  bool soft_watch_enabled_ = true;
  std::vector<rex::PhysicalRange> soft_ranges_scratch_{};
  std::vector<std::pair<uint32_t, uint32_t>> hard_promote_scratch_{};
  std::vector<rex::PhysicalRange> hard_promote_ranges_scratch_{};
  PhysicalDirtyPageTracker write_tracker_{};
  WriteWatchListener write_listener_{&write_tracker_, &write_faults_, &write_faults_total_};
  std::atomic<rex::IPhysicalWriteWatch*> write_watch_{nullptr};
  rex::ScopeGuard write_watch_guard_{};
  rex::IGuestInterrupts* guest_interrupts_ = nullptr;
  std::atomic<bool> vsync_running_{false};
  rex::ScopeGuard vsync_thread_{};
  NativeCompatSettings compat_settings_{};
  rex::ISettingsRegistry* settings_registry_ = nullptr;
  rex::ScopeGuard post_effect_watch_{};
  rex::ScopeGuard aniso_watch_{};
  bool aniso_watch_bound_ = false;
};

std::unique_ptr<rex::IDriver> CreateDoa4NativeDriver();
Doa4NativeGraphicsDriver* ActiveNativeDriver() noexcept;

}  // namespace doa4::native_render
