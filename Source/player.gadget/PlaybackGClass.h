/*
 * PlaybackGClass.h - playback.gadget public tags / methods
 *
 * Companion BOOPSI gadget for player.gadget. Draws a self-contained
 * transport-control strip (rewind / play+pause / stop / fast-forward,
 * a scrub slider, an optional time read-out, an optional volume
 * slider and an optional mute toggle) and is wired to a player.gadget
 * instance via PB_Player.
 *
 * Modeled on tapedeck.gadget but extended for video playback:
 *   - Interactive scrubber (drag-while-down, like sketchboard.gadget).
 *   - Audio volume slider and mute toggle.
 *   - Time / duration HH:MM:SS read-out.
 *   - Polls live state from the bound player on GM_RENDER and on the
 *     PBM_Refresh tick, so the controls always reflect the engine.
 *
 * Input-device callbacks only record and notify PB_Action. A host
 * should normally connect playback.gadget's ICA_TARGET to a modelclass
 * whose target is ICTARGET_IDCMP, then consume PB_Action from
 * IDCMP_IDCMPUPDATE and invoke the matching PBM_* method from normal
 * process context. The release-verify IDCMP_GADGETUP path may also
 * poll PB_Action for the final value. Either way, FastForward transport
 * calls stay out of input.device, where starting playback can deadlock
 * Intuition/graphics while audio continues in the decoder Process.
 */

#ifndef PLAYBACKGCLASS_H
#define PLAYBACKGCLASS_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

#ifndef PLAYERGCLASS_H
#include "PlayerGClass.h"
#endif

#define PLAYBACKCLASS       "playback.gadget"
#define PB_TAGBASE          (TAG_USER + 0xFE1000UL)

/* Linkage / state ---------------------------------------------------- */
#define PB_Player           (PB_TAGBASE + 0x01)  /* (Object *)      ISG */
#define PB_State            (PB_TAGBASE + 0x02)  /* (ULONG FFMS_*)  SG  */
#define PB_Position         (PB_TAGBASE + 0x03)  /* (ULONG)         SG  */
#define PB_Duration         (PB_TAGBASE + 0x04)  /* (ULONG)         SG  */
#define PB_Volume           (PB_TAGBASE + 0x05)  /* (ULONG)         ISG */
#define PB_Mute             (PB_TAGBASE + 0x06)  /* (BOOL)          ISG */
#define PB_PlayRate         (PB_TAGBASE + 0x07)  /* (LONG)          ISG */
#define PB_Action           (PB_TAGBASE + 0x08)  /* (ULONG PBM_*)   SG  */

/* Layout / behaviour ------------------------------------------------- */
#define PB_ShowScrub        (PB_TAGBASE + 0x10)  /* (BOOL)          ISG */
#define PB_ShowVolume       (PB_TAGBASE + 0x11)  /* (BOOL)          ISG */
#define PB_ShowMute         (PB_TAGBASE + 0x12)  /* (BOOL)          ISG */
#define PB_ShowTime         (PB_TAGBASE + 0x13)  /* (BOOL)          ISG */
#define PB_TimeScale        (PB_TAGBASE + 0x14)  /* (ULONG)         ISG */
#define PB_HintInfo         (PB_TAGBASE + 0x15)  /* (CONST_STRPTR)  IS  */
/*
 * Get-only attribute: the strip height in pixels the gadget would
 * prefer for the current screen font + button band, as derived by
 * PB_RecomputeLayout / PB_NaturalHeight. Hosts call GetAttr() once
 * after creating the gadget and use the value as GA_Height in the
 * window layout - the gadget renders correctly at any height the
 * host gives it but reads cleanest when the strip matches this hint.
 */
#define PB_StripHeight      (PB_TAGBASE + 0x16)  /* (ULONG)         G   */

/*
 * Per-transport-button show flags. Hosts pick which controls
 * appear in the strip - a minimal player might want only PB_ShowPlay
 * + PB_ShowScrub + PB_ShowTime, a full deck wants the lot. Defaults:
 * all four transport buttons ON, PB_ShowPause OFF (the play button
 * doubles as pause when ShowPause is FALSE - one button that toggles
 * its glyph from > to || on each state change, which is what most
 * modern video viewers offer). Turn PB_ShowPause ON to get a
 * dedicated pause button next to the play button (tape-deck style).
 */
#define PB_ShowRewind       (PB_TAGBASE + 0x17)  /* (BOOL)          ISG */
#define PB_ShowPlay         (PB_TAGBASE + 0x18)  /* (BOOL)          ISG */
#define PB_ShowPause        (PB_TAGBASE + 0x19)  /* (BOOL)          ISG */
#define PB_ShowStop         (PB_TAGBASE + 0x1A)  /* (BOOL)          ISG */
#define PB_ShowFastForward  (PB_TAGBASE + 0x1B)  /* (BOOL)          ISG */

/* Custom methods ----------------------------------------------------- */
#define PBM_BASE                (PB_TAGBASE + 0x100)
#define PBM_Refresh             (PBM_BASE + 0x01) /* re-poll player */
#define PBM_Play                (PBM_BASE + 0x02)
#define PBM_Pause               (PBM_BASE + 0x03)
#define PBM_Stop                (PBM_BASE + 0x04)
#define PBM_Rewind              (PBM_BASE + 0x05)
#define PBM_FastForward         (PBM_BASE + 0x06)
#define PBM_TogglePlayPause     (PBM_BASE + 0x07)
#define PBM_ToggleMute          (PBM_BASE + 0x08)
/*
 * Push the gadget's currently-displayed scrub / volume back into the
 * bound player. Dispatched by the host from IDCMP_GADGETUP after a
 * scrub or volume drag completes - input.device never runs these
 * because they may seek/restart the FastForward graph.
 */
#define PBM_SeekTo              (PBM_BASE + 0x09)
#define PBM_SetVolume           (PBM_BASE + 0x0A)

/* PBM_Refresh - optional GadgetInfo ---------------------------------- */
struct pbmRefresh {
    ULONG               MethodID;
    struct GadgetInfo  *pbm_GInfo;
};

#endif /* PLAYBACKGCLASS_H */
