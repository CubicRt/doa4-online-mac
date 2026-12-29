// Pure configuration & lifecycle policy helpers for the doa4_native renderer.
// Standalone C++23 header with zero SDL or SDK dependencies; POSIX-testable.
#pragma once

#include <cstdint>
#include <string_view>

namespace doa4::native_render {

inline constexpr std::string_view kDriverName = "doa4_native";

enum class Platform : uint8_t {
  kWindows,
  kLinux,
  kMacOS,
};

// Default shader bytecode/source format per platform so zero external shader-compiler
// DLLs (e.g. dxcompiler/dxil) are required at runtime.
enum class ShaderFormatKind : uint8_t {
  kDxbc,
  kSpirv,
  kMsl,
};

// Returns true only for the exact native renderer driver name ("doa4_native").
constexpr bool IsNativeDriverName(std::string_view name) noexcept {
  return name == kDriverName;
}

// Returns the built-in shader format for a target platform.
constexpr ShaderFormatKind DefaultShaderFormat(Platform p) noexcept {
  switch (p) {
    case Platform::kWindows:
      return ShaderFormatKind::kDxbc;
    case Platform::kLinux:
      return ShaderFormatKind::kSpirv;
    case Platform::kMacOS:
      return ShaderFormatKind::kMsl;
  }
  return ShaderFormatKind::kDxbc;
}

// Returns true when unlocked FPS pacing must stand down because the native driver
// is active and the user selected an unlocked FPS mode (120 / 240 / 0 = unlocked).
constexpr bool ShouldStanddownUnlockedFps(bool is_native_driver,
                                          int32_t unlocked_fps_setting) noexcept {
  if (!is_native_driver) return false;
  return unlocked_fps_setting == 0 || unlocked_fps_setting > 60;
}

// Returns true when the menu should prompt the user to restart for an unlocked FPS
// change; suppressed when the native driver stands down unlocked FPS.
constexpr bool ShowUnlockedFpsRestartPrompt(bool is_native_driver,
                                            int32_t saved_fps,
                                            int32_t running_fps) noexcept {
  if (ShouldStanddownUnlockedFps(is_native_driver, saved_fps)) return false;
  return saved_fps != running_fps;
}

struct PresentRect {
  int32_t x, y, w, h;
};

// Computes the destination swapchain rectangle for presenting a source frame of
// size (src_w, src_h) inside a window of size (win_w, win_h).
constexpr PresentRect ComputePresentRect(int32_t win_w,
                                         int32_t win_h,
                                         int32_t src_w,
                                         int32_t src_h,
                                         bool letterbox) noexcept {
  if (win_w <= 0 || win_h <= 0) {
    return PresentRect{0, 0, 0, 0};
  }
  if (!letterbox || src_w <= 0 || src_h <= 0) {
    return PresentRect{0, 0, win_w, win_h};
  }

  const int64_t lhs = int64_t{win_w} * int64_t{src_h};
  const int64_t rhs = int64_t{src_w} * int64_t{win_h};
  if (lhs == rhs) {
    return PresentRect{0, 0, win_w, win_h};
  }
  if (lhs > rhs) {
    // Window is wider than source aspect ratio -> pillarbox left and right.
    const int32_t dst_h = win_h;
    const int32_t dst_w = static_cast<int32_t>((int64_t{win_h} * int64_t{src_w}) / int64_t{src_h});
    return PresentRect{(win_w - dst_w) / 2, 0, dst_w, dst_h};
  }
  // Window is taller than source aspect ratio -> letterbox top and bottom.
  const int32_t dst_w = win_w;
  const int32_t dst_h = static_cast<int32_t>((int64_t{win_w} * int64_t{src_h}) / int64_t{src_w});
  return PresentRect{0, (win_h - dst_h) / 2, dst_w, dst_h};
}

// Returns true only when an acquired swapchain image is safe to render into
// (guards against minimized/zero-sized windows or failed acquire).
constexpr bool IsSwapchainDrawable(bool acquire_ok,
                                   bool has_texture,
                                   uint32_t w,
                                   uint32_t h) noexcept {
  return acquire_ok && has_texture && w > 0u && h > 0u;
}

// Returns true only when both the ImGui backend was initialized and a valid ImGui
// context still exists to tear down.
constexpr bool ShouldShutdownImGuiBackend(bool imgui_initialized,
                                          bool has_imgui_ctx) noexcept {
  return imgui_initialized && has_imgui_ctx;
}

struct RenderExtent {
  uint32_t width;
  uint32_t height;
  constexpr bool operator==(const RenderExtent&) const noexcept = default;
};

// Computes the native internal render target extent from resolution_scale (1..5) and
// explicit doa4_native_scale_pct (0 = follow resolution_scale; >0 clamps to [50, 400]
// with even dimensions).
constexpr RenderExtent ComputeNativeRenderExtent(int32_t resolution_scale,
                                                 int32_t scale_pct) noexcept {
  if (scale_pct <= 0) {
    const int32_t clamped_scale =
        resolution_scale < 1 ? 1 : (resolution_scale > 5 ? 5 : resolution_scale);
    return RenderExtent{
        1280u * static_cast<uint32_t>(clamped_scale),
        720u * static_cast<uint32_t>(clamped_scale),
    };
  }
  const int32_t clamped_pct = scale_pct < 50 ? 50 : (scale_pct > 400 ? 400 : scale_pct);
  const uint32_t pct = static_cast<uint32_t>(clamped_pct);
  uint32_t width = (1280u * pct + 50u) / 100u;
  uint32_t height = (720u * pct + 50u) / 100u;
  width = (width + 1u) & ~1u;
  height = (height + 1u) & ~1u;
  return RenderExtent{width, height};
}

// Normalizes doa4_native_fur into [0, 2] (0 = Off, 1 = Half, 2 = Full).
constexpr int32_t NormalizeNativeFurMode(int32_t raw) noexcept {
  if (raw < 0) {
    return 0;
  }
  if (raw > 2) {
    return 2;
  }
  return raw;
}

// Returns whether a fur shell draw (shell_index 0..7) should be emitted on the host side.
constexpr bool ShouldEmitNativeFurShell(int32_t fur_mode, uint32_t shell_index) noexcept {
  const int32_t mode = NormalizeNativeFurMode(fur_mode);
  if (mode == 0) {
    return false;
  }
  if (mode == 1) {
    return (shell_index & 1u) == 0u;
  }
  return true;
}

}  // namespace doa4::native_render
