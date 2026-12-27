// Platform attention notification (audio ping + taskbar flash when unfocused) for the
// DOA ONLINE challenger ready-up prompt.
#pragma once

namespace doa4::rpo::ready {

// Plays a short in-memory chime and flashes the game window in the taskbar when unfocused.
// `owner_window` is the native HWND on Windows or SDL_Window* on POSIX (may be null).
// Must be called on the UI thread.
void NotifyChallengerTurn(void* owner_window);

}  // namespace doa4::rpo::ready
