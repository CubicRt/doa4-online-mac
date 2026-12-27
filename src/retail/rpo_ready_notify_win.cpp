// Windows implementation of DOA ONLINE challenger ready-up turn notification.
#include "rpo_ready_notify.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

#include <vector>

#include "rpo_ready.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")

namespace doa4::rpo::ready {

void NotifyChallengerTurn(void* owner_window) {
  // Keep the synthesized WAV buffer alive for the lifetime of the process so SND_MEMORY | SND_ASYNC
  // never reads freed memory while playing asynchronously.
  static const std::vector<uint8_t> kChimeWav = BuildTurnChimeWav();
  if (kChimeWav.size() <= 44u ||
      !PlaySoundW(reinterpret_cast<LPCWSTR>(kChimeWav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT)) {
    MessageBeep(MB_ICONASTERISK);
  }

  if (owner_window != nullptr) {
    HWND hwnd = static_cast<HWND>(owner_window);
    if (IsWindow(hwnd) && GetForegroundWindow() != hwnd) {
      FLASHWINFO fi{};
      fi.cbSize = sizeof(fi);
      fi.hwnd = hwnd;
      fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
      fi.uCount = 0;
      fi.dwTimeout = 0;
      FlashWindowEx(&fi);
    }
  }
}

}  // namespace doa4::rpo::ready
