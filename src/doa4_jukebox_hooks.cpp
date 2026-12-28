// Host-only DOA4 BGM, stop/fade, and movie hooks for the Jukebox runtime.
//
// Online lockstep invariant: every hook ALWAYS invokes the original __imp__sub_* with untouched
// ctx and base and performs ZERO guest memory / XACT / RNG writes.
//
// Verified against Ghidra decomp (re/decomp/r34_c_after/):
//   - sub_82542038 (snd_PlayBgmCue): prepareOnly=0; returns 0 when accepted, -1 when rejected or
//     when the requested cue is already the active BGM source.
//   - sub_825425B0 (snd_PlayBgmCueDefault): ALWAYS sets prepareOnly=1 (preloads next round cue in
//     fightmode_Lineup_RoundAdvanceLoad / script_OpPlayBgmCueDefault); intentionally NOT wired to
//     OnGuestPlayBgm so a single fight start never advances the playlist twice.
//   - sub_82542300 (snd_PlayBgmPreviewFromBankRecord): retail Options -> Sound -> BGM Test.
//   - sub_827719C0 (snd_StopAllSourcesLocked): immediate stop of all BGM sources.
//   - sub_82771050 (snd_StopFirstThreeSourcesAndFadeLocked): r4=1 instant, r4>1 fade frames.
//   - sub_82778618 (snd_RequestSourceFadeByKind): operates on bgmSources (kinds 2,3,4) only;
//     f1=targetVolume, r4=fadeFrames.
//   - sub_8242A168 (video_StartMovieWithBackgroundMusicOverride): already hooked in
//     src/net/np_det_middleware.cpp (calls doa4::jukebox::OnGuestMovieStart when movie plays).
//   - sub_8242A2C8 (video_StartMoviePlayback): stop host BGM/preview for cutscenes/movies.

#include "doa4_jukebox_runtime.h"

#include <cstdint>

#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>

extern "C" {
REX_EXTERN(__imp__sub_82542038);
REX_EXTERN(__imp__sub_82542300);
REX_EXTERN(__imp__sub_827719C0);
REX_EXTERN(__imp__sub_82771050);
REX_EXTERN(__imp__sub_82778618);
REX_EXTERN(__imp__sub_8242A2C8);
}

namespace {

constexpr uint32_t kGameModeAddr = 0x83035CC0u;        // u8: g_fight_GameMode_2
constexpr uint32_t kActiveStageIdxAddr = 0x82FCC967u;  // u8: g_stage_ActiveStageIndex (0 or 1)
constexpr uint32_t kActiveStageSlotsAddr = 0x83035CC4u;  // u8[2]: g_stage_SlotStageIds
constexpr uint32_t kRtmActiveAddr = 0x83036A30u;       // u8: g_script_Vm.active / replay flag

}  // namespace

REX_HOOK_RAW(sub_82542038) {
  const uint32_t cue_id = ctx.r3.u32;
  const uint8_t game_mode = base ? base[kGameModeAddr] : 0u;
  const uint8_t stage_idx = base ? base[kActiveStageIdxAddr] : 0u;
  const uint8_t stage_id = (base && stage_idx < 2u) ? base[kActiveStageSlotsAddr + stage_idx] : 0u;
  const bool rtm_active = base ? (base[kRtmActiveAddr] != 0u) : false;

  __imp__sub_82542038(ctx, base);
  if (ctx.r3.s32 == 0) {
    doa4::jukebox::OnGuestPlayBgm(cue_id, game_mode, stage_id, rtm_active);
  }
}

REX_HOOK_RAW(sub_82542300) {
  __imp__sub_82542300(ctx, base);
  if (ctx.r3.s32 == 0) {
    doa4::jukebox::OnGuestStopBgm(false);
  }
}

REX_HOOK_RAW(sub_827719C0) {
  __imp__sub_827719C0(ctx, base);
  doa4::jukebox::OnGuestStopBgm(false);
}

REX_HOOK_RAW(sub_82771050) {
  const bool fade = ctx.r4.u32 > 1u;
  __imp__sub_82771050(ctx, base);
  doa4::jukebox::OnGuestStopBgm(fade);
}

REX_HOOK_RAW(sub_82778618) {
  const float target_vol = static_cast<float>(ctx.f1.f64);
  const bool fade = ctx.r4.u32 > 1u;
  __imp__sub_82778618(ctx, base);
  if (target_vol <= 0.01f) {
    doa4::jukebox::OnGuestStopBgm(fade);
  }
}

REX_HOOK_RAW(sub_8242A2C8) {
  __imp__sub_8242A2C8(ctx, base);
  doa4::jukebox::OnGuestMovieStart();
}
