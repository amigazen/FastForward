/*
 * PlaybackGClass.c - playback.gadget BOOPSI controls strip.
 *
 * Composite transport / scrub / audio controls drawn into one BOOPSI
 * gadget. Modelled on tapedeck.gadget (button cluster + scrubber) but
 * extended with a volume slider and a mute toggle, and made
 * interactive in the sketchboard.gadget style: the scrubber and
 * volume sliders drag while the mouse button is held (GACT_FOLLOWMOUSE
 * + GACT_IMMEDIATE) so the user gets immediate feedback.
 *
 * Wired to a player.gadget instance via the PB_Player attribute for
 * command dispatch. State/value mirroring is intended to be connected
 * with BOOPSI interconnection objects: player.gadget notifies PLAYER_*
 * attributes to a modelclass, an icclass maps them to PB_* attributes,
 * and this gadget receives the resulting OM_UPDATE messages.
 *
 * Layout (left to right inside the gadget rectangle):
 *
 *   [ << ] [ > / || ] [ # ] [ >> ] | scrub slider | HH:MM:SS | vol |[M]
 *
 * Sections that are hidden via PB_Show* shrink the layout
 * automatically, so the same class works for a minimal "just play /
 * pause / scrub" strip as for the full transport panel.
 *
 * The drawing primitives are deliberately old-school graphics.library
 * (SetAPen + RectFill + PolyDraw) so the gadget renders on any 1.3+
 * Amiga without needing image.class, bevel.image or any Reaction
 * subclasses. Apps that want a fancier look can subclass this gadget
 * and override GM_RENDER.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <exec/tasks.h>
#include <exec/nodes.h>
#include <dos/dosextens.h>
#include <utility/tagitem.h>

#include <string.h>
#include <graphics/gfx.h>
#include <graphics/gfxbase.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <intuition/intuition.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <intuition/cghooks.h>
#include <intuition/screens.h>
#include <devices/inputevent.h>

#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/fastforward.h>
#include <proto/fastforward.h>

#include "PlayerGClass.h"
#include "PlaybackGClass.h"
#include "CompilerSpecific.h"
#include "BoopsiStubs.h"

extern struct ExecBase       *SysBase;
extern struct IntuitionBase  *IntuitionBase;
extern struct GfxBase        *GfxBase;
extern struct Library        *FastForwardBase;
extern struct DosLibrary     *DOSBase;

/*
 * Diagnostics: through PG_LogA (PlayerGClass.c), i.e. fastforward.
 * library's log under the application's threshold. Most of this class
 * runs on input.device, where the library drops the line.
 */
extern void PG_LogA(ULONG level, CONST_STRPTR comp, CONST_STRPTR fmt,
    APTR args);

static void
PB_Trace(CONST_STRPTR fmt, ...)
{
    PG_LogA(FFLOG_TRACE, (CONST_STRPTR)"playback.gadget", fmt,
        (APTR)(&fmt + 1));
}

/* ------------------------------------------------------------------ */
/* Layout constants                                                     */
/*                                                                      */
/* Button geometry is no longer a fixed width: PB_RecomputeLayout()    */
/* derives a square button size from the gadget's height so the strip */
/* looks correctly proportioned at any size the host gives us. The    */
/* constants below set the floor / ceiling for that derivation.       */
/* PB_BUTTON_W_MIN keeps icons legible on dense layouts; PB_BUTTON_W_MAX*/
/* stops a tall transport strip from turning into giant square slabs. */
/* ------------------------------------------------------------------ */
#define PB_BUTTON_W_MIN 16
#define PB_BUTTON_W_MAX 28
#define PB_BUTTON_GAP   2
#define PB_TIME_W       80
#define PB_VOL_W        80
#define PB_VOL_W_MIN    48
#define PB_SECTION_GAP  8
#define PB_VPAD         2         /* top/bottom margin inside strip */
#define PB_MIN_H        18

#define PB_DRAG_NONE  0
#define PB_DRAG_SCRUB 1
#define PB_DRAG_VOL   2

/*
 * Button identifiers. Each one is the ID stored in pb_VisBtnId[]
 * after PB_RecomputeLayout walks the per-show flags. The mute
 * button is treated separately because it always lives at the
 * right edge of the strip rather than in the transport row.
 */
#define PB_BTN_NONE    (-1)
#define PB_BTN_REW      0
#define PB_BTN_PLAY     1
#define PB_BTN_PAUSE    2
#define PB_BTN_STOP     3
#define PB_BTN_FFWD     4
#define PB_BTN_MUTE     5
#define PB_BTN_LAST_TRANSPORT PB_BTN_FFWD
/*
 * Maximum number of transport buttons the layout can fit on the row
 * (rewind, play, pause, stop, ffwd). The mute button is allocated
 * separately at the right edge so it is NOT counted in this max.
 */
#define PB_MAX_TRANSPORT 5

/* ------------------------------------------------------------------ */
/* Per-instance data                                                    */
/* ------------------------------------------------------------------ */
struct PlaybackData {
    Object        *pb_Player;
    ULONG          pb_State;
    ULONG          pb_Position;
    ULONG          pb_Duration;
    ULONG          pb_Volume;
    ULONG          pb_TimeScale;     /* 1 = positions are seconds */
    ULONG          pb_Action;
    LONG           pb_PlayRate;
    UBYTE          pb_Mute;
    UBYTE          pb_ShowScrub;
    UBYTE          pb_ShowVolume;
    UBYTE          pb_ShowMute;
    UBYTE          pb_ShowTime;
    /*
     * Per-transport-button show flags. Callers set these via
     * SetAttrs(PB_ShowRewind, ...) etc. Defaults (in PB_OMNew):
     *  - pb_ShowRewind, pb_ShowPlay, pb_ShowStop, pb_ShowFastForward
     *    = TRUE  (the standard four-button transport row)
     *  - pb_ShowPause = FALSE (the play button doubles as a pause
     *    toggle, the most common video-viewer pattern)
     */
    UBYTE          pb_ShowRewind;
    UBYTE          pb_ShowPlay;
    UBYTE          pb_ShowPause;
    UBYTE          pb_ShowStop;
    UBYTE          pb_ShowFastForward;
    UBYTE          pb_DragMode;
    BYTE           pb_HotButton;
    BYTE           pb_PressedButton;
    /*
     * Cached layout rectangles (relative to gadget origin).
     * Buttons share a single derived width/height plus a top offset
     * so they are square and vertically centred in the strip. The
     * mute button reuses pb_BtnW so it visually pairs with the
     * transport buttons.
     *
     * pb_VisBtnId / pb_VisBtnX / pb_VisBtnCount describe the
     * transport buttons that are currently visible (in left-to-right
     * order). PB_RecomputeLayout rebuilds this list every time it
     * runs so the hit-test and draw paths can iterate just the
     * controls the host asked for.
     */
    BYTE           pb_VisBtnId[PB_MAX_TRANSPORT];
    WORD           pb_VisBtnX[PB_MAX_TRANSPORT];
    int            pb_VisBtnCount;
    WORD           pb_BtnW;
    WORD           pb_BtnH;
    WORD           pb_BtnTop;
    WORD           pb_ScrubX;
    WORD           pb_ScrubW;
    WORD           pb_TimeX;
    WORD           pb_TimeW;
    WORD           pb_VolX;
    WORD           pb_VolW;
    WORD           pb_MuteX;
    WORD           pb_MuteW;
    /*
     * Screen font height in pixels, snapped from gi_DrInfo->dri_Font
     * in PB_GMLayout / PB_GMGoActive (the only places we get a valid
     * GadgetInfo without a method-call ceremony). Used by
     * PB_NaturalHeight() to derive the recommended GA_Height the
     * host should reserve for the strip - 8 for Topaz, taller on
     * larger system fonts. Default 8 covers the case where the host
     * reads PB_StripHeight before the first GM_LAYOUT.
     */
    UWORD          pb_FontH;
    /*
     * Cached DrawInfo pointer. We use it to look up screen pens
     * (SHINEPEN, SHADOWPEN, FILLPEN, BACKGROUNDPEN, TEXTPEN,
     * FILLTEXTPEN) for the bevel + button rendering so the strip
     * obeys the user's Workbench palette and matches every other
     * native Amiga gadget. Snapped from gi->gi_DrInfo on every
     * input/layout/render path that hands us a GadgetInfo - it is
     * NOT safe to dereference outside those calls (Intuition may
     * close the screen before our next refresh), so the draw
     * helpers fall back to hardcoded pens when pb_DrInfo is NULL.
     */
    struct DrawInfo *pb_DrInfo;
};

/* ------------------------------------------------------------------ */
/* Forward declarations                                                 */
/* ------------------------------------------------------------------ */
static ULONG HOOKCALL PlaybackDispatcher(
    REG(a0, Class *cl),
    REG(a2, Object *o),
    REG(a1, Msg msg));

static ULONG PB_OMNew(Class *cl, struct Gadget *gad, struct opSet *ops);
static ULONG PB_OMSet(Class *cl, struct Gadget *gad, struct opSet *ops);
static ULONG PB_OMGet(Class *cl, struct Gadget *gad, struct opGet *opg);
static void  PB_OMDispose(Class *cl, struct Gadget *gad, Msg msg);

static ULONG PB_GMLayout(Class *cl, struct Gadget *gad, struct gpLayout *gpl);
static ULONG PB_GMRender(Class *cl, struct Gadget *gad, struct gpRender *gpr);
static ULONG PB_GMHitTest(struct Gadget *gad, struct gpHitTest *gpht);
static ULONG PB_GMGoActive(Class *cl, struct Gadget *gad, struct gpInput *gpi);
static ULONG PB_GMHandleInput(Class *cl, struct Gadget *gad, struct gpInput *gpi);
static ULONG PB_GMGoInactive(Class *cl, struct Gadget *gad, struct gpGoInactive *gpgi);
static ULONG PB_Refresh(Class *cl, struct Gadget *gad, struct pbmRefresh *pbm);

static struct PlaybackData *PB_Data(Class *cl, struct Gadget *gad);
static void PB_PollPlayer(struct PlaybackData *md);
static ULONG PB_ApplyTag(struct PlaybackData *md, ULONG tag, ULONG data);
static void PB_RecomputeLayout(struct Gadget *gad, struct PlaybackData *md);
static WORD PB_NaturalHeight(struct PlaybackData *md);
static void PB_SnapFont(struct PlaybackData *md, struct GadgetInfo *gi);
static int  PB_HitTestButton(struct PlaybackData *md, WORD x, WORD y, WORD gh);
static int  PB_HitTestScrub(struct PlaybackData *md, WORD x, WORD y, WORD gh);
static int  PB_HitTestVolume(struct PlaybackData *md, WORD x, WORD y, WORD gh);
static ULONG PB_PixelToPos(struct PlaybackData *md, WORD px);
static ULONG PB_PixelToVol(struct PlaybackData *md, WORD px);
static void PB_DrawAll(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp);
static void PB_RedrawWithGI(struct Gadget *gad, struct PlaybackData *md,
    struct GadgetInfo *gi);
static void PB_DrawBevel(struct RastPort *rp, WORD x, WORD y, WORD w, WORD h,
    UWORD topLeftPen, UWORD botRightPen);
static void PB_DrawButton(struct RastPort *rp, struct PlaybackData *md,
    int btnIdx, WORD x, WORD y, WORD w, WORD h, BOOL pressed);
static void PB_DrawScrubber(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp);
static void PB_DrawVolume(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp);
static void PB_DrawTime(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp);
static void PB_FormatTime(ULONG seconds, char *out);
static void PB_DispatchButton(struct PlaybackData *md, int btn);
static ULONG PB_ActionForButton(int btn);
static void PB_NotifyAction(Object *o, struct GadgetInfo *gi,
    struct PlaybackData *md, ULONG flags);

/* ------------------------------------------------------------------ */
/* Trivial helpers                                                      */
/* ------------------------------------------------------------------ */
static struct PlaybackData *
PB_Data(Class *cl, struct Gadget *gad)
{
    return (struct PlaybackData *)INST_DATA(cl, gad);
}

static void
PB_PollPlayer(struct PlaybackData *md)
{
    Object *p;
    ULONG v;

    if (md == NULL) {
        return;
    }
    p = md->pb_Player;
    if (p == NULL) {
        return;
    }
    v = 0;
    GetAttr(PLAYER_State, p, &v);
    md->pb_State = v;
    v = 0;
    GetAttr(PLAYER_Duration, p, &v);
    md->pb_Duration = v;
    v = 0;
    GetAttr(PLAYER_Mute, p, &v);
    md->pb_Mute = (UBYTE)(v ? 1 : 0);
    /*
     * Do not let the polled player position / volume clobber the
     * values the user is currently scrubbing or sliding. Otherwise
     * the knob snaps back to the playhead on every PBM_Refresh tick
     * and the drag feels broken. The host pushes the user's value
     * back into the player via PBM_SeekTo / PBM_SetVolume on release
     * (and on each live-scrub tick while paused), so resuming the
     * poll after the drag ends always re-syncs against the truth.
     */
    if (md->pb_DragMode != PB_DRAG_SCRUB) {
        v = 0;
        GetAttr(PLAYER_Position, p, &v);
        md->pb_Position = v;
    }
    if (md->pb_DragMode != PB_DRAG_VOL) {
        v = 0;
        GetAttr(PLAYER_Volume, p, &v);
        md->pb_Volume = v;
    }
}

static ULONG
PB_ApplyTag(struct PlaybackData *md, ULONG tag, ULONG data)
{
    ULONG rerender;

    rerender = 0;
    if (md == NULL) {
        return 0;
    }
    switch (tag) {
    case PB_Player:
        md->pb_Player = (Object *)data;
        rerender = 1;
        break;
    case PB_State:
        md->pb_State = data;
        rerender = 1;
        break;
    case PB_Position:
        md->pb_Position = data;
        rerender = 1;
        break;
    case PB_Duration:
        md->pb_Duration = data;
        rerender = 1;
        break;
    case PB_Volume:
        md->pb_Volume = data;
        rerender = 1;
        break;
    case PB_Mute:
        md->pb_Mute = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_PlayRate:
        md->pb_PlayRate = (LONG)data;
        break;
    case PB_Action:
        md->pb_Action = data;
        break;
    case PB_ShowScrub:
        md->pb_ShowScrub = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowVolume:
        md->pb_ShowVolume = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowMute:
        md->pb_ShowMute = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowTime:
        md->pb_ShowTime = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowRewind:
        md->pb_ShowRewind = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowPlay:
        md->pb_ShowPlay = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowPause:
        md->pb_ShowPause = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowStop:
        md->pb_ShowStop = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_ShowFastForward:
        md->pb_ShowFastForward = (UBYTE)(data ? 1 : 0);
        rerender = 1;
        break;
    case PB_TimeScale:
        md->pb_TimeScale = data;
        rerender = 1;
        break;
    default:
        break;
    }
    return rerender;
}

/* ------------------------------------------------------------------ */
/* Layout: compute X positions and widths of each section.             */
/* Skipped sections collapse to zero width so the remaining sections   */
/* stretch to fill the gadget rectangle.                               */
/* ------------------------------------------------------------------ */
static void
PB_SnapFont(struct PlaybackData *md, struct GadgetInfo *gi)
{
    struct DrawInfo *dri;

    /*
     * Capture the screen font height and DrawInfo while we have
     * access to a GadgetInfo. PB_RecomputeLayout / PB_NaturalHeight
     * read pb_FontH every time they recompute, and the draw
     * helpers read pb_DrInfo->dri_Pens to follow the screen
     * palette. Pulling both values here avoids reaching for the
     * window's screen from places where the gadget may not yet be
     * attached.
     */
    if (md == NULL || gi == NULL) {
        return;
    }
    dri = gi->gi_DrInfo;
    if (dri != NULL) {
        md->pb_DrInfo = dri;
        if (dri->dri_Font != NULL) {
            md->pb_FontH = dri->dri_Font->tf_YSize;
        }
    }
}

/*
 * Resolve a named screen pen via the cached DrawInfo, falling back
 * to a sensible default colour when the gadget is being drawn
 * without a valid DrawInfo (e.g. very first render before any
 * GadgetInfo has been seen). The default colours come from
 * intuition.library's documented system palette indices on a
 * standard Workbench screen so the strip still renders something
 * recognisable when the DrawInfo is missing.
 */
static UWORD
PB_DriPen(struct PlaybackData *md, UWORD which, UWORD fallback)
{
    if (md != NULL && md->pb_DrInfo != NULL &&
        md->pb_DrInfo->dri_Pens != NULL &&
        which < md->pb_DrInfo->dri_NumPens) {
        return md->pb_DrInfo->dri_Pens[which];
    }
    return fallback;
}

static WORD
PB_NaturalHeight(struct PlaybackData *md)
{
    UWORD fh;
    WORD n;

    /*
     * Preferred strip height for the current screen font. We need
     * room for:
     *   - 2 * PB_VPAD - breathing room above and below the buttons.
     *   - The button band itself, which must be at least
     *     PB_BUTTON_W_MIN to keep transport icons legible and at
     *     least the font height plus 4 px so the time read-out
     *     never collides with the top/bottom of its band.
     *
     * Hosts ask for this via GetAttr(PB_StripHeight) and use it as
     * GA_Height in the window layout - taller system fonts (e.g.
     * a 13-px proportional sans) push the strip up accordingly.
     */
    fh = (md != NULL && md->pb_FontH > 0) ? md->pb_FontH : 8;
    n = (WORD)(fh + 4);
    if (n < PB_BUTTON_W_MIN) {
        n = PB_BUTTON_W_MIN;
    }
    n = (WORD)(n + 2 * PB_VPAD);
    if (n < PB_MIN_H) {
        n = PB_MIN_H;
    }
    return n;
}

/*
 * Build the visible-transport-button list according to the
 * per-button show flags. Order is fixed: rewind, play, pause,
 * stop, ffwd (left to right). pb_VisBtnCount is the number that
 * survived the show-flag filter.
 */
static void
PB_BuildVisibleButtons(struct PlaybackData *md)
{
    int n;

    n = 0;
    if (md->pb_ShowRewind && n < PB_MAX_TRANSPORT) {
        md->pb_VisBtnId[n++] = (BYTE)PB_BTN_REW;
    }
    if (md->pb_ShowPlay && n < PB_MAX_TRANSPORT) {
        md->pb_VisBtnId[n++] = (BYTE)PB_BTN_PLAY;
    }
    if (md->pb_ShowPause && n < PB_MAX_TRANSPORT) {
        md->pb_VisBtnId[n++] = (BYTE)PB_BTN_PAUSE;
    }
    if (md->pb_ShowStop && n < PB_MAX_TRANSPORT) {
        md->pb_VisBtnId[n++] = (BYTE)PB_BTN_STOP;
    }
    if (md->pb_ShowFastForward && n < PB_MAX_TRANSPORT) {
        md->pb_VisBtnId[n++] = (BYTE)PB_BTN_FFWD;
    }
    md->pb_VisBtnCount = n;
}

static void
PB_RecomputeLayout(struct Gadget *gad, struct PlaybackData *md)
{
    WORD x;
    WORD w;
    WORD h;
    int i;
    WORD bw;
    WORD bh;
    WORD btop;
    WORD remaining;
    WORD timeW;
    WORD volW;
    WORD muteW;
    WORD scrubW;

    if (gad == NULL || md == NULL) {
        return;
    }
    w = gad->Width;
    h = gad->Height;
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }

    /*
     * Derive a square button size from the strip height. Subtract
     * twice PB_VPAD so the button's bevel sits 2px inside the strip
     * top and bottom for breathing room; clamp into the visual range
     * defined by PB_BUTTON_W_MIN / _MAX so the buttons never collapse
     * to icon-only nor turn into giant chunky slabs in a very tall
     * controls bar. pb_BtnTop is the y offset for both the
     * transport buttons and the mute button so they share a row.
     */
    bh = (WORD)(h - 2 * PB_VPAD);
    if (bh < PB_BUTTON_W_MIN) {
        bh = PB_BUTTON_W_MIN;
    }
    if (bh > PB_BUTTON_W_MAX) {
        bh = PB_BUTTON_W_MAX;
    }
    bw = bh;
    btop = (WORD)((h - bh) / 2);
    if (btop < 0) {
        btop = 0;
    }
    md->pb_BtnW = bw;
    md->pb_BtnH = bh;
    md->pb_BtnTop = btop;
    md->pb_MuteW = bw;

    /* Build the visible transport-button list and place them. */
    PB_BuildVisibleButtons(md);
    x = 0;
    for (i = 0; i < md->pb_VisBtnCount; i++) {
        md->pb_VisBtnX[i] = x;
        x = (WORD)(x + bw + PB_BUTTON_GAP);
    }
    /*
     * If the host hid every transport button we still want a clean
     * left margin between the (empty) row and the scrubber, so add
     * a section gap. With buttons present we subtract one button
     * gap so the trailing inter-button spacing collapses into the
     * section gap.
     */
    if (md->pb_VisBtnCount > 0) {
        x = (WORD)(x + PB_SECTION_GAP - PB_BUTTON_GAP);
    } else {
        x = 0;
    }

    timeW = md->pb_ShowTime ? PB_TIME_W : 0;
    volW  = md->pb_ShowVolume ? PB_VOL_W : 0;
    muteW = md->pb_ShowMute ? md->pb_MuteW : 0;

    /* What's left for the scrubber after the right-aligned sections? */
    remaining = (WORD)(w - x);
    if (md->pb_ShowTime) {
        remaining = (WORD)(remaining - timeW - PB_SECTION_GAP);
    }
    if (md->pb_ShowVolume) {
        remaining = (WORD)(remaining - volW - PB_SECTION_GAP);
    }
    if (md->pb_ShowMute) {
        remaining = (WORD)(remaining - muteW - PB_SECTION_GAP);
    }
    /*
     * If the strip is too narrow to comfortably hold the scrubber
     * AND the volume slider, narrow the volume slider down toward
     * PB_VOL_W_MIN before sacrificing the scrubber. The transport
     * buttons + mute always keep their natural size.
     */
    if (remaining < 64 && md->pb_ShowVolume && volW > PB_VOL_W_MIN) {
        WORD give;

        give = (WORD)(64 - remaining);
        if (give > volW - PB_VOL_W_MIN) {
            give = (WORD)(volW - PB_VOL_W_MIN);
        }
        volW = (WORD)(volW - give);
        remaining = (WORD)(remaining + give);
    }
    if (remaining < 24) {
        remaining = 24;
    }
    scrubW = md->pb_ShowScrub ? remaining : 0;

    md->pb_ScrubX = x;
    md->pb_ScrubW = scrubW;
    x = (WORD)(x + scrubW);
    if (md->pb_ShowScrub) {
        x = (WORD)(x + PB_SECTION_GAP);
    }

    md->pb_TimeX = x;
    md->pb_TimeW = timeW;
    if (md->pb_ShowTime) {
        x = (WORD)(x + timeW + PB_SECTION_GAP);
    }

    md->pb_VolX = x;
    md->pb_VolW = volW;
    if (md->pb_ShowVolume) {
        x = (WORD)(x + volW + PB_SECTION_GAP);
    }

    md->pb_MuteX = md->pb_ShowMute ? x : 0;
}

/* ------------------------------------------------------------------ */
/* Hit tests: return PB_BTN_* on hit, -1 on miss.                      */
/* All coordinates are gadget-relative.                                 */
/* ------------------------------------------------------------------ */
static int
PB_HitTestButton(struct PlaybackData *md, WORD x, WORD y, WORD gh)
{
    int i;
    WORD top;
    WORD bot;

    if (md == NULL) {
        return PB_BTN_NONE;
    }
    /*
     * Buttons sit in a vertically-centred band of pb_BtnH pixels.
     * Mis-clicks above/below the band must not count as a press,
     * otherwise touching the empty margin would dispatch a
     * transport command.
     */
    top = md->pb_BtnTop;
    bot = (WORD)(top + md->pb_BtnH);
    if (top < 0) {
        top = 0;
    }
    if (bot > gh) {
        bot = gh;
    }
    if (y < top || y >= bot) {
        return PB_BTN_NONE;
    }
    for (i = 0; i < md->pb_VisBtnCount; i++) {
        if (x >= md->pb_VisBtnX[i] &&
            x < md->pb_VisBtnX[i] + md->pb_BtnW) {
            return (int)md->pb_VisBtnId[i];
        }
    }
    if (md->pb_ShowMute && x >= md->pb_MuteX &&
        x < md->pb_MuteX + md->pb_MuteW) {
        return PB_BTN_MUTE;
    }
    return PB_BTN_NONE;
}

static int
PB_HitTestScrub(struct PlaybackData *md, WORD x, WORD y, WORD gh)
{
    if (md == NULL || !md->pb_ShowScrub || y < 0 || y >= gh) {
        return 0;
    }
    if (x >= md->pb_ScrubX && x < md->pb_ScrubX + md->pb_ScrubW) {
        return 1;
    }
    return 0;
}

static int
PB_HitTestVolume(struct PlaybackData *md, WORD x, WORD y, WORD gh)
{
    if (md == NULL || !md->pb_ShowVolume || y < 0 || y >= gh) {
        return 0;
    }
    if (x >= md->pb_VolX && x < md->pb_VolX + md->pb_VolW) {
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pixel <-> value conversion                                          */
/* ------------------------------------------------------------------ */
/*
 * (rel/span) * scale, computed without overflowing ULONG. Used by the
 * scrubber to project a pixel offset onto the engine's microsecond-
 * scale duration (which can easily be billions of microseconds).
 *
 * The math: scale = q*span + r where q = scale/span, r = scale%span.
 *    rel * scale / span = rel * q + (rel * r) / span
 * rel <= span so rel*q <= scale (fits in ULONG) and rel*r < span*span
 * which fits in ULONG when span is small (gadget pixel widths are
 * bounded by the screen, hence well under 65536).
 */
static ULONG
PB_ScaleProject(ULONG rel, ULONG span, ULONG scale)
{
    ULONG q;
    ULONG r;

    if (span == 0) {
        return 0;
    }
    if (rel > span) {
        rel = span;
    }
    q = scale / span;
    r = scale - q * span;
    return rel * q + (rel * r) / span;
}

static ULONG
PB_PixelToPos(struct PlaybackData *md, WORD px)
{
    LONG rel;
    ULONG span;

    if (md == NULL || md->pb_ScrubW <= 1 || md->pb_Duration == 0) {
        return 0;
    }
    rel = (LONG)px - (LONG)md->pb_ScrubX;
    if (rel < 0) {
        rel = 0;
    }
    if (rel > md->pb_ScrubW - 1) {
        rel = md->pb_ScrubW - 1;
    }
    span = (ULONG)(md->pb_ScrubW - 1);
    return PB_ScaleProject((ULONG)rel, span, md->pb_Duration);
}

static ULONG
PB_PixelToVol(struct PlaybackData *md, WORD px)
{
    LONG rel;
    ULONG span;

    if (md == NULL || md->pb_VolW <= 1) {
        return 0;
    }
    rel = (LONG)px - (LONG)md->pb_VolX;
    if (rel < 0) {
        rel = 0;
    }
    if (rel > md->pb_VolW - 1) {
        rel = md->pb_VolW - 1;
    }
    span = (ULONG)(md->pb_VolW - 1);
    /* span and 0x10000 are both small; direct mul fits in 32 bits. */
    return ((ULONG)rel * 0x10000UL) / span;
}

/* ------------------------------------------------------------------ */
/* Drawing primitives                                                   */
/* ------------------------------------------------------------------ */
/*
 * Draw a 1-pixel "bevel" frame the way native Amiga 3D gadgets do:
 *   top edge + left edge in one pen, bottom edge + right edge in
 *   the other. Callers pass the screen's actual SHINEPEN / SHADOWPEN
 *   numbers (not raw indices) so the bevel automatically follows the
 *   user's Workbench palette. Swap the two pens to flip raised -> inset.
 *
 * This is the same approach as tapedeck.gadget's QuickBevel(); we just
 * draw it from C with Move()/Draw() rather than the hand-coded asm
 * PolyDraw() that tapedeck shipped with.
 */
static void
PB_DrawBevel(struct RastPort *rp, WORD x, WORD y, WORD w, WORD h,
    UWORD topLeftPen, UWORD botRightPen)
{
    if (rp == NULL || w < 2 || h < 2) {
        return;
    }
    SetAPen(rp, topLeftPen);
    Move(rp, x, y + h - 1);
    Draw(rp, x, y);
    Draw(rp, x + w - 1, y);
    SetAPen(rp, botRightPen);
    Draw(rp, x + w - 1, y + h - 1);
    Draw(rp, x, y + h - 1);
}

/*
 * Draw one transport button using the host screen's pen scheme so
 * the strip looks the same as every other Amiga gadget on the
 * Workbench. btnIdx selects the glyph (rewind / play / pause /
 * stop / ffwd / mute). pressed=TRUE renders the button in its
 * "down" state:
 *   - the bevel is flipped (shadow on the top/left, shine on the
 *     bottom/right) so it looks recessed;
 *   - the inner fill switches from BACKGROUNDPEN to FILLPEN, the
 *     glyph from TEXTPEN to FILLTEXTPEN, matching the standard
 *     selected-gadget colour pair on the active screen;
 *   - the glyph is shifted one pixel right and down, which is the
 *     subtle visual cue Workbench buttons use to telegraph "this
 *     button is being pressed".
 *
 * For PB_BTN_PLAY we choose the play vs pause glyph from the
 * mirrored player state. For PB_BTN_MUTE we render a small speaker,
 * and overlay a red X when muted - regardless of press state - so
 * the mute toggle's value is always obvious.
 */
static void
PB_DrawButton(struct RastPort *rp, struct PlaybackData *md,
    int btnIdx, WORD x, WORD y, WORD w, WORD h, BOOL pressed)
{
    UWORD penShine;
    UWORD penShadow;
    UWORD penBg;
    UWORD penGlyph;
    UWORD penTopLeft;
    UWORD penBotRight;
    WORD cx;
    WORD cy;
    WORD ox;
    WORD oy;
    BOOL paused;

    if (rp == NULL || md == NULL || w < 4 || h < 4) {
        return;
    }

    penShine  = PB_DriPen(md, SHINEPEN, 2);
    penShadow = PB_DriPen(md, SHADOWPEN, 1);
    if (pressed) {
        penTopLeft  = penShadow;
        penBotRight = penShine;
        penBg       = PB_DriPen(md, FILLPEN, 3);
        penGlyph    = PB_DriPen(md, FILLTEXTPEN, 1);
    } else {
        penTopLeft  = penShine;
        penBotRight = penShadow;
        penBg       = PB_DriPen(md, BACKGROUNDPEN, 0);
        penGlyph    = PB_DriPen(md, TEXTPEN, 1);
    }

    SetAPen(rp, penBg);
    RectFill(rp, x + 1, y + 1, x + w - 2, y + h - 2);
    PB_DrawBevel(rp, x, y, w, h, penTopLeft, penBotRight);

    /*
     * Shift the glyph 1 px right + down when pressed so the icon
     * appears to sink into the recessed bevel - mirrors what
     * button.gadget / tapedeck.gadget do on the same screen.
     */
    ox = pressed ? (WORD)1 : (WORD)0;
    oy = pressed ? (WORD)1 : (WORD)0;
    cx = (WORD)(x + w / 2 + ox);
    cy = (WORD)(y + h / 2 + oy);
    SetAPen(rp, penGlyph);

    switch (btnIdx) {
    case PB_BTN_REW: {
        WORD r;

        r = (WORD)((h / 2) - 2);
        if (r < 2) {
            r = 2;
        }
        Move(rp, cx - 1, cy - r);
        Draw(rp, cx - 1, cy + r);
        Draw(rp, cx - r - 1, cy);
        Draw(rp, cx - 1, cy - r);
        Move(rp, cx + r + 1, cy - r);
        Draw(rp, cx + r + 1, cy + r);
        Draw(rp, cx + 1, cy);
        Draw(rp, cx + r + 1, cy - r);
        break;
    }
    case PB_BTN_PLAY:
        /*
         * Combined play/pause toggle: when a dedicated pause button
         * is NOT shown, this single button mirrors player state -
         * triangle when stopped/paused, bars when playing. With a
         * separate pause button visible (PB_ShowPause TRUE), the
         * play button is always the triangle; pressing it always
         * issues PBM_Play and the dedicated PB_BTN_PAUSE handles
         * pausing.
         */
        paused = (md->pb_State != FFMS_PLAYING);
        if (md->pb_ShowPause || paused) {
            WORD r;

            r = (WORD)((h / 2) - 2);
            if (r < 2) {
                r = 2;
            }
            Move(rp, cx - r / 2, cy - r);
            Draw(rp, cx - r / 2, cy + r);
            Draw(rp, cx + r, cy);
            Draw(rp, cx - r / 2, cy - r);
        } else {
            WORD r;

            r = (WORD)((h / 2) - 2);
            if (r < 2) {
                r = 2;
            }
            RectFill(rp, cx - 3, cy - r, cx - 1, cy + r);
            RectFill(rp, cx + 1, cy - r, cx + 3, cy + r);
        }
        break;
    case PB_BTN_PAUSE: {
        WORD r;

        r = (WORD)((h / 2) - 2);
        if (r < 2) {
            r = 2;
        }
        RectFill(rp, cx - 3, cy - r, cx - 1, cy + r);
        RectFill(rp, cx + 1, cy - r, cx + 3, cy + r);
        break;
    }
    case PB_BTN_STOP: {
        WORD r;

        r = (WORD)((h / 2) - 2);
        if (r < 2) {
            r = 2;
        }
        RectFill(rp, cx - r, cy - r, cx + r - 1, cy + r - 1);
        break;
    }
    case PB_BTN_FFWD: {
        WORD r;

        r = (WORD)((h / 2) - 2);
        if (r < 2) {
            r = 2;
        }
        Move(rp, cx - r - 1, cy - r);
        Draw(rp, cx - r - 1, cy + r);
        Draw(rp, cx - 1, cy);
        Draw(rp, cx - r - 1, cy - r);
        Move(rp, cx + 1, cy - r);
        Draw(rp, cx + 1, cy + r);
        Draw(rp, cx + r + 1, cy);
        Draw(rp, cx + 1, cy - r);
        break;
    }
    case PB_BTN_MUTE: {
        WORD r;

        r = (WORD)((h / 2) - 2);
        if (r < 2) {
            r = 2;
        }
        Move(rp, cx - r, cy - r / 2);
        Draw(rp, cx - r, cy + r / 2);
        Draw(rp, cx, cy + r);
        Draw(rp, cx, cy - r);
        Draw(rp, cx - r, cy - r / 2);
        if (md->pb_Mute) {
            /*
             * Mute "X" overlay. We deliberately pick the screen's
             * SHADOWPEN here - on most palettes that's the darkest
             * pen and is clearly visible whether the speaker icon
             * is drawn over BACKGROUNDPEN or FILLPEN. Using
             * FILLPEN/TEXTPEN here would risk the X disappearing
             * against the matching button background while pressed.
             */
            SetAPen(rp, penShadow);
            Move(rp, cx + 1, cy - r);
            Draw(rp, cx + r, cy + r);
            Move(rp, cx + r, cy - r);
            Draw(rp, cx + 1, cy + r);
        }
        break;
    }
    default:
        break;
    }
}

/*
 * Scrubber slider: bevel box with a filled "thumb" at the position
 * proportional to pb_Position / pb_Duration. The trough is one pixel
 * thinner on each side than the gadget rectangle for visual padding.
 */
static void
PB_DrawScrubber(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp)
{
    WORD x;
    WORD y;
    WORD w;
    WORD h;
    WORD thumbX;
    WORD thumbW;

    if (gad == NULL || md == NULL || rp == NULL || !md->pb_ShowScrub) {
        return;
    }
    /*
     * The scrubber sits in the same vertically-centred band as the
     * transport buttons (pb_BtnTop / pb_BtnH) and now fills that
     * band's full height. A track the same height as the buttons is
     * much easier to grab with the mouse than a slim line, which is
     * the user-visible improvement you asked for - "chunkier track,
     * easier to grab". The knob is no longer drawn extending outside
     * the trough; it is a beveled rectangle inside the band, which
     * reads naturally against a thicker track.
     */
    x = (WORD)(gad->LeftEdge + md->pb_ScrubX);
    y = (WORD)(gad->TopEdge + md->pb_BtnTop);
    w = md->pb_ScrubW;
    h = md->pb_BtnH;
    if (w < 4 || h < 4) {
        return;
    }
    {
        UWORD penShine;
        UWORD penShadow;
        UWORD penTrough;
        UWORD penKnob;

        penShine  = PB_DriPen(md, SHINEPEN, 2);
        penShadow = PB_DriPen(md, SHADOWPEN, 1);
        penTrough = PB_DriPen(md, BACKGROUNDPEN, 0);
        penKnob   = PB_DriPen(md, FILLPEN, 3);

        /*
         * Trough: BACKGROUNDPEN fill behind an inset bevel
         * (shadow top-left, shine bottom-right) so the slot looks
         * sunken into the strip. This is the exact look slider.gadget
         * uses for its track.
         */
        SetAPen(rp, penTrough);
        RectFill(rp, x + 1, y + 1, x + w - 2, y + h - 2);
        PB_DrawBevel(rp, x, y, w, h, penShadow, penShine);

        if (md->pb_Duration > 0) {
            ULONG ratio;
            ULONG span;
            ULONG denom;

            span = (ULONG)(w - 4);
            /*
             * thumb_pixel = (position * span) / duration. Position
             * can be a microsecond count of billions, so we factor
             * through (duration / span) to keep the math in 32
             * bits. Loss of precision is bounded by 1 pixel and is
             * imperceptible to the eye.
             */
            denom = md->pb_Duration / span;
            if (denom == 0) {
                ratio = (md->pb_Position * span) / md->pb_Duration;
            } else {
                ratio = md->pb_Position / denom;
            }
            if (ratio > span) {
                ratio = span;
            }

            /*
             * Knob: raised bevel filled with FILLPEN. Width is
             * scaled with the trough height so it keeps a
             * recognisable knob shape at any strip size.
             */
            thumbW = (WORD)(h / 2);
            if (thumbW < 8) {
                thumbW = 8;
            }
            if (thumbW > w / 2) {
                thumbW = (WORD)(w / 2);
            }
            thumbX = (WORD)(x + 2 + (WORD)ratio - thumbW / 2);
            if (thumbX < x + 2) {
                thumbX = (WORD)(x + 2);
            }
            if (thumbX + thumbW > x + w - 2) {
                thumbX = (WORD)(x + w - 2 - thumbW);
            }
            SetAPen(rp, penKnob);
            RectFill(rp, thumbX + 1, y + 2,
                thumbX + thumbW - 2, y + h - 3);
            PB_DrawBevel(rp, thumbX, (WORD)(y + 1), thumbW,
                (WORD)(h - 2), penShine, penShadow);
        }
    }
}

static void
PB_DrawVolume(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp)
{
    WORD x;
    WORD y;
    WORD w;
    WORD h;
    ULONG ratio;
    ULONG span;

    if (gad == NULL || md == NULL || rp == NULL || !md->pb_ShowVolume) {
        return;
    }
    /*
     * Volume slider matches the scrubber height so the controls
     * present a uniform row. The fill bar inside the trough grows
     * left to right with volume.
     */
    x = (WORD)(gad->LeftEdge + md->pb_VolX);
    y = (WORD)(gad->TopEdge + md->pb_BtnTop);
    w = md->pb_VolW;
    h = md->pb_BtnH;
    if (w < 4 || h < 4) {
        return;
    }
    {
        UWORD penShine;
        UWORD penShadow;
        UWORD penTrough;
        UWORD penKnob;
        WORD knobW;
        WORD knobX;

        penShine  = PB_DriPen(md, SHINEPEN, 2);
        penShadow = PB_DriPen(md, SHADOWPEN, 1);
        penTrough = PB_DriPen(md, BACKGROUNDPEN, 0);
        /*
         * When muted we deliberately desaturate the knob to the
         * shadow pen instead of the highlight; this matches the
         * "audio disabled" look most native Amiga apps use.
         */
        penKnob   = md->pb_Mute ? penShadow
                                : PB_DriPen(md, FILLPEN, 3);

        SetAPen(rp, penTrough);
        RectFill(rp, x + 1, y + 1, x + w - 2, y + h - 2);
        PB_DrawBevel(rp, x, y, w, h, penShadow, penShine);

        span = (ULONG)(w - 4);
        /*
         * Volume is in 0..0x10000 (well under 32 bits) and span is
         * a pixel width (< 2^12), so the direct multiply is safe.
         */
        ratio = (md->pb_Volume * span) / 0x10000UL;
        if (ratio > span) {
            ratio = span;
        }

        /*
         * Render the volume slider as a small raised knob inside
         * the recessed trough, matching the scrubber visual. The
         * old "fill the trough up to the value" bar looked correct
         * at low volume but at 100% it filled the whole trough
         * with a solid blue block, which made it hard to recognise
         * as a slider control. A knob is unambiguous.
         */
        knobW = (WORD)(h / 2);
        if (knobW < 8) {
            knobW = 8;
        }
        if (knobW > w / 2) {
            knobW = (WORD)(w / 2);
        }
        knobX = (WORD)(x + 2 + (WORD)ratio - knobW / 2);
        if (knobX < x + 2) {
            knobX = (WORD)(x + 2);
        }
        if (knobX + knobW > x + w - 2) {
            knobX = (WORD)(x + w - 2 - knobW);
        }
        SetAPen(rp, penKnob);
        RectFill(rp, knobX + 1, y + 2,
            knobX + knobW - 2, y + h - 3);
        PB_DrawBevel(rp, knobX, (WORD)(y + 1), knobW,
            (WORD)(h - 2), penShine, penShadow);
    }
}

static void
PB_FormatTime(ULONG seconds, char *out)
{
    ULONG h;
    ULONG m;
    ULONG s;
    int idx;

    h = seconds / 3600UL;
    m = (seconds / 60UL) % 60UL;
    s = seconds % 60UL;
    idx = 0;
    if (h > 0) {
        out[idx++] = (char)('0' + ((h / 10UL) % 10UL));
        out[idx++] = (char)('0' + (h % 10UL));
        out[idx++] = ':';
    }
    out[idx++] = (char)('0' + ((m / 10UL) % 10UL));
    out[idx++] = (char)('0' + (m % 10UL));
    out[idx++] = ':';
    out[idx++] = (char)('0' + ((s / 10UL) % 10UL));
    out[idx++] = (char)('0' + (s % 10UL));
    out[idx] = '\0';
}

static void
PB_DrawTime(struct Gadget *gad, struct PlaybackData *md,
    struct RastPort *rp)
{
    char cur[12];
    char tot[12];
    char line[28];
    int i;
    int j;
    ULONG curS;
    ULONG totS;
    ULONG scale;
    WORD x;
    WORD y;
    WORD w;
    WORD h;
    WORD baseY;

    if (gad == NULL || md == NULL || rp == NULL || !md->pb_ShowTime) {
        return;
    }
    x = (WORD)(gad->LeftEdge + md->pb_TimeX);
    y = (WORD)(gad->TopEdge + md->pb_BtnTop);
    w = md->pb_TimeW;
    h = md->pb_BtnH;
    if (w < 4 || h < 4) {
        return;
    }
    /*
     * Clear only the button-band rectangle to the screen's
     * BACKGROUNDPEN. The strip-wide background was already cleared
     * in PB_DrawAll, so painting just our band keeps the row
     * aligned with the other controls and saves a few pixels of
     * redundant fill on every poll-driven refresh.
     */
    SetAPen(rp, PB_DriPen(md, BACKGROUNDPEN, 0));
    RectFill(rp, x, y, x + w - 1, y + h - 1);

    scale = md->pb_TimeScale ? md->pb_TimeScale : 1UL;
    curS = md->pb_Position / scale;
    totS = md->pb_Duration / scale;
    PB_FormatTime(curS, cur);
    PB_FormatTime(totS, tot);

    j = 0;
    for (i = 0; cur[i] != '\0' && j < (int)sizeof(line) - 1; i++) {
        line[j++] = cur[i];
    }
    line[j++] = '/';
    for (i = 0; tot[i] != '\0' && j < (int)sizeof(line) - 1; i++) {
        line[j++] = tot[i];
    }
    line[j] = '\0';

    SetAPen(rp, PB_DriPen(md, TEXTPEN, 1));
    SetBPen(rp, PB_DriPen(md, BACKGROUNDPEN, 0));
    SetDrMd(rp, JAM2);
    /*
     * Centre the text vertically inside the button-band rectangle.
     * Standard glyph metrics: the top of the glyph row is at
     * baseY - TxBaseline, the bottom is at baseY + (FontH - TxBaseline).
     * For the row to be centred on (y + h/2):
     *     baseY = y + (h - FontH)/2 + TxBaseline
     * We use rp->TxBaseline (current font baseline) and pb_FontH
     * (height of the same font, snapped from DrawInfo). With both
     * available the result is pixel-accurate on Topaz 8 and on
     * larger system fonts; if pb_FontH is somehow zero we fall
     * back to twice the baseline, which is what an Amiga screen
     * font almost always is for its descent-free defaults.
     */
    {
        WORD fontH;

        fontH = (WORD)(md->pb_FontH ? md->pb_FontH
                                    : (rp->TxBaseline + 2));
        baseY = (WORD)(y + (h - fontH) / 2 + rp->TxBaseline);
    }
    Move(rp, x, baseY);
    Text(rp, (STRPTR)line, (LONG)j);
}

static void
PB_DrawAll(struct Gadget *gad, struct PlaybackData *md, struct RastPort *rp)
{
    WORD x;
    WORD y;
    WORD w;
    WORD h;
    int i;
    BOOL pressed;

    if (gad == NULL || md == NULL || rp == NULL) {
        return;
    }
    x = gad->LeftEdge;
    y = gad->TopEdge;
    w = gad->Width;
    h = gad->Height;
    if (w < 1 || h < 1) {
        return;
    }

    /*
     * Wipe the whole strip to the screen's BACKGROUNDPEN before we
     * lay anything over it - falls back to pen 0 only if there's
     * no DrawInfo cached yet, which only happens for the very
     * first render. Without this the strip would leak whatever was
     * underneath when sections collapse (e.g. PB_ShowMute toggled
     * off at runtime).
     */
    SetAPen(rp, PB_DriPen(md, BACKGROUNDPEN, 0));
    RectFill(rp, x, y, x + w - 1, y + h - 1);

    /*
     * Transport buttons. pb_BtnTop/BtnH place the buttons in a
     * vertically-centred band so a tall strip leaves balanced
     * padding above and below the buttons rather than stretching
     * them to fill the height. We iterate the visible list built
     * by PB_BuildVisibleButtons, so hidden controls leave no gap.
     */
    for (i = 0; i < md->pb_VisBtnCount; i++) {
        int btnId;

        btnId = (int)md->pb_VisBtnId[i];
        pressed = (md->pb_PressedButton == btnId &&
            md->pb_HotButton == btnId);
        PB_DrawButton(rp, md, btnId,
            (WORD)(x + md->pb_VisBtnX[i]),
            (WORD)(y + md->pb_BtnTop),
            md->pb_BtnW, md->pb_BtnH, pressed);
    }
    PB_DrawScrubber(gad, md, rp);
    PB_DrawTime(gad, md, rp);
    PB_DrawVolume(gad, md, rp);
    if (md->pb_ShowMute) {
        pressed = (md->pb_PressedButton == PB_BTN_MUTE &&
            md->pb_HotButton == PB_BTN_MUTE);
        PB_DrawButton(rp, md, PB_BTN_MUTE,
            (WORD)(x + md->pb_MuteX),
            (WORD)(y + md->pb_BtnTop),
            md->pb_MuteW, md->pb_BtnH, pressed);
    }
}

/*
 * Canonical BOOPSI gadget redraw helper for use OUTSIDE GM_RENDER.
 * Per intuition/cghooks autodocs (and the long-form discussion in
 * examples7/boopsi.txt the host hands us as reference), a gadget
 * that draws itself from GM_HANDLEINPUT / GM_GOACTIVE / OM_UPDATE
 * MUST obtain its rastport via ObtainGIRPort(), draw, then
 * ReleaseGIRPort(). Drawing directly to gi->gi_RastPort is the
 * window's shared rastport without our gadget's clip region and
 * pen state - on a Workbench screen Intuition will happily wipe
 * our pressed-button bevel a few microseconds later, which is
 * exactly the "the buttons never look pressed" symptom we were
 * seeing.
 *
 * PB_RedrawWithGI is the one helper everything below calls when
 * it needs the visual to refresh in response to user input.
 */
static void
PB_RedrawWithGI(struct Gadget *gad, struct PlaybackData *md,
    struct GadgetInfo *gi)
{
    struct RastPort *rp;

    if (gad == NULL || md == NULL || gi == NULL) {
        return;
    }
    PB_SnapFont(md, gi);
    rp = ObtainGIRPort(gi);
    if (rp != NULL) {
        PB_DrawAll(gad, md, rp);
        ReleaseGIRPort(rp);
    }
}

/* ------------------------------------------------------------------ */
/* Dispatch a button press to the bound player.                        */
/* ------------------------------------------------------------------ */
static ULONG
PB_ActionForButton(int btn)
{
    switch (btn) {
    case PB_BTN_REW:
        return PBM_Rewind;
    case PB_BTN_PLAY:
        /*
         * The play button always issues PBM_TogglePlayPause: when
         * the dedicated pause button is shown the toggle is still
         * the right thing (clicking play while playing restarts
         * the stream, clicking again pauses, etc.) and when it
         * isn't shown the play button is the only way to pause.
         */
        return PBM_TogglePlayPause;
    case PB_BTN_PAUSE:
        return PBM_Pause;
    case PB_BTN_STOP:
        return PBM_Stop;
    case PB_BTN_FFWD:
        return PBM_FastForward;
    case PB_BTN_MUTE:
        return PBM_ToggleMute;
    default:
        break;
    }
    return 0;
}

static void
PB_NotifyAction(Object *o, struct GadgetInfo *gi, struct PlaybackData *md,
    ULONG flags)
{
    if (o == NULL || gi == NULL || md == NULL || md->pb_Action == 0) {
        return;
    }
    /*
     * Publish the pending command as a normal BOOPSI notification.
     * The host demo now wires playback.gadget to a modelclass whose
     * ICA_TARGET is ICTARGET_IDCMP, so this NotifyAttrs call becomes
     * an IDCMP_IDCMPUPDATE in the application process. The actual
     * FastForward method dispatch still happens in that process, not
     * here in input.device context.
     */
    NotifyAttrs(o, gi, flags,
        PB_Action, md->pb_Action,
        TAG_DONE);
}

/*
 * Per the user's expectation that a video transport-strip's REW /
 * FFWD buttons skip backward and forward by a fixed amount (rather
 * than jumping straight to the start or end of the movie, which is
 * what hardware tape decks model but is not what video viewers
 * expect), we step by 10 seconds. pb_TimeScale tells us how many
 * engine units make one second; the host sets it to FF_TIMESCALE_USEC
 * (1_000_000) in PlayerTest.c.
 */
#define PB_SKIP_SECONDS 10UL

static void
PB_DispatchButton(struct PlaybackData *md, int btn)
{
    Object *p;
    struct plmSeek seek;
    ULONG step;
    ULONG target;

    PB_Trace((CONST_STRPTR)"DispatchButton: md=$%08lx player=$%08lx btn=%ld",
        (unsigned long)md,
        (unsigned long)(md != NULL ? md->pb_Player : NULL),
        (long)btn);
    if (md == NULL || md->pb_Player == NULL) {
        return;
    }
    p = md->pb_Player;
    step = (md->pb_TimeScale ? md->pb_TimeScale : 1UL) * PB_SKIP_SECONDS;
    switch (btn) {
    case PB_BTN_REW:
        /*
         * Skip backward by step (default 10s). Clamp to 0 so we
         * never wrap a ULONG, which would make the engine seek to
         * near-end and look broken.
         */
        target = (md->pb_Position > step) ? md->pb_Position - step : 0UL;
        seek.MethodID = PLAYERM_Seek;
        seek.plm_Time = target;
        seek.plm_Flags = 0;
        DoMethodA(p, (Msg)&seek);
        md->pb_Position = target;
        break;
    case PB_BTN_PLAY:
        DoMethod(p, PLAYERM_TogglePlayPause);
        break;
    case PB_BTN_PAUSE:
        DoMethod(p, PLAYERM_Pause);
        break;
    case PB_BTN_STOP:
        DoMethod(p, PLAYERM_Stop);
        md->pb_State = FFMS_STOPPED;
        break;
    case PB_BTN_FFWD:
        /*
         * Skip forward by step. Clamp at pb_Duration if known so
         * a press near the end of the movie doesn't run off the
         * end of the timeline and trigger an EOS-then-stop.
         */
        target = md->pb_Position + step;
        if (md->pb_Duration > 0 && target > md->pb_Duration) {
            target = md->pb_Duration;
        }
        seek.MethodID = PLAYERM_Seek;
        seek.plm_Time = target;
        seek.plm_Flags = 0;
        DoMethodA(p, (Msg)&seek);
        md->pb_Position = target;
        break;
    case PB_BTN_MUTE:
        md->pb_Mute = (UBYTE)(md->pb_Mute ? 0 : 1);
        SetAttrs(p, PLAYER_Mute, (ULONG)md->pb_Mute, TAG_DONE);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Dispatcher                                                          */
/* ------------------------------------------------------------------ */
static ULONG HOOKCALL
PlaybackDispatcher(REG(a0, Class *cl), REG(a2, Object *o), REG(a1, Msg msg))
{
    struct Gadget *gad;

    gad = (struct Gadget *)o;
    switch (msg->MethodID) {
    case OM_NEW:
        return PB_OMNew(cl, gad, (struct opSet *)msg);
    case OM_DISPOSE:
        PB_OMDispose(cl, gad, msg);
        return 0;
    case OM_SET:
    case OM_UPDATE:
        return PB_OMSet(cl, gad, (struct opSet *)msg);
    case OM_GET:
        return PB_OMGet(cl, gad, (struct opGet *)msg);
    case GM_LAYOUT:
        return PB_GMLayout(cl, gad, (struct gpLayout *)msg);
    case GM_RENDER:
        return PB_GMRender(cl, gad, (struct gpRender *)msg);
    case GM_HITTEST:
        return PB_GMHitTest(gad, (struct gpHitTest *)msg);
    case GM_GOACTIVE:
        return PB_GMGoActive(cl, gad, (struct gpInput *)msg);
    case GM_HANDLEINPUT:
        return PB_GMHandleInput(cl, gad, (struct gpInput *)msg);
    case GM_GOINACTIVE:
        return PB_GMGoInactive(cl, gad, (struct gpGoInactive *)msg);
    case PBM_Refresh:
        return PB_Refresh(cl, gad, (struct pbmRefresh *)msg);
    case PBM_Play:
        if (gad != NULL) {
            PB_DispatchButton(PB_Data(cl, gad), PB_BTN_PLAY);
        }
        return 0;
    case PBM_Pause:
        if (gad != NULL) {
            Object *p;

            p = PB_Data(cl, gad)->pb_Player;
            if (p != NULL) {
                DoMethod(p, PLAYERM_Pause);
            }
        }
        return 0;
    case PBM_Stop:
        if (gad != NULL) {
            PB_DispatchButton(PB_Data(cl, gad), PB_BTN_STOP);
        }
        return 0;
    case PBM_Rewind:
        if (gad != NULL) {
            PB_DispatchButton(PB_Data(cl, gad), PB_BTN_REW);
        }
        return 0;
    case PBM_FastForward:
        if (gad != NULL) {
            PB_DispatchButton(PB_Data(cl, gad), PB_BTN_FFWD);
        }
        return 0;
    case PBM_TogglePlayPause:
        if (gad != NULL) {
            PB_DispatchButton(PB_Data(cl, gad), PB_BTN_PLAY);
        }
        return 0;
    case PBM_ToggleMute:
        if (gad != NULL) {
            PB_DispatchButton(PB_Data(cl, gad), PB_BTN_MUTE);
        }
        return 0;
    case PBM_SeekTo:
        /*
         * Apply the currently-shown scrub position to the bound
         * player. Dispatched from the host's IDCMP_GADGETUP after
         * a scrub release (or repeatedly during a live drag), in
         * process context where PLAYERM_Seek is safe.
         */
        if (gad != NULL) {
            struct PlaybackData *md;
            Object *p;
            struct plmSeek seek;

            md = PB_Data(cl, gad);
            p = (md != NULL) ? md->pb_Player : NULL;
            if (p != NULL && md != NULL) {
                seek.MethodID = PLAYERM_Seek;
                seek.plm_Time = md->pb_Position;
                seek.plm_Flags = 0;
                DoMethodA(p, (Msg)&seek);
            }
        }
        return 0;
    case PBM_SetVolume:
        /*
         * Push the slider value back into the player. Same
         * timing contract as PBM_SeekTo.
         */
        if (gad != NULL) {
            struct PlaybackData *md;
            Object *p;

            md = PB_Data(cl, gad);
            p = (md != NULL) ? md->pb_Player : NULL;
            if (p != NULL && md != NULL) {
                SetAttrs(p,
                    PLAYER_Volume, md->pb_Volume,
                    TAG_DONE);
            }
        }
        return 0;
    default:
        return DoSuperMethodA(cl, o, msg);
    }
}

/* ------------------------------------------------------------------ */
/* OM_NEW                                                              */
/* ------------------------------------------------------------------ */
static ULONG
PB_OMNew(Class *cl, struct Gadget *gad, struct opSet *ops)
{
    struct PlaybackData *md;
    struct TagItem *t;
    struct TagItem *attrs;

    gad = (struct Gadget *)DoSuperMethodA(cl, (Object *)gad, (Msg)ops);
    if (gad == NULL) {
        return 0;
    }
    md = PB_Data(cl, gad);
    if (md == NULL) {
        CoerceMethod(cl, (Object *)gad, OM_DISPOSE);
        return 0;
    }
    memset(md, 0, sizeof(struct PlaybackData));

    md->pb_Volume = 0x10000UL;
    md->pb_PlayRate = FF_RATE_PLAY;
    md->pb_ShowScrub = 1;
    md->pb_ShowVolume = 1;
    md->pb_ShowMute = 1;
    md->pb_ShowTime = 1;
    /*
     * Default transport row: Rewind, Play (toggles to pause when
     * playing), Stop, FastForward. The dedicated Pause button is
     * OFF by default - the play button doubles as a pause toggle,
     * which is what most video viewers do.
     */
    md->pb_ShowRewind = 1;
    md->pb_ShowPlay = 1;
    md->pb_ShowPause = 0;
    md->pb_ShowStop = 1;
    md->pb_ShowFastForward = 1;
    md->pb_TimeScale = 1;
    md->pb_HotButton = PB_BTN_NONE;
    md->pb_PressedButton = PB_BTN_NONE;
    md->pb_State = FFMS_STOPPED;

    /*
     * Reaction-style activity bits. GACT_RELVERIFY for click feedback,
     * GACT_IMMEDIATE so we get GADGETDOWN, GACT_FOLLOWMOUSE so we
     * receive MOUSEMOVE during scrub drag (mirrors how tapedeck.gadget
     * exposes its slider).
     */
    gad->Activation |= (GACT_RELVERIFY | GACT_IMMEDIATE | GACT_FOLLOWMOUSE);

    attrs = ops->ops_AttrList;
    if (attrs != NULL) {
        while ((t = NextTagItem(&attrs)) != NULL) {
            PB_ApplyTag(md, t->ti_Tag, t->ti_Data);
        }
    }
    if (md->pb_Player != NULL) {
        PB_PollPlayer(md);
    }
    PB_RecomputeLayout(gad, md);
    return (ULONG)gad;
}

/* ------------------------------------------------------------------ */
/* OM_DISPOSE                                                          */
/* ------------------------------------------------------------------ */
static void
PB_OMDispose(Class *cl, struct Gadget *gad, Msg msg)
{
    struct PlaybackData *md;

    md = PB_Data(cl, gad);
    (void)md;
    DoSuperMethodA(cl, (Object *)gad, msg);
}

/* ------------------------------------------------------------------ */
/* OM_SET / OM_UPDATE                                                   */
/* ------------------------------------------------------------------ */
static ULONG
PB_OMSet(Class *cl, struct Gadget *gad, struct opSet *ops)
{
    struct PlaybackData *md;
    struct TagItem *t;
    struct TagItem *attrs;
    ULONG rerender;
    ULONG superRet;

    md = PB_Data(cl, gad);
    rerender = 0;
    attrs = ops->ops_AttrList;
    if (attrs != NULL && md != NULL) {
        while ((t = NextTagItem(&attrs)) != NULL) {
            rerender |= PB_ApplyTag(md, t->ti_Tag, t->ti_Data);
        }
        PB_RecomputeLayout(gad, md);
        if (rerender && ops->ops_GInfo != NULL) {
            /*
             * Route the redraw through ObtainGIRPort so Intuition
             * clips it to the gadget rectangle and we don't fight
             * with the window's shared rastport state. A fresh
             * OM_SET from a relayouted host may also carry a new
             * GadgetInfo (e.g. window moved screens), so we refresh
             * pb_DrInfo inside PB_RedrawWithGI before drawing.
             */
            PB_RedrawWithGI(gad, md, ops->ops_GInfo);
        }
    }
    superRet = DoSuperMethodA(cl, (Object *)gad, (Msg)ops);
    if (rerender) {
        return 1;
    }
    return superRet;
}

/* ------------------------------------------------------------------ */
/* OM_GET                                                              */
/* ------------------------------------------------------------------ */
static ULONG
PB_OMGet(Class *cl, struct Gadget *gad, struct opGet *opg)
{
    struct PlaybackData *md;

    md = PB_Data(cl, gad);
    if (md == NULL || opg == NULL || opg->opg_Storage == NULL) {
        return 0;
    }
    switch (opg->opg_AttrID) {
    case PB_Player:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_Player;
        return 1;
    case PB_State:
        *(ULONG *)opg->opg_Storage = md->pb_State;
        return 1;
    case PB_Position:
        *(ULONG *)opg->opg_Storage = md->pb_Position;
        return 1;
    case PB_Duration:
        *(ULONG *)opg->opg_Storage = md->pb_Duration;
        return 1;
    case PB_Volume:
        *(ULONG *)opg->opg_Storage = md->pb_Volume;
        return 1;
    case PB_Mute:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_Mute;
        return 1;
    case PB_PlayRate:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_PlayRate;
        return 1;
    case PB_Action:
        *(ULONG *)opg->opg_Storage = md->pb_Action;
        return 1;
    case PB_ShowScrub:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowScrub;
        return 1;
    case PB_ShowVolume:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowVolume;
        return 1;
    case PB_ShowMute:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowMute;
        return 1;
    case PB_ShowTime:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowTime;
        return 1;
    case PB_ShowRewind:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowRewind;
        return 1;
    case PB_ShowPlay:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowPlay;
        return 1;
    case PB_ShowPause:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowPause;
        return 1;
    case PB_ShowStop:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowStop;
        return 1;
    case PB_ShowFastForward:
        *(ULONG *)opg->opg_Storage = (ULONG)md->pb_ShowFastForward;
        return 1;
    case PB_TimeScale:
        *(ULONG *)opg->opg_Storage = md->pb_TimeScale;
        return 1;
    case PB_StripHeight:
        *(ULONG *)opg->opg_Storage = (ULONG)PB_NaturalHeight(md);
        return 1;
    default:
        break;
    }
    return DoSuperMethod(cl, (Object *)gad, OM_GET, opg);
}

/* ------------------------------------------------------------------ */
/* GM_LAYOUT                                                            */
/* ------------------------------------------------------------------ */
static ULONG
PB_GMLayout(Class *cl, struct Gadget *gad, struct gpLayout *gpl)
{
    struct PlaybackData *md;

    md = PB_Data(cl, gad);
    if (md != NULL) {
        if (gpl != NULL) {
            PB_SnapFont(md, gpl->gpl_GInfo);
        }
        PB_RecomputeLayout(gad, md);
    }
    return DoSuperMethodA(cl, (Object *)gad, (Msg)gpl);
}

/* ------------------------------------------------------------------ */
/* GM_RENDER                                                           */
/* ------------------------------------------------------------------ */
static ULONG
PB_GMRender(Class *cl, struct Gadget *gad, struct gpRender *gpr)
{
    struct PlaybackData *md;

    md = PB_Data(cl, gad);
    if (md != NULL && gpr != NULL && gpr->gpr_RPort != NULL) {
        PB_SnapFont(md, gpr->gpr_GInfo);
        PB_RecomputeLayout(gad, md);
        if (md->pb_DragMode == PB_DRAG_NONE) {
            PB_PollPlayer(md);
        }
        PB_DrawAll(gad, md, gpr->gpr_RPort);
    }
    return DoSuperMethodA(cl, (Object *)gad, (Msg)gpr);
}

/* ------------------------------------------------------------------ */
/* GM_HITTEST                                                          */
/* ------------------------------------------------------------------ */
static ULONG
PB_GMHitTest(struct Gadget *gad, struct gpHitTest *gpht)
{
    WORD mx;
    WORD my;

    if (gpht == NULL || gad == NULL) {
        return 0;
    }
    mx = gpht->gpht_Mouse.X;
    my = gpht->gpht_Mouse.Y;
    if (mx >= 0 && my >= 0 && mx < gad->Width && my < gad->Height) {
        return GMR_GADGETHIT;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* GM_GOACTIVE                                                          */
/*                                                                      */
/* Convert the mouse-down position into one of three modes:             */
/*   - press a button (we redraw it as pressed and stay active until    */
/*     the mouse comes up, then dispatch on release-in-button)         */
/*   - drag the scrubber (continuous PLAYERM_Seek as mouse moves)       */
/*   - drag the volume bar (continuous PLAYER_Volume SetAttrs)          */
/* ------------------------------------------------------------------ */
static ULONG
PB_GMGoActive(Class *cl, struct Gadget *gad, struct gpInput *gpi)
{
    struct PlaybackData *md;
    WORD mx;
    WORD my;
    int btn;

    md = PB_Data(cl, gad);
    if (md == NULL || gpi == NULL || gpi->gpi_IEvent == NULL) {
        return GMR_NOREUSE;
    }
    mx = (WORD)(gpi->gpi_Mouse.X);
    my = (WORD)(gpi->gpi_Mouse.Y);

    /*
     * Refresh the cached screen font in case the host pulled the
     * window onto a different screen since the last GM_LAYOUT.
     */
    PB_SnapFont(md, gpi->gpi_GInfo);

    md->pb_DragMode = PB_DRAG_NONE;
    md->pb_PressedButton = PB_BTN_NONE;
    md->pb_HotButton = PB_BTN_NONE;

    btn = PB_HitTestButton(md, mx, my, gad->Height);
    PB_Trace((CONST_STRPTR)"GMGoActive: mouse=(%ld,%ld) hit_btn=%ld",
        (long)mx, (long)my, (long)btn);
    if (btn != PB_BTN_NONE) {
        md->pb_PressedButton = (BYTE)btn;
        md->pb_HotButton = (BYTE)btn;
        PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
        return GMR_MEACTIVE;
    }
    if (PB_HitTestScrub(md, mx, my, gad->Height)) {
        md->pb_DragMode = PB_DRAG_SCRUB;
        md->pb_Position = PB_PixelToPos(md, mx);
        PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
        return GMR_MEACTIVE;
    }
    if (PB_HitTestVolume(md, mx, my, gad->Height)) {
        md->pb_DragMode = PB_DRAG_VOL;
        md->pb_Volume = PB_PixelToVol(md, mx);
        PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
        return GMR_MEACTIVE;
    }
    return GMR_NOREUSE;
}

/* ------------------------------------------------------------------ */
/* GM_HANDLEINPUT                                                       */
/* ------------------------------------------------------------------ */
static ULONG
PB_GMHandleInput(Class *cl, struct Gadget *gad, struct gpInput *gpi)
{
    struct PlaybackData *md;
    struct InputEvent *ie;
    WORD mx;
    WORD my;

    md = PB_Data(cl, gad);
    if (md == NULL || gpi == NULL || gpi->gpi_IEvent == NULL) {
        return GMR_NOREUSE;
    }
    ie = gpi->gpi_IEvent;
    mx = (WORD)(gpi->gpi_Mouse.X);
    my = (WORD)(gpi->gpi_Mouse.Y);

    /*
     * Keep the cached DrawInfo fresh - palette changes (PaletteEditor
     * prefs editor saving new pens) refresh the DrawInfo on the next
     * IDCMP message we receive, and we want our recess/raised colour
     * choices to track those changes without the user having to
     * click outside the gadget first.
     */
    PB_SnapFont(md, gpi->gpi_GInfo);

    if (ie->ie_Class == IECLASS_RAWMOUSE) {
        if (ie->ie_Code == SELECTUP) {
            ULONG ret;

            ret = GMR_NOREUSE;
            switch (md->pb_DragMode) {
            case PB_DRAG_SCRUB:
                /*
                 * Final scrub position. Update the knob, store the
                 * SeekTo action, and return GMR_VERIFY so Intuition
                 * delivers IDCMP_GADGETUP to the host. The host's
                 * action consumer calls PBM_SeekTo on this gadget,
                 * which then issues PLAYERM_Seek to the player in
                 * process context.
                 */
                md->pb_Position = PB_PixelToPos(md, mx);
                md->pb_Action = PBM_SeekTo;
                PB_NotifyAction((Object *)gad, gpi->gpi_GInfo, md, 0);
                ret = GMR_NOREUSE | GMR_VERIFY;
                break;
            case PB_DRAG_VOL:
                md->pb_Volume = PB_PixelToVol(md, mx);
                md->pb_Action = PBM_SetVolume;
                PB_NotifyAction((Object *)gad, gpi->gpi_GInfo, md, 0);
                ret = GMR_NOREUSE | GMR_VERIFY;
                break;
            case PB_DRAG_NONE:
                /* Button release */
                if (md->pb_PressedButton != PB_BTN_NONE) {
                    int hit;
                    ULONG action;

                    hit = PB_HitTestButton(md, mx, my, gad->Height);
                    if (hit == md->pb_PressedButton) {
                        /*
                         * Never call PLAYERM_* from input.device.
                         * BOOPSI invokes GM_HANDLEINPUT on the input
                         * task, and starting FastForward playback from
                         * there can deadlock Intuition/graphics while
                         * audio keeps running. Store a pending action
                         * and let the application consume it from the
                         * IDCMP_GADGETUP it receives in process
                         * context.
                         */
                        action = PB_ActionForButton(md->pb_PressedButton);
                        md->pb_Action = action;
                        if (action != 0) {
                            PB_NotifyAction((Object *)gad,
                                gpi->gpi_GInfo, md, 0);
                            ret = GMR_NOREUSE | GMR_VERIFY;
                        }
                    }
                }
                break;
            default:
                break;
            }
            md->pb_DragMode = PB_DRAG_NONE;
            md->pb_PressedButton = PB_BTN_NONE;
            md->pb_HotButton = PB_BTN_NONE;
            PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
            return ret;
        }
        /*
         * IECODE_NOBUTTON during drag. We update the gadget's mirror
         * of the scrub / volume value and record pb_Action = PBM_*
         * so the host's IDCMP_INTUITICKS poll loop can pick it up and
         * dispatch the seek/volume change on every tick the user is
         * still dragging. We deliberately do not return GMR_VERIFY
         * here - per intuition/gadgetclass.h the gadget must NOT mix
         * GMR_VERIFY with GMR_MEACTIVE (only with NOREUSE or REUSE).
         * Routing the live update through the host's existing
         * INTUITICKS path keeps the seek call in process context and
         * naturally rate-limits it to ~10 Hz, which is comfortably
         * faster than the eye but well under the engine's seek cost.
         *
         * While paused this means the player keeps redrawing the
         * frame at the latest scrub position; while playing the audio
         * jumps to the new timestamp on each tick. Either way the
         * "scrub while paused" behaviour the user asked for is
         * supported - drag the knob, frames update under the cursor.
         */
        if (md->pb_DragMode == PB_DRAG_SCRUB) {
            ULONG newPos;

            newPos = PB_PixelToPos(md, mx);
            if (newPos != md->pb_Position) {
                md->pb_Position = newPos;
                md->pb_Action = PBM_SeekTo;
                PB_NotifyAction((Object *)gad, gpi->gpi_GInfo, md,
                    OPUF_INTERIM);
                PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
            }
            return GMR_MEACTIVE;
        }
        if (md->pb_DragMode == PB_DRAG_VOL) {
            md->pb_Volume = PB_PixelToVol(md, mx);
            PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
            return GMR_MEACTIVE;
        }
        if (md->pb_PressedButton != PB_BTN_NONE) {
            int hit;
            BYTE prevHot;

            hit = PB_HitTestButton(md, mx, my, gad->Height);
            prevHot = md->pb_HotButton;
            md->pb_HotButton = (hit == md->pb_PressedButton) ?
                md->pb_PressedButton : PB_BTN_NONE;
            if (md->pb_HotButton != prevHot) {
                PB_RedrawWithGI(gad, md, gpi->gpi_GInfo);
            }
            return GMR_MEACTIVE;
        }
    }
    return GMR_MEACTIVE;
}

/* ------------------------------------------------------------------ */
/* GM_GOINACTIVE                                                        */
/* ------------------------------------------------------------------ */
static ULONG
PB_GMGoInactive(Class *cl, struct Gadget *gad, struct gpGoInactive *gpgi)
{
    struct PlaybackData *md;

    md = PB_Data(cl, gad);
    if (md != NULL) {
        md->pb_DragMode = PB_DRAG_NONE;
        md->pb_PressedButton = PB_BTN_NONE;
        md->pb_HotButton = PB_BTN_NONE;
    }
    return DoSuperMethodA(cl, (Object *)gad, (Msg)gpgi);
}

/* ------------------------------------------------------------------ */
/* PBM_Refresh                                                       */
/* ------------------------------------------------------------------ */
static ULONG
PB_Refresh(Class *cl, struct Gadget *gad, struct pbmRefresh *pbm)
{
    struct PlaybackData *md;
    struct RastPort *rp;

    md = PB_Data(cl, gad);
    if (md == NULL) {
        return 0;
    }
    if (md->pb_DragMode == PB_DRAG_NONE) {
        PB_PollPlayer(md);
    }
    /*
     * PBM_Refresh exists primarily to re-poll the bound player's
     * state (position / duration / volume / mute) and update the
     * cached mirror. The actual repaint happens via Intuition: the
     * host calls RefreshGList(ctrls, win, NULL, 1) after PBM_Refresh
     * which kicks GM_RENDER and routes drawing through a properly
     * clipped rastport.
     *
     * Drawing directly here through pbm_GInfo->gi_RastPort caused
     * the strip to paint without our clip region, which is why
     * pressed-button and scrub-drag visuals never appeared on the
     * screen. We now do nothing visual in PBM_Refresh and rely on
     * the host's RefreshGList kick instead.
     */
    if (pbm != NULL && pbm->pbm_GInfo != NULL) {
        PB_SnapFont(md, pbm->pbm_GInfo);
    }
    /* Suppress unused-variable warning when the helper compiles with
     * -W set: rp was previously the drawing target, kept for future
     * use if PBM_Refresh ever needs to draw directly again. */
    rp = NULL;
    (void)rp;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Class registrar - called from PlayerGClass.c's _UserLibInit         */
/* ------------------------------------------------------------------ */
Class *
PlaybackCreateClass(void)
{
    Class *cl;

    cl = MakeClass(PLAYBACKCLASS, GADGETCLASS, NULL,
        (ULONG)sizeof(struct PlaybackData), 0);
    if (cl != NULL) {
        cl->cl_Dispatcher.h_Entry = (ULONG (*)())PlaybackDispatcher;
        AddClass(cl);
    }
    return cl;
}

/* Returns FALSE (class left registered) while objects still exist. */
BOOL
PlaybackDeleteClass(Class *cl)
{
    if (cl != NULL) {
        RemoveClass(cl);
        if (!FreeClass(cl)) {
            AddClass(cl);
            return FALSE;
        }
    }
    return TRUE;
}
