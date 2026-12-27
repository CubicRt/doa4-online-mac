// Host test for src/render/doa4_native_config.h (doa4_native configuration & lifecycle policy).
// Built and run by run_native_renderer_config_test.bat (pure game-only, POSIX-compatible).

#include "render/doa4_native_config.h"

#include <cstdint>
#include <cstdio>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                               \
  do {                                                            \
    ++g_checks;                                                   \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::fflush(stdout);                                        \
      ++g_failures;                                               \
    }                                                             \
  } while (0)

using doa4::native_render::ComputePresentRect;
using doa4::native_render::DefaultShaderFormat;
using doa4::native_render::IsNativeDriverName;
using doa4::native_render::IsSwapchainDrawable;
using doa4::native_render::kDriverName;
using doa4::native_render::Platform;
using doa4::native_render::PresentRect;
using doa4::native_render::ShaderFormatKind;
using doa4::native_render::ShouldShutdownImGuiBackend;
using doa4::native_render::ShouldStanddownUnlockedFps;
using doa4::native_render::ShowUnlockedFpsRestartPrompt;

constexpr bool RectEq(PresentRect a, PresentRect b) noexcept {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

// Compile-time constexpr verification.
static_assert(kDriverName == "doa4_native");
static_assert(IsNativeDriverName("doa4_native"));
static_assert(!IsNativeDriverName("d3d12"));
static_assert(!IsNativeDriverName("vulkan"));
static_assert(!IsNativeDriverName("any"));
static_assert(!IsNativeDriverName(""));

static_assert(DefaultShaderFormat(Platform::kWindows) == ShaderFormatKind::kDxbc);
static_assert(DefaultShaderFormat(Platform::kLinux) == ShaderFormatKind::kSpirv);
static_assert(DefaultShaderFormat(Platform::kMacOS) == ShaderFormatKind::kMsl);

static_assert(ShouldStanddownUnlockedFps(true, 120));
static_assert(ShouldStanddownUnlockedFps(true, 240));
static_assert(ShouldStanddownUnlockedFps(true, 0));
static_assert(!ShouldStanddownUnlockedFps(true, 60));
static_assert(!ShouldStanddownUnlockedFps(false, 120));

static_assert(!ShowUnlockedFpsRestartPrompt(true, 120, 60));
static_assert(!ShowUnlockedFpsRestartPrompt(true, 240, 60));
static_assert(!ShowUnlockedFpsRestartPrompt(true, 0, 60));
static_assert(!ShowUnlockedFpsRestartPrompt(true, 60, 60));
static_assert(ShowUnlockedFpsRestartPrompt(false, 120, 60));
static_assert(ShowUnlockedFpsRestartPrompt(false, 60, 120));
static_assert(!ShowUnlockedFpsRestartPrompt(false, 60, 60));

static_assert(RectEq(ComputePresentRect(1920, 1080, 1280, 720, true), {0, 0, 1920, 1080}));
static_assert(RectEq(ComputePresentRect(2560, 1080, 1280, 720, true), {320, 0, 1920, 1080}));
static_assert(RectEq(ComputePresentRect(2560, 1080, 1280, 720, false), {0, 0, 2560, 1080}));
static_assert(RectEq(ComputePresentRect(0, 1080, 1280, 720, true), {0, 0, 0, 0}));
static_assert(RectEq(ComputePresentRect(1920, 0, 1280, 720, true), {0, 0, 0, 0}));

static_assert(IsSwapchainDrawable(true, true, 1280, 720));
static_assert(!IsSwapchainDrawable(false, true, 1280, 720));
static_assert(!IsSwapchainDrawable(true, false, 1280, 720));
static_assert(!IsSwapchainDrawable(true, true, 0, 720));
static_assert(!IsSwapchainDrawable(true, true, 1280, 0));

static_assert(ShouldShutdownImGuiBackend(true, true));
static_assert(!ShouldShutdownImGuiBackend(false, true));
static_assert(!ShouldShutdownImGuiBackend(true, false));
static_assert(!ShouldShutdownImGuiBackend(false, false));

void TestIsNativeDriverName() {
  CHECK(kDriverName == "doa4_native");
  CHECK(IsNativeDriverName("doa4_native") == true);
  CHECK(IsNativeDriverName("d3d12") == false);
  CHECK(IsNativeDriverName("vulkan") == false);
  CHECK(IsNativeDriverName("any") == false);
  CHECK(IsNativeDriverName("") == false);
  CHECK(IsNativeDriverName("DOA4_NATIVE") == false);
}

void TestDefaultShaderFormat() {
  CHECK(DefaultShaderFormat(Platform::kWindows) == ShaderFormatKind::kDxbc);
  CHECK(DefaultShaderFormat(Platform::kLinux) == ShaderFormatKind::kSpirv);
  CHECK(DefaultShaderFormat(Platform::kMacOS) == ShaderFormatKind::kMsl);
}

void TestShouldStanddownUnlockedFps() {
  CHECK(ShouldStanddownUnlockedFps(true, 120) == true);
  CHECK(ShouldStanddownUnlockedFps(true, 240) == true);
  CHECK(ShouldStanddownUnlockedFps(true, 0) == true);
  CHECK(ShouldStanddownUnlockedFps(true, 60) == false);
  CHECK(ShouldStanddownUnlockedFps(false, 120) == false);
  CHECK(ShouldStanddownUnlockedFps(false, 240) == false);
  CHECK(ShouldStanddownUnlockedFps(false, 0) == false);
  CHECK(ShouldStanddownUnlockedFps(false, 60) == false);
}

void TestShowUnlockedFpsRestartPrompt() {
  CHECK(ShowUnlockedFpsRestartPrompt(true, 120, 60) == false);
  CHECK(ShowUnlockedFpsRestartPrompt(true, 240, 60) == false);
  CHECK(ShowUnlockedFpsRestartPrompt(true, 0, 60) == false);
  CHECK(ShowUnlockedFpsRestartPrompt(true, 60, 60) == false);
  CHECK(ShowUnlockedFpsRestartPrompt(false, 120, 60) == true);
  CHECK(ShowUnlockedFpsRestartPrompt(false, 60, 120) == true);
  CHECK(ShowUnlockedFpsRestartPrompt(false, 60, 60) == false);
}

void TestComputePresentRect() {
  CHECK(RectEq(ComputePresentRect(1920, 1080, 1280, 720, true), {0, 0, 1920, 1080}));
  CHECK(RectEq(ComputePresentRect(2560, 1080, 1280, 720, true), {320, 0, 1920, 1080}));
  CHECK(RectEq(ComputePresentRect(2560, 1080, 1280, 720, false), {0, 0, 2560, 1080}));
  // Taller than 16:9 window -> letterboxed top/bottom.
  CHECK(RectEq(ComputePresentRect(1280, 1024, 1280, 720, true), {0, 152, 1280, 720}));
  // Degenerate window sizes.
  CHECK(RectEq(ComputePresentRect(0, 1080, 1280, 720, true), {0, 0, 0, 0}));
  CHECK(RectEq(ComputePresentRect(1920, 0, 1280, 720, true), {0, 0, 0, 0}));
  CHECK(RectEq(ComputePresentRect(-100, 1080, 1280, 720, true), {0, 0, 0, 0}));
  CHECK(RectEq(ComputePresentRect(1920, -100, 1280, 720, false), {0, 0, 0, 0}));
  // Degenerate source size with valid window fills window without div-by-zero.
  CHECK(RectEq(ComputePresentRect(1920, 1080, 0, 720, true), {0, 0, 1920, 1080}));
  CHECK(RectEq(ComputePresentRect(1920, 1080, 1280, 0, true), {0, 0, 1920, 1080}));
}

void TestIsSwapchainDrawable() {
  CHECK(IsSwapchainDrawable(true, true, 1280, 720) == true);
  CHECK(IsSwapchainDrawable(false, true, 1280, 720) == false);
  CHECK(IsSwapchainDrawable(true, false, 1280, 720) == false);
  CHECK(IsSwapchainDrawable(true, true, 0, 720) == false);
  CHECK(IsSwapchainDrawable(true, true, 1280, 0) == false);
  CHECK(IsSwapchainDrawable(true, false, 0, 0) == false);
  CHECK(IsSwapchainDrawable(false, false, 0, 0) == false);
}

void TestShouldShutdownImGuiBackend() {
  CHECK(ShouldShutdownImGuiBackend(true, true) == true);
  CHECK(ShouldShutdownImGuiBackend(false, true) == false);
  CHECK(ShouldShutdownImGuiBackend(true, false) == false);
  CHECK(ShouldShutdownImGuiBackend(false, false) == false);
}

}  // namespace

int main() {
  TestIsNativeDriverName();
  TestDefaultShaderFormat();
  TestShouldStanddownUnlockedFps();
  TestShowUnlockedFpsRestartPrompt();
  TestComputePresentRect();
  TestIsSwapchainDrawable();
  TestShouldShutdownImGuiBackend();
  if (g_failures != 0) {
    std::printf("FAILED: %d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }
  std::printf("PASSED: %d checks, 0 failures\n", g_checks);
  return 0;
}
