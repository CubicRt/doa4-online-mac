// POSIX / SDL3 implementation of DOA ONLINE challenger ready-up turn notification.
#include "rpo_ready_notify.h"

#include <SDL3/SDL.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "rpo_ready.h"

namespace doa4::rpo::ready {

void NotifyChallengerTurn(void* owner_window) {
  if (owner_window != nullptr) {
    auto* win = static_cast<SDL_Window*>(owner_window);
    if ((SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) == 0) {
      SDL_FlashWindow(win, SDL_FLASH_UNTIL_FOCUSED);
    }
  }

  if (!SDL_WasInit(SDL_INIT_AUDIO)) return;
  static const std::vector<uint8_t> kChimeWav = BuildTurnChimeWav();
  if (kChimeWav.size() <= 44u) return;

  static SDL_AudioStream* s_stream = []() -> SDL_AudioStream* {
    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_S16;
    spec.channels = 1;
    spec.freq = static_cast<int>(kTurnChimeSampleRate);
    SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (stream != nullptr) {
      SDL_ResumeAudioStreamDevice(stream);
    }
    return stream;
  }();
  if (s_stream == nullptr) return;

  SDL_ClearAudioStream(s_stream);
  SDL_PutAudioStreamData(s_stream, kChimeWav.data() + 44u, static_cast<int>(kChimeWav.size() - 44u));
}

}  // namespace doa4::rpo::ready
