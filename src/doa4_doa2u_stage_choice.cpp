// See doa4_doa2u_stage_choice.h.

#include "doa4_doa2u_stage_choice.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace doa4::doa2u_upscale {

using doa2u_importer::Need;
using doa2u_stages::StageTextures;

UpscaleGate GateOf(const GateInput& in) {
  UpscaleGate gate;
  gate.fight = !in.guest_ready || in.fight_phase != 0;
  gate.online = in.in_room || in.online_word != 0 || in.lobby_past_hosting;
  gate.importing = in.doa2u_import || in.doa3_import;
  gate.other_copy = in.lock_held;
  return gate;
}

bool StagesLockHeld(const std::filesystem::path& user_data) {
  const std::filesystem::path lock = user_data / "stages_work" / "doa2u.lock";
#if defined(_WIN32)
  const HANDLE file = CreateFileW(lock.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  char byte = 0;
  DWORD read = 0;
  const bool held = !ReadFile(file, &byte, 1, &read, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION;
  CloseHandle(file);
  return held;
#else
  const int file = ::open(lock.c_str(), O_RDONLY | O_CLOEXEC);
  if (file < 0) return false;
  const bool held = ::flock(file, LOCK_SH | LOCK_NB) != 0;
  ::close(file);  // lets go of it
  return held;
#endif
}

bool LockWatch::Held(double now_s, bool ask, const std::function<bool()>& held) {
  if (!ask) return false;
  if (!asked_ || now_s - *asked_ >= 1.0) {
    asked_ = now_s;
    held_ = held();
  }
  return held_;
}

ChoiceView DescribeChoice(const ChoiceInput& in) {
  ChoiceView v;
  const bool stages = in.set.readable || in.set.unread;
  v.shown = in.supported && (!in.extras || stages || in.importing || in.can_import);
  if (!v.shown) return v;
  v.enabled = !in.config_locked;
  v.title = in.extras ? kTexturesTitleExtras : kTexturesTitle;
  const StageTextures chosen = doa2u_stages::StageTexturesOf(in.setting);
  v.upscaled = chosen == StageTextures::kUpscaled;
  if (in.started_with && *in.started_with != chosen) v.next_start = kFromNextStart;

  const bool made = in.set.readable && in.set.upscaled;
  const bool possible = in.vulkan && in.upscaler != Need::kMissing;
  v.original_text = "as on the disc";
  v.upscaled_text = "sharper";
  if (!made && !in.vulkan) {
    v.upscaled_text += ", but not possible on this PC: its graphics driver has no Vulkan";
  } else if (!made && !possible) {
    v.upscaled_text += ", but not possible here: the upscaler is missing from this game folder";
  } else if (!made) {
    if (in.state != UpscaleJob::State::kRefused) {  // else the line says why not
      v.upscaled_text += "; made by your graphics chip";
      if (!stages) v.upscaled_text += " after the import";
    }
    if (in.upscaler == Need::kDownload) {
      v.upscaled_text += " (" + std::to_string((in.upscaler_bytes + 500000) / 1000000) + " MB download)";
    }
  }
  if (in.extras) {
    v.line = in.line;
    if (v.line.empty() && v.upscaled && possible && !made && in.set.readable && !in.set.sources && !in.importing) {
      v.line = kNeedsImportText;
    }
    v.stop = in.state == UpscaleJob::State::kWaiting || in.state == UpscaleJob::State::kDownloading ||
             in.state == UpscaleJob::State::kRunning;
    v.try_again = in.try_again;
  }
  if (!in.save_error.empty()) v.error = "The choice could not be saved: " + in.save_error;
  return v;
}

}  // namespace doa4::doa2u_upscale
