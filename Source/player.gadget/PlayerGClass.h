/*
 * PlayerGClass.h - public tags / methods for player.gadget
 *
 * BOOPSI viewport gadget that embeds fastforward.library multimedia
 * playback. Designed to be the drop-in video surface for:
 *
 *   - Intuition apps (e.g. play.c) that just want a movie on screen.
 *   - An animation.datatype subclass that uses the gadget's friend
 *     BitMap as its ADTA_KeyFrame surface (CDXL, ANIM, MPEG, ...).
 *   - Custom Reaction layouts paired with playback.gadget for
 *     transport / scrub / volume controls.
 *
 * The gadget owns a friend BitMap allocated against the host window's
 * RastPort and routes it to the engine's chosen video sink via
 * FFMT_BitMap. The application never touches the bitmap, the sink, the
 * graphics.library blit minterm, or any of the c2p plumbing - all of
 * those are hidden behind the PLAYER_* attribute surface below.
 */

#ifndef PLAYERGCLASS_H
#define PLAYERGCLASS_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif

#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

#define PLAYERCLASS         "player.gadget"
#define PLAYER_TAGBASE      (TAG_USER + 0xFE0000UL)

/* Movie selection / opening ------------------------------------------ */
/*
 * Pick ONE source attribute per movie. The gadget mirrors the underlying
 * OpenFFMovieA() surface 1:1 so apps can hand over whatever they already
 * have in hand without first materialising it on disk:
 *
 *   PLAYER_Path        local AmigaDOS path                "ram:foo.cdxl"
 *   PLAYER_URL         http: / rtsp: / file: / hls: ...   "rtsp://host/x"
 *   PLAYER_FileHandle  already-open DOS handle (BPTR)     gadget takes
 *                                                         ownership: do
 *                                                         NOT Close() it
 *   PLAYER_MemData/    application memory buffer + size   buf, length
 *   PLAYER_MemSize     (engine copies the bytes)
 *   PLAYER_IOCallbacks application-supplied stream        struct
 *   PLAYER_IOUserData  callback table + opaque context    FFIOCallbacks *
 *
 * Optional network knobs are forwarded straight to the URL source plugin
 * (see FFMT_Timeout / FFMT_UserAgent / FFMT_ProxyServer / FFMT_ProxyPort
 * in libraries/fastforward.h). They are ignored for local paths.
 */
#define PLAYER_Path         (PLAYER_TAGBASE + 0x01)  /* (STRPTR)        IS  */
#define PLAYER_Movie        (PLAYER_TAGBASE + 0x02)  /* (FFMovie *)     G   */
#define PLAYER_AutoPlay     (PLAYER_TAGBASE + 0x03)  /* (BOOL)          ISG */
#define PLAYER_Loop         (PLAYER_TAGBASE + 0x04)  /* (BOOL)          ISG */
#define PLAYER_Volume       (PLAYER_TAGBASE + 0x05)  /* (ULONG)         ISG */
#define PLAYER_AHIUnit      (PLAYER_TAGBASE + 0x06)  /* (ULONG)         I   */
#define PLAYER_Mute         (PLAYER_TAGBASE + 0x07)  /* (BOOL)          ISG */
#define PLAYER_URL          (PLAYER_TAGBASE + 0x08)  /* (STRPTR)        IS  */
#define PLAYER_FileHandle   (PLAYER_TAGBASE + 0x09)  /* (BPTR)          IS  */
#define PLAYER_MemData      (PLAYER_TAGBASE + 0x0A)  /* (APTR)          IS  */
#define PLAYER_MemSize      (PLAYER_TAGBASE + 0x0B)  /* (ULONG)         IS  */
#define PLAYER_IOCallbacks  (PLAYER_TAGBASE + 0x0C)  /* (FFIOCallbacks*)IS  */
#define PLAYER_IOUserData   (PLAYER_TAGBASE + 0x0D)  /* (APTR)          IS  */
#define PLAYER_Timeout      (PLAYER_TAGBASE + 0x0E)  /* (ULONG ms)      IS  */
#define PLAYER_UserAgent    (PLAYER_TAGBASE + 0x0F)  /* (STRPTR)        IS  */
#define PLAYER_ProxyServer  (PLAYER_TAGBASE + 0x14)  /* (STRPTR)        IS  */
#define PLAYER_ProxyPort    (PLAYER_TAGBASE + 0x15)  /* (ULONG)         IS  */
#define PLAYER_PluginDir    (PLAYER_TAGBASE + 0x16)  /* (STRPTR)        I   */
/*
 * Audio-only visualiser. PLAYER_Visual names an FFK_VISUAL plugin (""
 * = the first one installed, NULL = none, the default) and is passed
 * to OpenFFMovieA() as FFMT_Visual on the next open, together with
 * PLAYER_VisualHeight (FFMT_VisualHeight, 0 = engine default 64). The
 * visualiser draws inside the gadget box on pen 0, and the gadget paints
 * the box pen 0 (not PLAYER_Background) while such a movie is open.
 * Ignored for movies with video. Both are copied.
 */
#define PLAYER_Visual       (PLAYER_TAGBASE + 0x17)  /* (STRPTR)        IS  */
#define PLAYER_VisualHeight (PLAYER_TAGBASE + 0x18)  /* (ULONG)         IS  */

/* Transport ---------------------------------------------------------- */
#define PLAYER_State        (PLAYER_TAGBASE + 0x10)  /* (ULONG FFMS_*)  SG  */
#define PLAYER_Position     (PLAYER_TAGBASE + 0x11)  /* (ULONG) ms      SG  */
#define PLAYER_PlayRate     (PLAYER_TAGBASE + 0x12)  /* (LONG Q16.16)   ISG */

/* Read-only movie statistics ----------------------------------------- */
#define PLAYER_Duration     (PLAYER_TAGBASE + 0x20)  /* (ULONG) ms      G   */
#define PLAYER_Width        (PLAYER_TAGBASE + 0x21)  /* (ULONG)         G   */
#define PLAYER_Height       (PLAYER_TAGBASE + 0x22)  /* (ULONG)         G   */
#define PLAYER_HasAudio     (PLAYER_TAGBASE + 0x23)  /* (BOOL)          G   */
#define PLAYER_HasVideo     (PLAYER_TAGBASE + 0x24)  /* (BOOL)          G   */
#define PLAYER_Title        (PLAYER_TAGBASE + 0x25)  /* (STRPTR)        G   */
#define PLAYER_KeyFrame     (PLAYER_TAGBASE + 0x26)  /* (BitMap *)      G   */

/* Async integration with the host Wait() loop ------------------------ */
#define PLAYER_SignalMask   (PLAYER_TAGBASE + 0x30)  /* (ULONG)         G   */
#define PLAYER_LastError    (PLAYER_TAGBASE + 0x31)  /* (LONG)          G   */
#define PLAYER_ReadyToPlay  (PLAYER_TAGBASE + 0x32)  /* (BOOL)          G   */

/* Viewport rendering ------------------------------------------------- */
#define PLAYER_FitMode      (PLAYER_TAGBASE + 0x40)  /* (ULONG PLFM_*)  ISG */
#define PLAYER_Background   (PLAYER_TAGBASE + 0x41)  /* (ULONG pen)     ISG */
#define PLAYER_DoubleBuffer (PLAYER_TAGBASE + 0x42)  /* (BOOL)          IS  */
#define PLAYER_AspectAuto   (PLAYER_TAGBASE + 0x43)  /* (BOOL)          IS  */
#define PLAYER_SyncToBeam   (PLAYER_TAGBASE + 0x44)  /* (BOOL)          ISG */
/*
 * Get-only: the window-relative rectangle the video is currently drawn
 * into, after PLAYER_FitMode has been applied (struct IBox * owned by
 * the gadget, valid until the next layout or format change; NULL when
 * no movie is open). Useful for snapshots or overlays.
 */
#define PLAYER_VideoBox     (PLAYER_TAGBASE + 0x45)  /* (struct IBox *) G   */
/*
 * Detach the movie from the window (TRUE) or attach it again (FALSE),
 * for iconify: playback goes on while the window is closed. TRUE makes
 * the engine's video sink and visualiser let go of the window before
 * the set returns (video is still decoded and paced against the clock,
 * then dropped, so A/V stay in sync); close the window afterwards.
 * FALSE, once the window is open again and laid out, hands the engine
 * the new window, RastPort and the current box; the picture or the
 * visualiser comes back with the next frame.
 *
 * Set it with SetAttrs() from the task that created the gadget, not
 * with SetGadgetAttrs(): the detach waits for a frame being drawn,
 * which may itself be waiting for a layer lock that Intuition holds
 * during SetGadgetAttrs(). Set from another task, the request goes to
 * the host's next PLAYERM_HandleEvents and is not synchronous. Opening
 * another movie (PLAYER_Path ...) needs the window and clears it.
 */
#define PLAYER_Detached     (PLAYER_TAGBASE + 0x46)  /* (BOOL)          SG  */

/*
 * PLAYER_FitMode values. The video sink scales the decoded frame to
 * the destination rectangle the gadget hands it:
 *   PLFM_LETTERBOX  largest rectangle with the video's aspect ratio,
 *                   centred; the bars are painted PLAYER_Background.
 *   PLFM_STRETCH    the whole gadget box.
 *   PLFM_CENTER     native size, centred (clipped to the gadget).
 */
#define PLFM_LETTERBOX      0
#define PLFM_STRETCH        1
#define PLFM_CENTER         2

/* Integration hints -------------------------------------------------- */

/*
 * Datatype-backing mode. Tells the gadget it is being driven by an
 * animation.datatype subclass rather than a regular Intuition app -
 * the gadget then suppresses behaviours that would conflict with the
 * datatype framework's own GM_LAYOUT / DTM_FRAMEBOX life-cycle (e.g.
 * the AspectAuto window resize, and the OM_NOTIFY broadcasts that
 * the datatype framework re-issues itself). The KeyFrame BitMap
 * stays usable, so ADTA_KeyFrame can be wired straight through.
 */
#define PLAYER_DataTypeMode (PLAYER_TAGBASE + 0x50)  /* (BOOL)          IS  */

/*
 * Legacy direct playback.gadget hookup. New code should prefer the
 * BOOPSI interconnection path: set player.gadget's ICA_TARGET to a
 * modelclass, add an icclass member that maps PLAYER_* to PB_* tags,
 * and target that icclass at playback.gadget. PLAYER_Controls remains
 * accepted for simple hosts that want the older direct OM_UPDATE path.
 */
#define PLAYER_Controls     (PLAYER_TAGBASE + 0x51)  /* (Object *)      ISG */

/* Custom methods ----------------------------------------------------- */
#define PLAYERM_BASE            (PLAYER_TAGBASE + 0x100)
#define PLAYERM_HandleEvents    (PLAYERM_BASE + 0x01)
#define PLAYERM_Play            (PLAYERM_BASE + 0x02)
#define PLAYERM_Pause           (PLAYERM_BASE + 0x03)
#define PLAYERM_Stop            (PLAYERM_BASE + 0x04)
#define PLAYERM_Seek            (PLAYERM_BASE + 0x05)
#define PLAYERM_Refresh         (PLAYERM_BASE + 0x06)
#define PLAYERM_TogglePlayPause (PLAYERM_BASE + 0x07)

/* PLAYERM_Seek message ----------------------------------------------- */
struct plmSeek {
    ULONG               MethodID;
    ULONG               plm_Time;     /* milliseconds */
    ULONG               plm_Flags;
};

/* PLAYERM_HandleEvents / PLAYERM_Refresh - optional GadgetInfo ------ */
struct plmHandleEvents {
    ULONG               MethodID;
    struct GadgetInfo  *plm_GInfo;
};

#endif /* PLAYERGCLASS_H */
