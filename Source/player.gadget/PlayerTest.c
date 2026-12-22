/*
 * PlayerTest.c - end-to-end test harness for player.gadget +
 *                playback.gadget.
 *
 * Stands up an Intuition window with two BOOPSI gadgets:
 *
 *   - player.gadget   : video viewport. Movie path comes from argv[1].
 *                       Renders into a friend BitMap behind the scenes
 *                       so the host never touches graphics.library.
 *
 *   - playback.gadget : transport buttons + interactive scrubber +
 *                       volume slider + mute toggle. PB_Player gives
 *                       it the player command target, while BOOPSI
 *                       modelclass/icclass objects mirror PLAYER_*
 *                       state into PB_* attributes and deliver
 *                       PB_Action back to the app through
 *                       IDCMP_IDCMPUPDATE.
 *
 * Because this binary is a test harness, the build does NOT need a
 * separate DEBUG configuration: every step prints a trace line via
 * the local D() macro (AmigaDOS Printf + Flush(Output()), so output
 * appears on the console even if a later step blocks or crashes).
 * Compare against
 * the heavyweight FastForward/Source/play/play.c, which has ~250
 * lines of tape-deck plumbing, scrub maths and explicit
 * SetGadgetAttrs() bookkeeping that the playback.gadget hides.
 *
 * Compiler attributes come from the NDK 3.2R4 clib/compiler-specific.h
 * (__ASM__, __REG__, __SAVE_DS__) so the source compiles unchanged
 * under SAS/C, vbcc, StormC and the AmigaOS GCC port; the legacy
 * Bernardo Innocenti CompilerSpecific.h is no longer required here.
 *
 * Usage:
 *     PlayerTest <path-to-media-file>
 */

#define INTUI_V36_NAMES_ONLY
#define __USE_SYSBASE

#include <exec/types.h>
#include <exec/execbase.h>
#include <dos/dos.h>

#include <intuition/intuition.h>
#include <intuition/intuitionbase.h>
#include <intuition/screens.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <intuition/icclass.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>

#include <clib/compiler-specific.h>

#include <libraries/fastforward.h>
#include <proto/fastforward.h>

#include "PlayerGClass.h"
#include "PlaybackGClass.h"

#define WANTEDLIBVER  39L
/*
 * Default height in pixels reserved at the bottom of the host window
 * for the playback.gadget. 22 leaves room for vertically-centred
 * 18x18 square transport buttons (PB_BUTTON_W_MIN..MAX in playback.h)
 * with 2px breathing room top and bottom. Smaller values still work -
 * the gadget clamps the button size to its own minimum - but visually
 * 22 is the sweet spot for the Topaz 8 default font.
 */
#define DEMO_CTRL_H   22

/* ------------------------------------------------------------------ */
/* Debug helper. Use AmigaDOS console I/O directly rather than libc   */
/* stdio: this test harness already depends on dos.library via the    */
/* process environment, and the DOS handle is exactly what we need    */
/* to see progress in the launching Shell. Flush(Output()) after      */
/* each line keeps the trace visible right up to the point of failure.*/
/* Tag every line with [PD] so mixed output is easy to identify.      */
/* ------------------------------------------------------------------ */
#define D(fmt)              do { Printf((STRPTR)"[PD] " fmt "\n");                    Flush(Output()); } while (0)
#define D1(fmt, a)          do { Printf((STRPTR)"[PD] " fmt "\n", (a));               Flush(Output()); } while (0)
#define D2(fmt, a, b)       do { Printf((STRPTR)"[PD] " fmt "\n", (a), (b));          Flush(Output()); } while (0)
#define D3(fmt, a, b, c)    do { Printf((STRPTR)"[PD] " fmt "\n", (a), (b), (c));     Flush(Output()); } while (0)
#define D4(fmt, a, b, c, d) do { Printf((STRPTR)"[PD] " fmt "\n", (a), (b), (c), (d)); Flush(Output()); } while (0)

static UBYTE versiontag[] = "$VER: PlayerTest 1.1 (1.6.26) player.gadget + playback.gadget demo";
static UBYTE windowtitle[] = "Test player.gadget + playback.gadget";
/*
 * SysBase and DOSBase are provided by the SAS/C C-runtime startup
 * (LIB:c.o) before main() runs - it reads SysBase from address 4 and
 * Opens dos.library so argv parsing works. We just declare them
 * extern here through <proto/exec.h> and <proto/dos.h>; defining
 * either symbol locally would produce a duplicate-definition error
 * at link time and break the C runtime's own bookkeeping. The other
 * library bases below are app-owned and opened/closed in this file,
 * mirroring the convention used by play.c and TestFastForward.c.
 */
struct IntuitionBase        *IntuitionBase;
/*
 * graphics.library v39 is needed for the EraseRect() call inside
 * RelayoutGadgets(). The demo otherwise reaches graphics only
 * transitively through Intuition's gadget refresh path (the gadgets
 * themselves carry their own GfxBase inside player.gadget). Declaring
 * the symbol here as a process-owned base means SAS/C's <pragmas> will
 * route the LVO call through it without complaint.
 */
struct GfxBase              *GfxBase;
/*
 * fastforward.library is also opened by player.gadget's _UserLibInit
 * once the class library is first loaded. That open returns the same
 * FastForwardBase pointer as ours (Exec ref-counts library opens),
 * so both references coexist safely. The host application is the
 * only safe place to call SetFFLogLevel(): it captures the calling
 * task's Output() BPTR, and the host task is the one whose stdout
 * the user can actually see. Doing it from inside _UserLibInit would
 * capture whichever task happened to first OpenLibrary() the class
 * - often the host but not guaranteed - so we route the diagnostic
 * call through the host explicitly here.
 */
struct Library              *FastForwardBase;
static struct ClassLibrary  *PlayerGadgetBase;

/*
 * BOOPSI interconnection maps. The player publishes PLAYER_* updates
 * into a modelclass; this icclass map adapts those attributes to the
 * playback.gadget's PB_* mirror attributes. The playback gadget sends
 * PB_Action updates to a second modelclass whose ICA_TARGET is the
 * window IDCMP port, so the application is notified in process context
 * without polling every gadget field manually.
 */
static struct TagItem PlayerToPlaybackMap[] = {
    { PLAYER_State,    PB_State    },
    { PLAYER_Position, PB_Position },
    { PLAYER_Duration, PB_Duration },
    { PLAYER_Volume,   PB_Volume   },
    { PLAYER_Mute,     PB_Mute     },
    { TAG_DONE,        0           }
};

static struct ClassLibrary *OpenPlayerClass(STRPTR name, ULONG version);
static const char *IdcmpClassName(ULONG class);
static ULONG TagListHasTag(APTR tagList, ULONG tag);
static void ConsumePlaybackAction(struct Window *win, struct Gadget *ctrls);

/* ------------------------------------------------------------------ */
/* Open the class library exclusively from LIBS:gadgets/. This is the */
/* documented install location for BOOPSI class libraries on OS 3.x;  */
/* tapedeck.gadget's own test program uses the same path:             */
/*                                                                     */
/*   OpenLibrary("gadgets/tapedeck.gadget", 39)                       */
/*                                                                     */
/* We deliberately do NOT try the bare class name first: doing so can */
/* pick up a stale or partially-built copy from the current directory */
/* or LIBS: root, and if that file's LibInit hangs or crashes we lose */
/* the whole process with no error path to report through. By opening */
/* exactly the canonical path we either succeed with a known-good     */
/* installed copy, or fail fast with a clear diagnostic.              */
/*                                                                     */
/* The version argument is normally 0 (==any) so the demo works with  */
/* both unreleased and bumped builds.                                 */
/* ------------------------------------------------------------------ */
static struct ClassLibrary *
OpenPlayerClass(STRPTR name, ULONG version)
{
    static const char    prefix[] = "Gadgets/";
    struct ClassLibrary *classbase;
    TEXT                 buf[256];
    LONG                 i;
    STRPTR               n;

    for (i = 0; (buf[i] = prefix[i]) != 0; i++) {
        /* copy "gadgets/" prefix into local buffer */;
    }
    for (n = name; (buf[i] = *n) != 0; i++, n++) {
        /* append the class name */;
    }
    buf[i] = '\0';

    D2("OpenLibrary(\"%s\", %ld)", buf, (long)version);
    classbase = (struct ClassLibrary *)OpenLibrary((STRPTR)buf, version);
    if (classbase == NULL) {
        D1("  FAILED to open \"%s\" - is LIBS:Gadgets/ "
           "populated and the file recognised by Exec?", buf);
        return NULL;
    }
    D1("  -> opened at $%08lx", (unsigned long)classbase);

    /*
     * Sanity-check the embedded BOOPSI class pointer. _UserLibInit in
     * the class library must have stored the result of MakeClass() in
     * cl_Class; without that, NewObject() would walk a NULL dispatcher
     * and crash. We refuse to proceed unless the value is non-NULL.
     */
    if (classbase->cl_Class == NULL) {
        D1("  FAILED: cl_Class is NULL at $%08lx - LibInit registered "
           "the library but did not register the BOOPSI class. "
           "Refusing to proceed.", (unsigned long)classbase);
        CloseLibrary((struct Library *)classbase);
        return NULL;
    }
    D1("  cl_Class=$%08lx (BOOPSI class registered)",
        (unsigned long)classbase->cl_Class);

    return classbase;
}

/* ------------------------------------------------------------------ */
/* Human-readable IDCMP class for the trace output. Keep this in the */
/* same order as <intuition/intuition.h> so a new IDCMP can be       */
/* added by appending one line.                                       */
/* ------------------------------------------------------------------ */
static const char *
IdcmpClassName(ULONG class)
{
    switch (class) {
    case IDCMP_CLOSEWINDOW: return "CLOSEWINDOW";
    case IDCMP_GADGETUP:    return "GADGETUP";
    case IDCMP_GADGETDOWN:  return "GADGETDOWN";
    case IDCMP_MOUSEMOVE:   return "MOUSEMOVE";
    case IDCMP_INTUITICKS:  return "INTUITICKS";
    case IDCMP_NEWSIZE:     return "NEWSIZE";
    case IDCMP_REFRESHWINDOW: return "REFRESHWINDOW";
    case IDCMP_IDCMPUPDATE: return "IDCMPUPDATE";
    default:                return "?";
    }
}

static ULONG
TagListHasTag(APTR tagList, ULONG tag)
{
    struct TagItem *t;

    if (tagList == NULL) {
        return 0;
    }
    t = (struct TagItem *)tagList;
    while (t->ti_Tag != TAG_DONE) {
        if (t->ti_Tag == tag) {
            return 1;
        }
        t++;
    }
    return 0;
}

static void
ConsumePlaybackAction(struct Window *win, struct Gadget *ctrls)
{
    ULONG actionAttr;

    if (win == NULL || ctrls == NULL) {
        return;
    }
    actionAttr = 0;
    GetAttr(PB_Action, (Object *)ctrls, &actionAttr);
    if (actionAttr != 0) {
        D1("  playback action PBM=$%08lx", (unsigned long)actionAttr);
        DoMethod((Object *)ctrls, actionAttr);
        SetGadgetAttrs(ctrls, win, NULL,
            PB_Action, 0UL,
            TAG_DONE);
    }
}

/* ------------------------------------------------------------------ */
/* Relayout helper. Called from the IDCMP_NEWSIZE handler once the   */
/* user has finished dragging the window's size gadget. The demo's   */
/* gadgets carry absolute coordinates (no GFLG_RELRIGHT etc.) so we  */
/* must reposition both of them by hand on each resize: the player  */
/* viewport fills the inner area minus a controls strip at bottom,  */
/* and the controls strip is anchored to the new window bottom.     */
/*                                                                  */
/* SetGadgetAttrs(gad, win, NULL, ...) is the OS 3.x-and-later      */
/* canonical entry point for in-place attribute changes: it pushes  */
/* the new GA_Top / GA_Width / GA_Height through OM_SET and asks   */
/* Intuition to refresh the gadget on the host's behalf. Importantly */
/* this runs in the host's process context, so any work our OM_SET  */
/* path might do (OpenFFMovieA on a fresh PLAYER_Path) is safe       */
/* here - unlike GM_LAYOUT which can be called from input.device     */
/* during the resize drag itself.                                   */
/* ------------------------------------------------------------------ */
static void
RelayoutGadgets(struct Window *win, struct Gadget *player,
    struct Gadget *ctrls)
{
    LONG innerW;
    LONG innerH;
    LONG playerLeft;
    LONG playerTop;
    LONG playerW;
    LONG playerH;
    LONG ctrlsTop;
    LONG ctrlsH;
    ULONG stripHint;

    if (win == NULL || player == NULL || ctrls == NULL) {
        return;
    }

    /*
     * Ask the playback gadget what strip height it would like for the
     * current screen font (PB_StripHeight is a get-only attribute we
     * added in playback.gadget). This auto-sizes the strip on screens
     * using larger system fonts; if the gadget hasn't seen a layout
     * yet it falls back to DEMO_CTRL_H so the very first relayout has
     * a sensible value before GM_LAYOUT runs.
     */
    stripHint = 0;
    GetAttr(PB_StripHeight, (Object *)ctrls, &stripHint);
    ctrlsH = (stripHint > 0) ? (LONG)stripHint : (LONG)DEMO_CTRL_H;
    if (ctrlsH < (LONG)DEMO_CTRL_H) {
        ctrlsH = (LONG)DEMO_CTRL_H;
    }

    /*
     * FastForward's video sink writes decoded frames at
     * (Window->BorderLeft, Window->BorderTop) - the host-window inner
     * top-left, exactly where play.c places its video. We anchor the
     * player gadget rect to that same point so the gadget viewport and
     * the engine pixels coincide visually. Controls strip is anchored
     * to the bottom of the inner client rectangle.
     */
    innerW = (LONG)win->Width  - (LONG)win->BorderLeft
             - (LONG)win->BorderRight;
    innerH = (LONG)win->Height - (LONG)win->BorderTop
             - (LONG)win->BorderBottom;
    if (innerW < 64) {
        innerW = 64;
    }
    if (innerH < ctrlsH + 36) {
        innerH = ctrlsH + 36;
    }

    playerLeft = (LONG)win->BorderLeft;
    playerTop  = (LONG)win->BorderTop;
    playerW    = innerW;
    playerH    = innerH - ctrlsH - 4;
    if (playerH < 32) {
        playerH = 32;
    }
    ctrlsTop   = playerTop + playerH + 4;

    D4("relayout: inner=%ldx%ld playerH=%ld ctrlsTop=%ld",
        (long)innerW, (long)innerH, (long)playerH, (long)ctrlsTop);

    /*
     * Clear the inner client rectangle before refreshing. Without this
     * any leftover render from the previous (larger) gadget rects will
     * persist beyond the new gadget boundaries and look like stale
     * artifacts. EraseRect honours the window's layer clipping.
     */
    EraseRect(win->RPort,
        (LONG)win->BorderLeft,
        (LONG)win->BorderTop,
        (LONG)win->Width  - (LONG)win->BorderRight  - 1,
        (LONG)win->Height - (LONG)win->BorderBottom - 1);

    SetGadgetAttrs(player, win, NULL,
        GA_Left,   playerLeft,
        GA_Top,    playerTop,
        GA_Width,  playerW,
        GA_Height, playerH,
        TAG_DONE);
    SetGadgetAttrs(ctrls, win, NULL,
        GA_Left,   playerLeft,
        GA_Top,    ctrlsTop,
        GA_Width,  playerW,
        GA_Height, ctrlsH,
        TAG_DONE);

    RefreshGList(player, win, NULL, 2);
}

int
main(int argc, char **argv)
{
    struct Window *win;
    struct Gadget *player;
    struct Gadget *ctrls;
    struct Screen *scr;
    Object        *stateModel;
    Object        *playerToPlayback;
    Object        *actionModel;
    STRPTR         path;
    ULONG          playerSig;
    ULONG          winSig;
    ULONG          sigs;
    BOOL           going;
    LONG           retval;
    LONG           winW;
    LONG           winH;
    LONG           playerH;
    ULONG          tickCount;
    ULONG          movieAttr;
    ULONG          readyAttr;
    ULONG          stateAttr;

    /*
     * SysBase / DOSBase are valid the moment we enter main() because
     * LIB:c.o (the SAS/C startup) has already run. We can therefore
     * Printf() straight away, before any of our own library opens.
     */
    IntuitionBase    = NULL;
    GfxBase          = NULL;
    FastForwardBase  = NULL;
    PlayerGadgetBase = NULL;
    stateModel       = NULL;
    playerToPlayback = NULL;
    actionModel      = NULL;
    retval           = RETURN_FAIL;
    going            = TRUE;
    tickCount        = 0;
    movieAttr        = 0;
    readyAttr        = 0;
    stateAttr        = 0;

    D("--- PlayerTest starting ---");
    D2("argc=%ld, SysBase=$%08lx", (long)argc, (unsigned long)SysBase);
    D1("DOSBase=$%08lx (provided by SAS/C startup)", (unsigned long)DOSBase);

    if (argc < 2) {
        D("Usage: PlayerTest <path-to-media-file>");
        goto done;
    }
    path = (STRPTR)argv[1];
    D1("media path: %s", (char *)path);

    D("OpenLibrary(\"intuition.library\", 39)");
    IntuitionBase = (struct IntuitionBase *)
        OpenLibrary("intuition.library", WANTEDLIBVER);
    if (IntuitionBase == NULL) {
        D("  failed to open intuition.library v39");
        goto done;
    }
    D1("  IntuitionBase=$%08lx", (unsigned long)IntuitionBase);

    /*
     * graphics.library is needed for the EraseRect() in the
     * RelayoutGadgets() helper. Open it before any gadget work so the
     * resize path can erase stale render without conditional checks.
     */
    D("OpenLibrary(\"graphics.library\", 39)");
    GfxBase = (struct GfxBase *)
        OpenLibrary("graphics.library", WANTEDLIBVER);
    if (GfxBase == NULL) {
        D("  failed to open graphics.library v39");
        goto close_intuition;
    }
    D1("  GfxBase=$%08lx", (unsigned long)GfxBase);

    /*
     * Open fastforward.library BEFORE the gadget so SetFFLogLevel()
     * captures our (the host's) Output() BPTR. Once captured, every
     * Process the engine spawns - audio.sink, planar.sink, the demuxer
     * and codec Processes the pipeline graph creates - inherits the
     * cached BPTR via fb_Host.fh_LogOutput, so their FPrintf() output
     * arrives on the same Shell where this test harness is running.
     * Without this the engine's diagnostic traces go to NIL: and the
     * only feedback about a failing render path is the visible
     * symptom (no video). Mirrors play.c's DEBUG/S codepath.
     *
     * The version constant matches play.c and TestFastForward.c:
     * FF_API_VERSION is the public API version any consumer of
     * fastforward.library should ask for.
     */
    D("OpenLibrary(\"fastforward.library\", FF_API_VERSION)");
    FastForwardBase = OpenLibrary(FASTFORWARDNAME, FF_API_VERSION);
    if (FastForwardBase == NULL) {
        D("  failed to open fastforward.library - continuing without "
          "engine diagnostics (the gadget will still try to load it)");
    } else {
        D1("  FastForwardBase=$%08lx", (unsigned long)FastForwardBase);
        SetFFLogLevel(FFLOG_DEBUG);
        D("  SetFFLogLevel(FFLOG_DEBUG) - engine traces will appear "
          "on this shell");
    }

    D("Opening player.gadget class library");
    PlayerGadgetBase = OpenPlayerClass(PLAYERCLASS, 0);
    if (PlayerGadgetBase == NULL) {
        D("  failed to open player.gadget");
        goto close_fastforward;
    }
    D1("  PlayerGadgetBase=$%08lx", (unsigned long)PlayerGadgetBase);

    D("LockPubScreen(NULL)");
    scr = LockPubScreen(NULL);
    if (scr == NULL) {
        D("  failed to lock the default public screen");
        goto close_class;
    }
    D3("  scr=$%08lx \"%s\" depth=%ld",
        (unsigned long)scr,
        scr->Title ? (char *)scr->Title : "(no title)",
        (long)scr->BitMap.Depth);

    /*
     * Two-gadget layout: player on top, controls strip along the
     * bottom. Window has a SizeGadget so the user can resize at
     * runtime; on IDCMP_NEWSIZE we push the new geometry into both
     * gadgets via SetGadgetAttrs() and the gadgets' own GM_LAYOUT
     * recomputes everything.
     */
    winW    = 360;
    winH    = 280;
    playerH = winH - DEMO_CTRL_H - 30;
    D3("layout: winW=%ld winH=%ld playerH=%ld",
        (long)winW, (long)winH, (long)playerH);

    /*
     * BOOPSI interconnection graph:
     *
     *   player.gadget --ICA_TARGET--> stateModel
     *   stateModel --OM_ADDMEMBER--> icclass mapper
     *   mapper --ICA_MAP--> PLAYER_* -> PB_* --ICA_TARGET--> playback.gadget
     *
     *   playback.gadget --ICA_TARGET--> actionModel
     *   actionModel --ICA_TARGET ICTARGET_IDCMP--> this window's IDCMP port
     *
     * This follows the examples7/boopsi.txt modelclass/icclass pattern:
     * object-to-object state propagation is handled by BOOPSI, while the
     * application only consumes final or rate-limited PB_Action updates
     * and dispatches the corresponding PBM_* method in process context.
     */
    D("NewObject(\"modelclass\", ...) for player state");
    stateModel = NewObject(NULL, (STRPTR)"modelclass", TAG_DONE);
    if (stateModel == NULL) {
        D("  failed to create player state modelclass");
        goto unlock_screen;
    }
    D1("  stateModel=$%08lx", (unsigned long)stateModel);

    D("NewObject(\"modelclass\", ...) for playback actions");
    actionModel = NewObject(NULL, (STRPTR)"modelclass",
        ICA_TARGET, (ULONG)ICTARGET_IDCMP,
        TAG_DONE);
    if (actionModel == NULL) {
        D("  failed to create playback action modelclass");
        goto dispose_state_model;
    }
    D1("  actionModel=$%08lx", (unsigned long)actionModel);

    /*
     * The FastForward video sink renders decoded frames at
     * (Window->BorderLeft, Window->BorderTop) inside the host
     * window. The exact GA_Top/GA_Left for the player gadget here
     * is therefore mostly cosmetic: the gadget rect defines a
     * "viewport placeholder" the host can lay other widgets
     * around, but it does not actually constrain where the video
     * pixels land. We line it up with the window's inner top-left
     * so the placeholder visually sits where the video will appear.
     */
    D("NewObject(PLAYERCLASS, ...)");
    player = (struct Gadget *)NewObject(NULL, PLAYERCLASS,
        GA_Left,             0,
        GA_Top,              0,
        GA_Width,            winW - 20,
        GA_Height,           playerH,
        GA_RelVerify,        TRUE,
        ICA_TARGET,          (ULONG)stateModel,
        PLAYER_Path,         (ULONG)path,
        PLAYER_AutoPlay,     FALSE,
        PLAYER_FitMode,      PLFM_LETTERBOX,
        PLAYER_Background,   0,
        PLAYER_SyncToBeam,   FALSE,
        TAG_DONE);
    if (player == NULL) {
        D("  player gadget creation failed (movie open / FF library?)");
        goto dispose_action_model;
    }
    D1("  player=$%08lx", (unsigned long)player);

    D("NewObject(PLAYBACKCLASS, ...) and link via PB_Player");
    ctrls = (struct Gadget *)NewObject(NULL, PLAYBACKCLASS,
        GA_Left,         10,
        GA_Top,          30 + playerH + 4,
        GA_Width,        winW - 20,
        GA_Height,       DEMO_CTRL_H,
        GA_RelVerify,    TRUE,
        GA_Immediate,    TRUE,
        GA_FollowMouse,  TRUE,
        ICA_TARGET,      (ULONG)actionModel,
        PB_Player,       (ULONG)player,
        PB_ShowScrub,    TRUE,
        PB_ShowTime,     TRUE,
        PB_ShowVolume,   TRUE,
        PB_ShowMute,     TRUE,
        PB_TimeScale,    1000UL,  /* player.gadget positions are ms */
        TAG_DONE);
    if (ctrls == NULL) {
        D("  playback gadget creation failed");
        goto dispose_player;
    }
    D1("  ctrls=$%08lx", (unsigned long)ctrls);

    D("NewObject(\"icclass\", ...) PLAYER_* -> PB_*");
    playerToPlayback = NewObject(NULL, (STRPTR)"icclass",
        ICA_TARGET, (ULONG)ctrls,
        ICA_MAP,    (ULONG)PlayerToPlaybackMap,
        TAG_DONE);
    if (playerToPlayback == NULL) {
        D("  failed to create player-to-playback icclass");
        goto dispose_ctrls;
    }
    D1("  playerToPlayback=$%08lx", (unsigned long)playerToPlayback);
    DoMethod(stateModel, OM_ADDMEMBER, playerToPlayback);
    D("  OM_ADDMEMBER(stateModel, playerToPlayback)");

    player->NextGadget = ctrls;
    D("Linked player->NextGadget = ctrls");

    D("OpenWindowTags(...) on locked pubscreen");
    win = OpenWindowTags(NULL,
        WA_Left,              50,
        WA_Top,               50,
        WA_Width,             winW,
        WA_Height,            winH,
        WA_MinWidth,          240,
        WA_MinHeight,         160,
        WA_MaxWidth,          1024,
        WA_MaxHeight,         768,
        WA_DragBar,           TRUE,
        WA_DepthGadget,       TRUE,
        WA_CloseGadget,       TRUE,
        WA_SizeGadget,        TRUE,
        /* Put the size gadget on the bottom border instead of the
         * right border.  This gives the window a thin (non-sizing)
         * right edge and a full-height sizing bottom edge, which
         * looks nicer next to a video viewport that wants every
         * pixel of horizontal real-estate.  RelayoutGadgets()
         * already derives the inner region from Window->BorderLeft
         * / BorderRight / BorderTop / BorderBottom, so the player
         * and control strip automatically adapt to the new
         * border thicknesses without any further changes. */
        WA_SizeBRight,        FALSE,
        WA_SizeBBottom,       TRUE,
        WA_AutoAdjust,        TRUE,
        WA_PubScreen,         (ULONG)scr,
        WA_PubScreenFallBack, TRUE,
        WA_IDCMP,             IDCMP_CLOSEWINDOW
                              | IDCMP_GADGETUP
                              | IDCMP_GADGETDOWN
                              | IDCMP_MOUSEMOVE
                              | IDCMP_INTUITICKS
                              | IDCMP_NEWSIZE
                              | IDCMP_REFRESHWINDOW
                              | IDCMP_IDCMPUPDATE,
        WA_Title,             (ULONG)windowtitle,
        TAG_DONE);
    if (win == NULL) {
        D("  OpenWindowTags failed");
        goto dispose_player_to_playback;
    }
    D1("  win=$%08lx", (unsigned long)win);

    D("AddGList(win, player, ~0, 2, NULL) + initial relayout");
    AddGList(win, player, (UWORD)~0, 2, NULL);
    /*
     * The gadgets are created before the window exists, so their first
     * GA_Top/GA_Height values are only coarse guesses. Recompute them
     * now that real border sizes are known; otherwise the playback strip
     * can sit partly in the bottom border and never receive clean hits.
     */
    RelayoutGadgets(win, player, ctrls);

    /*
     * Prime the player once before entering Wait(). OpenFFMovieA() may
     * have queued FFEV_FORMAT immediately; draining it here gives the
     * viewport a chance to show the first decoded frame and lets the
     * playback gadget pull duration/state before the user clicks Play.
     */
    D("Prime player events + playback state before event loop");
    {
        struct plmHandleEvents phe;
        struct pbmRefresh pbr;

        phe.MethodID = PLAYERM_HandleEvents;
        phe.plm_GInfo = NULL;
        pbr.MethodID = PBM_Refresh;
        pbr.pbm_GInfo = NULL;

        D("  PLAYERM_HandleEvents");
        DoMethodA((Object *)player, (Msg)&phe);
        D("  PBM_Refresh");
        DoMethodA((Object *)ctrls, (Msg)&pbr);
    }
    RefreshGList(player, win, NULL, 2);
    GetAttr(PLAYER_Movie, (Object *)player, &movieAttr);
    GetAttr(PLAYER_ReadyToPlay, (Object *)player, &readyAttr);
    GetAttr(PLAYER_State, (Object *)player, &stateAttr);
    D3("post-prime: movie=$%08lx ready=%ld state=%ld",
        (unsigned long)movieAttr, (long)readyAttr, (long)stateAttr);

    winSig = 1UL << win->UserPort->mp_SigBit;
    D1("winSig mask = $%08lx", (unsigned long)winSig);

    D("Entering main event loop. CTRL-C or window close to exit.");
    while (going) {
        playerSig = 0;
        GetAttr(PLAYER_SignalMask, (Object *)player, &playerSig);
        sigs = Wait(winSig | playerSig | SIGBREAKF_CTRL_C);

        if (sigs & SIGBREAKF_CTRL_C) {
            D("CTRL-C received - shutting down");
            going = FALSE;
        }

        if ((sigs & playerSig) != 0 && playerSig != 0) {
            /*
             * Drain engine events, which in turn pushes
             * Position/State to the controls strip via the PB_*
             * notify path baked into the player class. The host
             * never has to thread state between the gadgets.
             */
            D1("player signal $%08lx - draining FF events",
                (unsigned long)(sigs & playerSig));
            {
                struct plmHandleEvents phe;

                phe.MethodID = PLAYERM_HandleEvents;
                phe.plm_GInfo = NULL;
                DoMethodA((Object *)player, (Msg)&phe);
            }
        }

        if (sigs & winSig) {
            struct IntuiMessage *msg;
            ULONG  iclass;
            UWORD  code;
            APTR   iaddr;

            while ((msg = (struct IntuiMessage *)
                    GetMsg(win->UserPort)) != NULL) {
                iclass = msg->Class;
                code   = msg->Code;
                iaddr  = msg->IAddress;

                switch (iclass) {
                case IDCMP_CLOSEWINDOW:
                    D("IDCMP_CLOSEWINDOW");
                    going = FALSE;
                    break;
                case IDCMP_GADGETUP:
                case IDCMP_GADGETDOWN:
                    /*
                     * playback.gadget only does hit-testing and visual
                     * button feedback inside GM_HANDLEINPUT. It stores
                     * PB_Action and lets the host consume it here in
                     * process context, so FastForward playback is never
                     * started from input.device.
                     */
                    /*
                     * Note: AmigaDOS Printf treats %u as a UWORD by
                     * default, so the next varargs slot reads from a
                     * misaligned offset. Use %lu with a ULONG cast to
                     * keep iaddr correct on 68k.
                     */
                    D3("IDCMP_%s code=%lu iaddr=$%08lx",
                        (char *)IdcmpClassName(iclass),
                        (unsigned long)code,
                        (unsigned long)iaddr);
                    if (iclass == IDCMP_GADGETUP && iaddr == (APTR)ctrls) {
                        ConsumePlaybackAction(win, ctrls);
                    }
                    break;
                case IDCMP_IDCMPUPDATE:
                    /*
                     * playback.gadget publishes PB_Action with
                     * NotifyAttrs(); actionModel has ICTARGET_IDCMP,
                     * so Intuition delivers the update here. We still
                     * read PB_Action back from the gadget before
                     * dispatching: the IDCMP tag list tells us what
                     * changed, while the gadget remains the owner of
                     * the current action value.
                     */
                    if (TagListHasTag(iaddr, PB_Action)) {
                        ConsumePlaybackAction(win, ctrls);
                    }
                    break;
                case IDCMP_MOUSEMOVE:
                    /*
                     * IDCMP_MOUSEMOVE is required in the WA_IDCMP
                     * mask so the controls gadget's GA_FollowMouse
                     * scrub-drag works, but the messages otherwise
                     * arrive at high frequency whenever the mouse
                     * crosses the window - and especially while the
                     * user is dragging the size gadget. Print nothing
                     * here: a single Printf() per mouse pixel would
                     * stall the user task with serial console I/O
                     * and make the app appear to lock up. The
                     * controls gadget has already seen the move via
                     * its own GM_HANDLEINPUT, so the host has nothing
                     * to do at this level.
                     */
                    break;
                case IDCMP_INTUITICKS:
                    tickCount++;
                    if ((tickCount & 0x07) == 0) {
                        /*
                         * INTUITICKS arrive ~10 Hz; printing one
                         * line every 8 ticks (~0.8 s) is plenty
                         * for a console trace without drowning
                         * the engine signal traffic.
                         */
                        D1("INTUITICKS tick #%lu - PBM_Refresh",
                            (unsigned long)tickCount);
                    }
                    /*
                     * Drain any pending PB_Action FIRST. While the
                     * user is live-scrubbing, the playback gadget
                     * stamps pb_Action = PBM_SeekTo on every mouse
                     * motion; consuming it here on each tick gives
                     * a ~10 Hz live-seek rate that is responsive
                     * without flooding the engine. The IDCMP_GADGETUP
                     * branch handles the final release event the
                     * same way. After dispatch we explicitly clear
                     * the action so the next tick does not re-seek
                     * if the user stopped moving.
                     */
                    ConsumePlaybackAction(win, ctrls);
                    {
                        struct pbmRefresh pbr;

                        pbr.MethodID = PBM_Refresh;
                        pbr.pbm_GInfo = NULL;
                        DoMethodA((Object *)ctrls, (Msg)&pbr);
                    }
                    /*
                     * PBM_Refresh only re-polls the player state into
                     * the playback gadget's mirror. We still have to
                     * ask Intuition to actually repaint the gadget so
                     * the user sees the updated scrubber knob / time
                     * read-out / mute glyph. RefreshGList dispatches
                     * GM_RENDER with a properly clipped rastport
                     * (which is what playback.gadget needs anyway),
                     * so the live scrub knob, play/pause icon flip
                     * and mute state updates all show up on each
                     * tick rather than only on the next mouse event.
                     */
                    RefreshGList(ctrls, win, NULL, 1);
                    break;
                case IDCMP_NEWSIZE:
                    /*
                     * User released the size gadget. win->Width and
                     * win->Height have already been updated by
                     * Intuition before this message landed in our
                     * port, so we can read them directly.
                     */
                    D2("IDCMP_NEWSIZE win=%ldx%ld",
                        (long)win->Width, (long)win->Height);
                    RelayoutGadgets(win, player, ctrls);
                    break;
                case IDCMP_REFRESHWINDOW:
                    /*
                     * Smart Refresh window: Intuition has restored
                     * the obscured portions of the window. We bracket
                     * the refresh with BeginRefresh / EndRefresh so
                     * the layer's damage list is properly walked and
                     * RefreshGList redraws the gadgets in-place.
                     */
                    D("IDCMP_REFRESHWINDOW");
                    BeginRefresh(win);
                    RefreshGList(player, win, NULL, 2);
                    EndRefresh(win, TRUE);
                    break;
                default:
                    D2("IDCMP unhandled class=$%08lx (%s)",
                        (unsigned long)iclass,
                        (char *)IdcmpClassName(iclass));
                    break;
                }
                ReplyMsg((struct Message *)msg);
            }
        }
    }

    /*
     * Shut the engine down while the window, GadgetInfo and RastPort are
     * still valid. If the movie is autoplaying, letting CloseWindow()
     * happen first leaves the decoder/event path with stale render
     * pointers and can corrupt the gadget list during disposal.
     */
    D("Stop player before window teardown");
    DoMethod((Object *)player, PLAYERM_Stop);
    {
        struct plmHandleEvents phe;

        phe.MethodID = PLAYERM_HandleEvents;
        phe.plm_GInfo = NULL;
        DoMethodA((Object *)player, (Msg)&phe);
    }

    D("Detach BOOPSI interconnection graph");
    if (stateModel != NULL && playerToPlayback != NULL) {
        DoMethod(stateModel, OM_REMMEMBER, playerToPlayback);
    }
    SetAttrs((Object *)player, ICA_TARGET, 0UL, TAG_DONE);
    SetAttrs((Object *)ctrls, ICA_TARGET, 0UL, TAG_DONE);
    SetAttrs((Object *)ctrls, PB_Player, 0UL, TAG_DONE);

    D("RemoveGList before disposing gadgets");
    RemoveGList(win, player, 2);
    player->NextGadget = NULL;

    if (ctrls != NULL) {
        D1("DisposeObject(ctrls=$%08lx)", (unsigned long)ctrls);
        DisposeObject((Object *)ctrls);
        ctrls = NULL;
    }
    if (player != NULL) {
        D1("DisposeObject(player=$%08lx)", (unsigned long)player);
        DisposeObject((Object *)player);
        player = NULL;
    }
    if (playerToPlayback != NULL) {
        D1("DisposeObject(playerToPlayback=$%08lx)",
            (unsigned long)playerToPlayback);
        DisposeObject(playerToPlayback);
        playerToPlayback = NULL;
    }
    if (actionModel != NULL) {
        D1("DisposeObject(actionModel=$%08lx)",
            (unsigned long)actionModel);
        DisposeObject(actionModel);
        actionModel = NULL;
    }
    if (stateModel != NULL) {
        D1("DisposeObject(stateModel=$%08lx)",
            (unsigned long)stateModel);
        DisposeObject(stateModel);
        stateModel = NULL;
    }

    D("CloseWindow");
    CloseWindow(win);
    win = NULL;
    retval = RETURN_OK;

dispose_player_to_playback:
    if (stateModel != NULL && playerToPlayback != NULL) {
        DoMethod(stateModel, OM_REMMEMBER, playerToPlayback);
    }
    if (playerToPlayback != NULL) {
        D1("DisposeObject(playerToPlayback=$%08lx)",
            (unsigned long)playerToPlayback);
        DisposeObject(playerToPlayback);
    }
dispose_ctrls:
    if (ctrls != NULL) {
        D1("DisposeObject(ctrls=$%08lx)", (unsigned long)ctrls);
        DisposeObject((Object *)ctrls);
    }
dispose_player:
    if (player != NULL) {
        D1("DisposeObject(player=$%08lx)", (unsigned long)player);
        DisposeObject((Object *)player);
    }
dispose_action_model:
    if (actionModel != NULL) {
        D1("DisposeObject(actionModel=$%08lx)",
            (unsigned long)actionModel);
        DisposeObject(actionModel);
    }
dispose_state_model:
    if (stateModel != NULL) {
        D1("DisposeObject(stateModel=$%08lx)",
            (unsigned long)stateModel);
        DisposeObject(stateModel);
    }
unlock_screen:
    if (scr != NULL) {
        D("UnlockPubScreen(NULL, scr)");
        UnlockPubScreen(NULL, scr);
    }
close_class:
    if (PlayerGadgetBase != NULL) {
        D1("CloseLibrary(PlayerGadgetBase=$%08lx)",
            (unsigned long)PlayerGadgetBase);
        CloseLibrary((struct Library *)PlayerGadgetBase);
    }
close_fastforward:
    if (FastForwardBase != NULL) {
        D1("CloseLibrary(FastForwardBase=$%08lx)",
            (unsigned long)FastForwardBase);
        CloseLibrary(FastForwardBase);
        FastForwardBase = NULL;
    }
    if (GfxBase != NULL) {
        D1("CloseLibrary(GfxBase=$%08lx)", (unsigned long)GfxBase);
        CloseLibrary((struct Library *)GfxBase);
    }
close_intuition:
    if (IntuitionBase != NULL) {
        D1("CloseLibrary(IntuitionBase=$%08lx)",
            (unsigned long)IntuitionBase);
        CloseLibrary((struct Library *)IntuitionBase);
    }

done:
    /*
     * DOSBase belongs to the C runtime - it will close it on return
     * from main(). Same for SysBase. We just emit the final trace
     * line and return; the SAS/C epilogue does the rest.
     */
    D1("--- PlayerTest exit, retval=%ld ---", (long)retval);
    return (int)retval;
}
