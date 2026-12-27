// What stands between the game and the background upscaling of the DOA2U stages (doa4_doa2u_upscale_job.h): when it may work, and
// what the first-run screen, the start-up offer and Esc -> Extras show of the setting doa4_doa2u_stage_textures. No ImGui and no
// SDK, so tests/host/doa2u_stage_choice_host_test.cpp runs the same code. The drawing is DrawStageTextures
// (doa4_doa2u_import_view.h), the wiring is in dead_or_alive_4_app.h.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "doa4_doa2u_importer_get.h"
#include "doa4_doa2u_stage_library.h"
#include "doa4_doa2u_upscale_job.h"

namespace doa4::doa2u_upscale {

// ---- When it may work ---------------------------------------------------------------------------------------------------------
struct GateInput {
  bool guest_ready = false;         // the game has loaded far enough that its memory can be read; false: all counts as closed
  uint8_t fight_phase = 0;          // the byte 0x82FCC952 (UpscaleGate::fight says what it is besides a fight)
  uint32_t online_word = 0;         // the game's own word 0x8310B784, not 0 in its online modes
  bool in_room = false;             // rpo::gate::InRoom()
  bool lobby_past_hosting = false;  // online_view::LobbyPastHosting
  bool doa2u_import = false, doa3_import = false;  // Flow::busy: from queueing until the result was posted
  bool lock_held = false;           // LockWatch
};
UpscaleGate GateOf(const GateInput& in);

// Whether another program holds the lock of the stages (<user data>/stages_work/doa2u.lock). No file: no. On Windows it reads the
// byte that the importer locks and takes nothing; elsewhere only taking a lock shows one, so it does that and lets go at once.
bool StagesLockHeld(const std::filesystem::path& user_data);

// Asks StagesLockHeld once a second at most, and only while `ask` is true. The app asks only while the job waits and no import runs, so
// that no child of ours can ever find the lock taken by the question.
class LockWatch {
 public:
  bool Held(double now_s, bool ask, const std::function<bool()>& held);

 private:
  std::optional<double> asked_;
  bool held_ = false;
};

// After an update took a Shutdown: true once the update has ended without new files in place. With new files nothing is upscaled until
// the game was restarted.
constexpr bool UpdateCalledOff(bool update_busy, bool restart_pending) { return !update_busy && !restart_pending; }

// ---- The choice ----------------------------------------------------------------------------------------------------------------
inline constexpr std::string_view kTexturesTitle = "Stage textures:";              // under a title that names the DOA2U stages
inline constexpr std::string_view kTexturesTitleExtras = "DOA2U stage textures:";
inline constexpr std::string_view kUpscaledLabel = "Upscaled", kOriginalLabel = "Original";
inline constexpr std::string_view kFromNextStart = "The game uses this choice from the next start.";

struct ChoiceInput {
  bool extras = false;             // Esc -> Extras; false: the first-run screen and the offer
  bool supported = true;           // this system has the import
  bool vulkan = true;              // gpu_info::HasVulkan
  bool config_locked = false;      // a session process, which saves no setting of this kind
  bool can_import = false;         // Extras: its import button works now
  bool importing = false;          // the DOA2U import is queued or runs
  std::string setting;             // doa4_doa2u_stage_textures as it stands, whatever was written there
  std::optional<doa2u_stages::StageTextures> started_with;  // the setting that this start read its stages with; none: it has no stages
  NewestSet set;                   // ReadNewestSet
  doa2u_importer::Need upscaler = doa2u_importer::Need::kUse;  // Decide(kUpscalerPackage)
  uint64_t upscaler_bytes = 0;     // of its download
  // the job; without one kOff
  UpscaleJob::State state = UpscaleJob::State::kOff;
  std::string line;
  bool try_again = false;
  std::string save_error;          // "" after a save that worked
};
struct ChoiceView {
  bool shown = false;
  bool enabled = true;             // the two radio buttons
  bool upscaled = true;            // which one is on
  std::string title, upscaled_text, original_text;
  std::string next_start;          // kFromNextStart, or ""
  std::string line;                // about the upscaling, or ""
  bool stop = false, try_again = false;  // the buttons beside it
  std::string error;
};
// Shown: where the import exists; in Extras when there are stages, an import runs or one can be started.
// The buttons work also where the import's own ones do not (vanilla, a DOA ONLINE room, a running import): the setting is only read at
// the next start. Not in a session process, whose settings file is put back at its end.
ChoiceView DescribeChoice(const ChoiceInput& in);

// What a screen needs of the app, for doa2u_import::DrawStageTextures. Empty: the choice is not drawn. UI thread.
struct ChoiceHooks {
  std::function<ChoiceView(bool can_import)> view;  // each frame
  std::function<void(bool upscaled)> choose;        // saves it. This one and the next two run after the frame
  std::function<void()> stop, try_again;            // the job's
};

}  // namespace doa4::doa2u_upscale
