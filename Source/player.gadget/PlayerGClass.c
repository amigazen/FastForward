/*
 * PlayerGClass.c - player.gadget BOOPSI viewport for fastforward.library
 *
 * Design summary (matches FastForward/Source/play/play.c's pattern):
 *
 *   The gadget is a thin BOOPSI wrapper around a single FFMovie.
 *   OpenFFMovieA() is handed the host Window, RastPort and (window
 *   rastport) BitMap exactly the way play.c hands them, plus viewport
 *   tags derived from the gadget's GA_Left/Top/Width/Height. The
 *   engine's video sink owns the render target from there, allocates
 *   its own off-screen friend bitmap, decodes/composites on its
 *   decoder task, and blits frames straight onto the host rastport.
 *   The gadget itself never composites pixels - that turned out to
 *   race with the decoder task as soon as autoplay kicked in, which
 *   is what hung the demo.
 *
 *   What the gadget does still own:
 *     - lifecycle (Open/CloseFFMovie, last-error, path duplication)
 *     - transport methods (PLAYERM_Play/Pause/Stop/Toggle/Seek)
 *     - event drain (PLAYERM_HandleEvents -> PollFFMovieEvent loop)
 *     - notifications to a linked playback.gadget (PB_State, etc.)
 *     - optional AspectAuto window resize on first FFEV_FORMAT
 *     - background-fill in GM_RENDER while no frame is being decoded
 *
 *   Everything is exposed through PLAYER_* attributes in
 *   PlayerGClass.h so applications never have to call FastForward
 *   directly.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <exec/tasks.h>
#include <exec/nodes.h>
#include <exec/semaphores.h>
#include <dos/dosextens.h>
#include <utility/tagitem.h>

#include <string.h>
#include <graphics/gfx.h>
#include <graphics/gfxbase.h>
#include <graphics/clip.h>
#include <intuition/intuition.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <intuition/cghooks.h>
#include <intuition/icclass.h>

#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <proto/fastforward.h>

#include "PlayerGClass.h"
#include "PlaybackGClass.h"
#include "CompilerSpecific.h"
#include "BoopsiStubs.h"

#define WANTED_LIBVER 39

/* SAS/C implicit library base for fastforward.library pragmas */
struct Library *FastForwardBase = NULL;

/* Library identity (read by ClassLib.c via the ROMTag) */
const UBYTE LibName[] = "player.gadget";
const UBYTE LibVer[] = { '$', 'V', 'E', 'R', ':', ' ' };
const UBYTE LibId[] =
    "player.gadget 1.0 (1.6.26) FastForward viewport + controls\n";

/* Class registrar declared in PlaybackGClass.c */
extern Class *PlaybackCreateClass(void);
extern BOOL   PlaybackDeleteClass(Class *cl);

/* Library auto-init entry points - forward declared here so       */
/* _UserLibInit can call _UserLibCleanup on partial-init failure.  */
/*                                                                  */
/* _UserLibInit / _UserLibCleanup are plain C `__SAVE_DS__`         */
/* functions called from ClassLib.c's LibInit / LibExpunge: their    */
/* bodies do inline OpenLibrary() / CloseLibrary() calls which       */
/* clobber A6 with SysBase, so they MUST NOT also take an argument   */
/* in A6 (the SAS/C 6.58 optimiser tends to spill that wrong, which  */
/* is exactly what made OpenLibrary(\"player.gadget\") hang on the   */
/* PlayerDemo console). _GetEngine IS a real LVO and stays in the    */
/* A6 register convention - see ClassLib.c for the long form.        */
struct ClassLibrary * SAVEDS _UserLibInit(struct ClassLibrary *mybase);
struct ClassLibrary * SAVEDS _UserLibCleanup(struct ClassLibrary *mybase);
Class *HOOKCALL _GetEngine(
    REG(a6, struct ClassLibrary *mybase));

/* ------------------------------------------------------------------ */
/* Per-instance data                                                   */
/*                                                                      */
/* The gadget intentionally owns NO render-target bitmaps. It hands     */
/* the engine the host window's RastPort and BitMap exactly the way    */
/* play.c does, and lets fastforward.library's video sink decide how    */
/* to composite (RTG WritePixelArray8, AGA C2P, ...). Anything else    */
/* duplicates work the engine is already doing inside its own task     */
/* and tends to race with the decoder when bitmaps are swapped.        */
/* ------------------------------------------------------------------ */
struct PlayerData {
    struct Library    *pd_FFBase;
    struct FFMovie    *pd_Movie;
    /*
     * The gadget supports the full OpenFFMovieA() source matrix. Only
     * one of pd_Path / pd_URL / pd_FileHandle / pd_MemData / pd_IOCB
     * should be non-NULL at a time; PG_ApplyTag clears the others when
     * a new source is set so we never pass an ambiguous tag list to
     * the engine. pd_Path / pd_URL / pd_UserAgent / pd_ProxyServer are
     * gadget-owned copies of the caller's strings (FreeMem on dispose).
     */
    STRPTR             pd_Path;
    ULONG              pd_PathLen;
    STRPTR             pd_URL;
    ULONG              pd_URLLen;
    BPTR               pd_FileHandle;
    APTR               pd_MemData;
    ULONG              pd_MemSize;
    APTR               pd_IOCB;        /* FFIOCallbacks * */
    APTR               pd_IOUserData;
    ULONG              pd_Timeout;
    STRPTR             pd_UserAgent;
    ULONG              pd_UserAgentLen;
    STRPTR             pd_ProxyServer;
    ULONG              pd_ProxyServerLen;
    ULONG              pd_ProxyPort;
    struct Window     *pd_Window;
    struct Screen     *pd_Screen;
    UBYTE              pd_PendingOpen;
    UBYTE              pd_Mute;
    /*
     * Set while PG_NotifyPosition announces our own position. A
     * PLAYER_Position that comes back to us then is that announcement
     * echoed through an ICA target, not a seek request: acting on it
     * made one scrub seek twice (the first restart was torn down at
     * once by the second).
     */
    UBYTE              pd_InNotifyPos;
    UBYTE              pd_DataTypeMode;
    UBYTE              pd_AspectAuto;
    UBYTE              pd_AutoPlay;
    UBYTE              pd_Loop;
    UBYTE              pd_SyncToBeam;
    /*
     * One-shot init latch. Stops PG_GMLayout / PG_GMRender from
     * trying to call OpenFFMovieA more than once, and crucially
     * stops Intuition's resize path (input.device task, Forbid()
     * critical section) from re-entering the open and deadlocking.
     */
    UBYTE              pd_Initialized;
    ULONG              pd_VidWidth;
    ULONG              pd_VidHeight;
    ULONG              pd_FitMode;
    ULONG              pd_Background;
    ULONG              pd_Volume;
    ULONG              pd_AHIUnit;
    LONG               pd_PlayRate;
    LONG               pd_LastError;
    ULONG              pd_LastPosBroadcast;
    Object            *pd_Controls;
    /*
     * Task context. The engine (open, play, seek, set attrs, plugin
     * loading) may only be driven from the host task that created the
     * gadget: GM_HANDLEINPUT, GM_LAYOUT during a resize and the
     * notifications they cause run on input.device, which must not
     * wait, start processes or touch DOS. Calls arriving on any other
     * task record the request in pd_PendingCmds and Signal the host
     * on pd_WakeSig, which PLAYER_SignalMask includes; the host's next
     * PLAYERM_HandleEvents carries the request out.
     */
    struct Task       *pd_HostTask;
    BYTE               pd_WakeSig;      /* -1 when none could be had */
    UBYTE              pd_PadWake[3];
    ULONG              pd_PendingCmds;  /* PGC_* bits */
    ULONG              pd_PendingSeekMs;
    ULONG              pd_PendingSeekFlags;
    STRPTR             pd_PluginDir;    /* extra plugin dir to load */
    ULONG              pd_PluginDirLen;
    /* Audio-only visualiser request (PLAYER_Visual, NULL = none). */
    STRPTR             pd_Visual;
    ULONG              pd_VisualLen;
    ULONG              pd_VisualHeight;
    /*
     * pd_DestBox is the rectangle last handed to the engine
     * (FFMT_Dest*), PLAYER_FitMode applied. pd_LayoutBox is the gadget
     * box it was computed from, so GM_LAYOUT can tell a real move or
     * resize from a plain re-layout.
     */
    struct IBox        pd_DestBox;
    struct IBox        pd_LayoutBox;
    /*
     * PLAYER_Detached (iconify). pd_Detached: the engine has no window
     * for this movie. pd_NeedAttach: the host asked to attach again,
     * waiting for a window and the host task. pd_DetachWant /
     * pd_DetachSet carry an OM_SET value to after the super call.
     */
    UBYTE              pd_Detached;
    UBYTE              pd_NeedAttach;
    UBYTE              pd_DetachWant;
    UBYTE              pd_DetachSet;
    UBYTE              pd_HasVideo;     /* open movie has a video stream */
    UBYTE              pd_PadDetach[3];
};

/* Deferred engine requests (PlayerData.pd_PendingCmds). */
#define PGC_OPEN     0x0001UL
#define PGC_PLAY     0x0002UL
#define PGC_PAUSE    0x0004UL
#define PGC_STOP     0x0008UL
#define PGC_TOGGLE   0x0010UL
#define PGC_SEEK     0x0020UL
#define PGC_ATTRS    0x0040UL   /* re-apply loop, volume/mute, rate */
#define PGC_TARGET   0x0080UL   /* re-send FFMT_Dest* (move/resize/fit) */
#define PGC_DETACH   0x0100UL   /* PLAYER_Detached TRUE from another task */
#define PGC_ATTACH   0x0200UL   /* PLAYER_Detached FALSE: give the window back */
#define PGC_TRANSPORT (PGC_PLAY | PGC_PAUSE | PGC_STOP | PGC_TOGGLE)

/* Plugins are scanned once, lazily, on a host task (never at LibInit). */
static UBYTE pg_PluginsScanned = 0;

/* ------------------------------------------------------------------ */
/* Library bases (filled by _UserLibInit, used here + by Playback)    */
/* ------------------------------------------------------------------ */
struct ExecBase       *SysBase;
struct IntuitionBase  *IntuitionBase;
struct GfxBase        *GfxBase;
struct Library        *UtilityBase;
struct DosLibrary     *DOSBase;

/* ------------------------------------------------------------------ */
/* Diagnostics                                                          */
/*                                                                      */
/* Lines go through fastforward.library's log (VLogFF): the engine's    */
/* format, the opening application's threshold (SetFFLogLevel), off by  */
/* default, written whole under the engine's log lock. BOOPSI methods   */
/* also run on input.device, which is not a Process: the library drops */
/* lines raised there (DOS output from it can hang the input chain), so */
/* these calls are safe in any method. Component: "player.gadget".      */
/* PG_LogA is shared with PlaybackGClass.c ("playback.gadget").         */
/* ------------------------------------------------------------------ */
void
PG_LogA(ULONG level, CONST_STRPTR comp, CONST_STRPTR fmt, APTR args)
{
    if (FastForwardBase != NULL) {
        VLogFF(level, comp, fmt, args);
    }
}

static void
PG_Error(CONST_STRPTR fmt, ...)
{
    PG_LogA(FFLOG_ERROR, (CONST_STRPTR)"player.gadget", fmt,
        (APTR)(&fmt + 1));
}

static void
PG_Debug(CONST_STRPTR fmt, ...)
{
    PG_LogA(FFLOG_DEBUG, (CONST_STRPTR)"player.gadget", fmt,
        (APTR)(&fmt + 1));
}

static void
PG_Trace(CONST_STRPTR fmt, ...)
{
    PG_LogA(FFLOG_TRACE, (CONST_STRPTR)"player.gadget", fmt,
        (APTR)(&fmt + 1));
}

static Class *PlayerClass = NULL;
static Class *PlaybackClass = NULL;

/* ------------------------------------------------------------------ */
/* Dispatcher forward declarations                                      */
/* ------------------------------------------------------------------ */
static ULONG HOOKCALL PlayerDispatcher(
    REG(a0, Class *cl),
    REG(a2, Object *o),
    REG(a1, Msg msg));

static ULONG PG_OMNew(Class *cl, struct Gadget *gad, struct opSet *ops);
static ULONG PG_OMSet(Class *cl, struct Gadget *gad, struct opSet *ops);
static ULONG PG_OMGet(Class *cl, struct Gadget *gad, struct opGet *opg);
static void  PG_OMDispose(Class *cl, struct Gadget *gad, Msg msg);

static ULONG PG_GMLayout(Class *cl, struct Gadget *gad, struct gpLayout *gpl);
static ULONG PG_GMRender(Class *cl, struct Gadget *gad, struct gpRender *gpr);
static ULONG PG_GMHitTest(struct Gadget *gad, struct gpHitTest *gpht);
static ULONG PG_GMHandleInput(void);

static ULONG PG_HandleEvents(Class *cl, struct Gadget *gad,
    struct plmHandleEvents *plm);
static ULONG PG_Play(Class *cl, struct Gadget *gad);
static ULONG PG_Pause(Class *cl, struct Gadget *gad);
static ULONG PG_Stop(Class *cl, struct Gadget *gad);
static ULONG PG_Seek(Class *cl, struct Gadget *gad, struct plmSeek *plm);
static ULONG PG_Refresh(Class *cl, struct Gadget *gad, struct gpRender *gpr);
static ULONG PG_Toggle(Class *cl, struct Gadget *gad);

static struct PlayerData *PG_Data(Class *cl, struct Gadget *gad);
static void PG_UseFF(struct PlayerData *pd);
static STRPTR PG_DupString(CONST_STRPTR s, ULONG *outLen);
static void PG_FreePath(struct PlayerData *pd);
static void PG_CloseMovie(struct PlayerData *pd);
static LONG PG_OpenMovie(Class *cl, struct Gadget *gad, struct PlayerData *pd,
    struct GadgetInfo *gi);
static void PG_UpdateVideoSize(struct PlayerData *pd);
static void PG_PaintBackground(struct Gadget *gad, struct PlayerData *pd,
    struct RastPort *rp);
static void PG_UpdateMovieTarget(struct Gadget *gad, struct PlayerData *pd);
static void PG_ComputeDest(struct Gadget *gad, struct PlayerData *pd,
    struct IBox *box);
static void PG_RequestTarget(struct Gadget *gad, struct PlayerData *pd);
static void PG_DetachMovie(struct PlayerData *pd);
static void PG_AttachMovie(struct Gadget *gad, struct PlayerData *pd);
static void PG_RequestAttach(struct Gadget *gad, struct PlayerData *pd);
static void PG_SetDetached(struct Gadget *gad, struct PlayerData *pd);
static ULONG PG_ApplyTag(struct PlayerData *pd, ULONG tag, ULONG data);
static void PG_NotifyState(Class *cl, Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd, ULONG state);
static void PG_NotifyError(Class *cl, Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd);
static void PG_NotifyPosition(Class *cl, Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd, ULONG pos);
static void PG_PushToControls(struct PlayerData *pd);
static void PG_NotifyAttrsA(Object *o, struct GadgetInfo *gi,
    struct TagItem *tags);
static void PG_NotifySnapshot(Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd);

/* ------------------------------------------------------------------ */
/* Trivial helpers                                                      */
/* ------------------------------------------------------------------ */
static struct PlayerData *
PG_Data(Class *cl, struct Gadget *gad)
{
    return (struct PlayerData *)INST_DATA(cl, gad);
}

static void
PG_UseFF(struct PlayerData *pd)
{
    if (pd != NULL && pd->pd_FFBase != NULL) {
        FastForwardBase = pd->pd_FFBase;
    }
}

/* TRUE when running on the host task, where the engine may be driven. */
static BOOL
PG_OnHost(struct PlayerData *pd)
{
    return (BOOL)(pd != NULL && pd->pd_HostTask != NULL &&
        FindTask(NULL) == pd->pd_HostTask);
}

/*
 * Record an engine request for the host task and wake it. Safe on
 * input.device: only Forbid/Permit and Signal. A transport request
 * replaces any earlier one still pending, so the last button wins.
 */
static void
PG_Defer(struct PlayerData *pd, ULONG cmd)
{
    Forbid();
    if (cmd & PGC_TRANSPORT) {
        pd->pd_PendingCmds &= ~PGC_TRANSPORT;
    }
    pd->pd_PendingCmds |= cmd;
    Permit();
    if (pd->pd_HostTask != NULL && pd->pd_WakeSig >= 0) {
        Signal(pd->pd_HostTask, 1UL << (ULONG)pd->pd_WakeSig);
    }
}

/* Push loop, volume/mute and rate to the movie. Host task only. */
static void
PG_ApplyMovieAttrs(struct PlayerData *pd)
{
    struct TagItem st[4];

    if (pd->pd_Movie == NULL) {
        return;
    }
    PG_UseFF(pd);
    st[0].ti_Tag = FFMT_LoopMode;
    st[0].ti_Data = pd->pd_Loop ? (ULONG)FFLM_LOOP : (ULONG)FFLM_OFF;
    st[1].ti_Tag = FFMT_Volume;
    st[1].ti_Data = pd->pd_Mute ? 0UL : pd->pd_Volume;
    st[2].ti_Tag = FFMT_PlayRate;
    st[2].ti_Data = (ULONG)pd->pd_PlayRate;
    st[3].ti_Tag = TAG_DONE;
    st[3].ti_Data = 0;
    SetFFMovieAttrsA(pd->pd_Movie, st);
}

/*
 * Load the plugin registry before the first open. Host task only: the
 * scan is LoadSeg() and DOS. Doing it in LibInit ran DOS inside
 * OpenLibrary, and unloading in LibExpunge ran it under Forbid().
 * Plugins stay registered for the engine's other clients; the library
 * owns them, so the gadget never unloads them.
 */
static void
PG_EnsurePlugins(struct PlayerData *pd)
{
    if (pd->pd_FFBase == NULL) {
        return;
    }
    PG_UseFF(pd);
    if (pg_PluginsScanned == 0) {
        pg_PluginsScanned = 1;
        (void)LoadFFPlugins(NULL);
    }
    if (pd->pd_PluginDir != NULL) {
        (void)LoadFFPlugins(pd->pd_PluginDir);
        FreeMem(pd->pd_PluginDir, pd->pd_PluginDirLen + 1);
        pd->pd_PluginDir = NULL;
        pd->pd_PluginDirLen = 0;
    }
}

/* Setter path for loop / volume / mute / rate. */
static void
PG_SetMovieAttrs(struct PlayerData *pd)
{
    if (pd->pd_Movie == NULL) {
        return;
    }
    if (PG_OnHost(pd)) {
        PG_ApplyMovieAttrs(pd);
    } else {
        PG_Defer(pd, PGC_ATTRS);
    }
}

/*
 * PLAYER_Position / PLAYER_Duration / plm_Time are milliseconds (ULONG,
 * ~49 days). The engine speaks struct FFTime microseconds; these three
 * helpers are the only conversion points. Caller has done PG_UseFF().
 */
static ULONG
PG_TimeToMs(const struct FFTime *t)
{
    struct FFTime ms;
    if (FFTIME_IS_NONE(t) || FFTIME_IS_NEG(t)) {
        return 0UL;
    }
    MulDivFFTime(&ms, t, 1UL, FF_USEC_PER_MSEC);
    return FFTIME_USEC_SAT(&ms);
}

static ULONG
PG_MovieMs(struct FFMovie *movie, BOOL duration)
{
    struct FFTime t;
    if (duration) {
        GetFFMovieDuration(movie, &t);
    } else {
        GetFFMoviePosition(movie, &t);
    }
    return PG_TimeToMs(&t);
}

static void
PG_SeekMs(struct FFMovie *movie, ULONG ms, ULONG flags)
{
    struct FFTime u;
    struct FFTime t;
    FFTIME_SET_USEC(&u, ms);
    MulDivFFTime(&t, &u, FF_USEC_PER_MSEC, 1UL);
    SeekFFMovie(movie, &t, flags);
}

static STRPTR
PG_DupString(CONST_STRPTR s, ULONG *outLen)
{
    STRPTR d;
    ULONG len;
    CONST_STRPTR p;
    ULONG i;

    if (outLen != NULL) {
        *outLen = 0;
    }
    if (s == NULL) {
        return NULL;
    }
    len = 0;
    p = s;
    while (*p++) {
        len++;
    }
    d = (STRPTR)AllocMem(len + 1, MEMF_ANY);
    if (d == NULL) {
        return NULL;
    }
    for (i = 0; i < len; i++) {
        d[i] = s[i];
    }
    d[len] = '\0';
    if (outLen != NULL) {
        *outLen = len + 1;
    }
    return d;
}

static void
PG_FreeString(STRPTR *pStr, ULONG *pLen)
{
    if (pStr != NULL && *pStr != NULL && pLen != NULL && *pLen != 0) {
        FreeMem(*pStr, *pLen);
        *pStr = NULL;
        *pLen = 0;
    }
}

static void
PG_FreePath(struct PlayerData *pd)
{
    if (pd == NULL) {
        return;
    }
    PG_FreeString(&pd->pd_Path,        &pd->pd_PathLen);
    PG_FreeString(&pd->pd_URL,         &pd->pd_URLLen);
    PG_FreeString(&pd->pd_UserAgent,   &pd->pd_UserAgentLen);
    PG_FreeString(&pd->pd_ProxyServer, &pd->pd_ProxyServerLen);
}

/*
 * Drop every alternative source so that only the one the caller just
 * supplied survives. Apps are allowed to change source mid-life
 * (Reaction "open another file" idiom): we must not let stale tags
 * confuse OpenFFMovieA, which checks Path / URL / MemData / FileHandle
 * in that order and uses the first non-NULL one.
 */
#define PG_SRC_PATH    0x0001
#define PG_SRC_URL     0x0002
#define PG_SRC_FH      0x0004
#define PG_SRC_MEM     0x0008
#define PG_SRC_IOCB    0x0010

static void
PG_ClearSources(struct PlayerData *pd, ULONG keep)
{
    if (pd == NULL) {
        return;
    }
    if ((keep & PG_SRC_PATH) == 0) {
        PG_FreeString(&pd->pd_Path, &pd->pd_PathLen);
    }
    if ((keep & PG_SRC_URL) == 0) {
        PG_FreeString(&pd->pd_URL, &pd->pd_URLLen);
    }
    if ((keep & PG_SRC_FH) == 0) {
        /*
         * pd_FileHandle is caller-owned by virtue of FFMT_FileHandle
         * semantics (the engine takes the BPTR over once OpenFFMovieA
         * succeeds); on a source-swap before open we simply forget it.
         */
        pd->pd_FileHandle = (BPTR)0;
    }
    if ((keep & PG_SRC_MEM) == 0) {
        pd->pd_MemData = NULL;
        pd->pd_MemSize = 0;
    }
    if ((keep & PG_SRC_IOCB) == 0) {
        pd->pd_IOCB = NULL;
        pd->pd_IOUserData = NULL;
    }
}

static void
PG_CloseMovie(struct PlayerData *pd)
{
    if (pd == NULL || pd->pd_Movie == NULL) {
        return;
    }
    PG_UseFF(pd);
    StopFFMovie(pd->pd_Movie);
    CloseFFMovie(pd->pd_Movie);
    pd->pd_Movie = NULL;
    pd->pd_VidWidth = 0;
    pd->pd_VidHeight = 0;
    pd->pd_HasVideo = 0;
    pd->pd_NeedAttach = 0;
}

static void
PG_UpdateVideoSize(struct PlayerData *pd)
{
    struct TagItem qtags[3];
    ULONG w;
    ULONG h;

    w = 0;
    h = 0;
    if (pd == NULL || pd->pd_Movie == NULL) {
        return;
    }
    PG_UseFF(pd);
    qtags[0].ti_Tag = FFMT_Width;
    qtags[0].ti_Data = (ULONG)&w;
    qtags[1].ti_Tag = FFMT_Height;
    qtags[1].ti_Data = (ULONG)&h;
    qtags[2].ti_Tag = TAG_DONE;
    qtags[2].ti_Data = 0;
    GetFFMovieAttrsA(pd->pd_Movie, qtags);
    pd->pd_VidWidth = w;
    pd->pd_VidHeight = h;
}

/*
 * Open the FastForward movie. Mirrors play.c's PlayOpenMovie:
 *
 *   - FFMT_Path             : media file
 *   - FFMT_AutoPlay         : matches the PLAYER_AutoPlay attribute
 *   - Loop -> FFMT_LoopMode (FFLM_LOOP/OFF), Volume pass-through
 *   - FFMT_Window           : host window (used by the engine for
 *                             title-bar / border offsets and a
 *                             cliprect-safe destination layer)
 *   - FFMT_RastPort         : where the engine's video sink blits
 *   - FFMT_BitMap           : friend template for the sink's
 *                             offscreen allocation; the engine
 *                             itself decides whether it composites
 *                             RTG-chunky or AGA C2P based on this
 *   - FFMT_Dest*            : viewport rectangle from the gadget
 *                             geometry, so this object is a real
 *                             BOOPSI viewport and not just a wrapper
 *                             around the window inner top-left
 *
 * Crucially we do NOT keep our own friend bitmap. The engine owns
 * the rendered frames and pushes them to the rastport on its own
 * decoder task. That removes the bitmap-swap race that hung the
 * demo as soon as autoplay kicked in.
 */
/*
 * Translate the PLAYER_* source attributes the host set on the gadget
 * into the FFMT_* tag list OpenFFMovieA() expects, then call it. We
 * support all five source flavours the engine itself accepts:
 *
 *   1. PLAYER_Path        -> FFMT_Path        (local AmigaDOS file)
 *   2. PLAYER_URL         -> FFMT_URL         (http/rtsp/file/hls/...)
 *   3. PLAYER_FileHandle  -> FFMT_FileHandle  (engine takes over BPTR)
 *   4. PLAYER_MemData /   -> FFMT_MemData /   (in-memory buffer)
 *      PLAYER_MemSize        FFMT_MemSize
 *   5. PLAYER_IOCallbacks -> FFMT_IOCallbacks (custom stream callback)
 *      PLAYER_IOUserData     FFMT_IOUserData
 *
 * Exactly one is required - the engine itself errors with FFERR_NOTOPEN
 * if no source is provided. Network-only knobs (Timeout, UserAgent,
 * ProxyServer, ProxyPort) are appended only when set, so the local-file
 * path stays a short tag list.
 */
static LONG
PG_OpenMovie(Class *cl, struct Gadget *gad, struct PlayerData *pd,
    struct GadgetInfo *gi)
{
    struct TagItem mtags[28];
    ULONG i;
    struct Window *win;
    struct RastPort *rp;
    ULONG haveSrc;

    (void)cl;
    if (pd == NULL || gad == NULL || pd->pd_FFBase == NULL) {
        PG_Trace((CONST_STRPTR)"OpenMovie: bail prereq pd=%ld gad=%ld ffbase=%ld",
            (long)(pd != NULL), (long)(gad != NULL),
            (long)(pd != NULL && pd->pd_FFBase != NULL));
        return FALSE;
    }

    haveSrc = 0;
    if (pd->pd_Path != NULL)                        haveSrc = PG_SRC_PATH;
    else if (pd->pd_URL != NULL)                    haveSrc = PG_SRC_URL;
    else if (pd->pd_FileHandle != (BPTR)0)          haveSrc = PG_SRC_FH;
    else if (pd->pd_MemData != NULL &&
             pd->pd_MemSize != 0)                   haveSrc = PG_SRC_MEM;
    else if (pd->pd_IOCB != NULL)                   haveSrc = PG_SRC_IOCB;

    PG_Trace((CONST_STRPTR)"OpenMovie: pd=$%08lx gad=$%08lx gi=$%08lx srcKind=%ld",
        (unsigned long)pd, (unsigned long)gad, (unsigned long)gi,
        (long)haveSrc);

    if (haveSrc == 0) {
        PG_Trace((CONST_STRPTR)"OpenMovie: no source attribute set yet");
        return FALSE;
    }

    /* Host task only (callers check PG_OnHost): DOS and LoadSeg. */
    PG_EnsurePlugins(pd);

    /* A deferred open (PGC_OPEN) has no GadgetInfo: use the window
     * GM_LAYOUT recorded. */
    win = (gi != NULL) ? gi->gi_Window : pd->pd_Window;
    /*
     * IMPORTANT: do NOT use gi->gi_RastPort here.
     *
     * intuition.library/ObtainGIRPort autodoc is explicit: the
     * GadgetInfo rastport is a temporary, layer-clipped scratch
     * rastport produced by Intuition for the duration of a SINGLE
     * BOOPSI method call. Custom gadgets that draw outside of
     * GM_RENDER are expected to call ObtainGIRPort()/ReleaseGIRPort()
     * around their own drawing and to NOT cache the result.
     *
     * The FastForward engine spawns its own decoder Process and
     * blits frames to whatever FFMT_RastPort we hand it for the
     * lifetime of the movie. Handing it gi_RastPort would have it
     * drawing through a per-call rastport that is no longer valid -
     * the layer's clip region has long since been restored, and the
     * rastport itself may not even point at the same memory any more.
     *
     * play.c works because it passes window->RPort directly. That is
     * the same persistent rastport that lives for the lifetime of
     * the window, and graphics.library serialises blitter access
     * across tasks for us. Mirror the exact same wiring here.
     */
    rp = (win != NULL) ? win->RPort : NULL;
    PG_Trace((CONST_STRPTR)"OpenMovie: win=$%08lx rp=$%08lx",
        (unsigned long)win, (unsigned long)rp);
    if (win == NULL || rp == NULL) {
        /*
         * No render target yet. Caller (PG_GMLayout / PG_GMRender)
         * will retry on the next pass once Intuition has linked the
         * GadgetInfo for this object.
         */
        PG_Trace((CONST_STRPTR)"OpenMovie: defer (no window/rastport)");
        return FALSE;
    }

    PG_CloseMovie(pd);
    PG_UseFF(pd);

    i = 0;

    /* --- source ---------------------------------------------------- */
    switch (haveSrc) {
    case PG_SRC_PATH:
        mtags[i].ti_Tag  = FFMT_Path;
        mtags[i++].ti_Data = (ULONG)pd->pd_Path;
        break;
    case PG_SRC_URL:
        mtags[i].ti_Tag  = FFMT_URL;
        mtags[i++].ti_Data = (ULONG)pd->pd_URL;
        if (pd->pd_Timeout != 0) {
            mtags[i].ti_Tag = FFMT_Timeout;
            mtags[i++].ti_Data = pd->pd_Timeout;
        }
        if (pd->pd_UserAgent != NULL) {
            mtags[i].ti_Tag = FFMT_UserAgent;
            mtags[i++].ti_Data = (ULONG)pd->pd_UserAgent;
        }
        if (pd->pd_ProxyServer != NULL) {
            mtags[i].ti_Tag = FFMT_ProxyServer;
            mtags[i++].ti_Data = (ULONG)pd->pd_ProxyServer;
        }
        if (pd->pd_ProxyPort != 0) {
            mtags[i].ti_Tag = FFMT_ProxyPort;
            mtags[i++].ti_Data = pd->pd_ProxyPort;
        }
        break;
    case PG_SRC_FH:
        mtags[i].ti_Tag  = FFMT_FileHandle;
        mtags[i++].ti_Data = (ULONG)pd->pd_FileHandle;
        break;
    case PG_SRC_MEM:
        mtags[i].ti_Tag  = FFMT_MemData;
        mtags[i++].ti_Data = (ULONG)pd->pd_MemData;
        mtags[i].ti_Tag  = FFMT_MemSize;
        mtags[i++].ti_Data = pd->pd_MemSize;
        break;
    case PG_SRC_IOCB:
        mtags[i].ti_Tag  = FFMT_IOCallbacks;
        mtags[i++].ti_Data = (ULONG)pd->pd_IOCB;
        if (pd->pd_IOUserData != NULL) {
            mtags[i].ti_Tag = FFMT_IOUserData;
            mtags[i++].ti_Data = (ULONG)pd->pd_IOUserData;
        }
        break;
    default:
        /* unreachable - haveSrc was 0 already checked */
        break;
    }

    /* --- transport / mix ------------------------------------------- */
    mtags[i].ti_Tag = FFMT_AutoPlay;
    mtags[i++].ti_Data = (ULONG)pd->pd_AutoPlay;
    mtags[i].ti_Tag = FFMT_LoopMode;
    mtags[i++].ti_Data = pd->pd_Loop ? (ULONG)FFLM_LOOP : (ULONG)FFLM_OFF;
    mtags[i].ti_Tag = FFMT_Volume;
    mtags[i++].ti_Data = pd->pd_Mute ? 0UL : pd->pd_Volume;
    mtags[i].ti_Tag = FFMT_AHIUnit;
    mtags[i++].ti_Data = pd->pd_AHIUnit;
    if (pd->pd_PlayRate != 0) {
        mtags[i].ti_Tag = FFMT_PlayRate;
        mtags[i++].ti_Data = (ULONG)pd->pd_PlayRate;
    }

    /* --- viewport -------------------------------------------------- */
    pd->pd_Window = win;
    pd->pd_Screen = win->WScreen;
    mtags[i].ti_Tag = FFMT_Window;
    mtags[i++].ti_Data = (ULONG)win;
    mtags[i].ti_Tag = FFMT_RastPort;
    mtags[i++].ti_Data = (ULONG)rp;
    if (rp->BitMap != NULL) {
        mtags[i].ti_Tag = FFMT_BitMap;
        mtags[i++].ti_Data = (ULONG)rp->BitMap;
    }
    /*
     * The video size is not known before the open, so the first
     * destination is the whole gadget box; PG_UpdateMovieTarget()
     * below narrows it to the PLAYER_FitMode rectangle once the
     * engine reports the frame size.
     */
    pd->pd_VidWidth = 0;
    pd->pd_VidHeight = 0;
    PG_ComputeDest(gad, pd, &pd->pd_DestBox);
    mtags[i].ti_Tag = FFMT_DestX;
    mtags[i++].ti_Data = (ULONG)pd->pd_DestBox.Left;
    mtags[i].ti_Tag = FFMT_DestY;
    mtags[i++].ti_Data = (ULONG)pd->pd_DestBox.Top;
    mtags[i].ti_Tag = FFMT_DestWidth;
    mtags[i++].ti_Data = (ULONG)pd->pd_DestBox.Width;
    mtags[i].ti_Tag = FFMT_DestHeight;
    mtags[i++].ti_Data = (ULONG)pd->pd_DestBox.Height;
    /* --- audio-only visualiser (PLAYER_Visual) --------------------- */
    if (pd->pd_Visual != NULL) {
        mtags[i].ti_Tag = FFMT_Visual;
        mtags[i++].ti_Data = (ULONG)pd->pd_Visual;
        if (pd->pd_VisualHeight != 0) {
            mtags[i].ti_Tag = FFMT_VisualHeight;
            mtags[i++].ti_Data = pd->pd_VisualHeight;
        }
    }
    mtags[i].ti_Tag = TAG_DONE;
    mtags[i].ti_Data = 0;

    PG_Trace((CONST_STRPTR)"OpenMovie: calling OpenFFMovieA, dest=(%ld,%ld %ldx%ld)",
        (long)gad->LeftEdge, (long)gad->TopEdge,
        (long)gad->Width,    (long)gad->Height);
    pd->pd_Movie = OpenFFMovieA(mtags);
    if (pd->pd_Movie == NULL) {
        struct FFErrorInfo err;

        PG_UseFF(pd);
        memset(&err, 0, sizeof(err));
        err.ei_StructSize = sizeof(err);
        pd->pd_LastError = GetFFLastError(&err);
        PG_Error((CONST_STRPTR)"OpenMovie: OpenFFMovieA failed err=%ld sub=%ld op=%ld msg=%s",
            (long)pd->pd_LastError,
            (long)err.ei_Subsystem,
            (long)err.ei_Operation,
            (unsigned long)err.ei_Message.fs_Data);
        return FALSE;
    }
    pd->pd_LastError = FFERR_NONE;
    pd->pd_PendingOpen = 0;
    /* Opened on the window: attached, whatever PLAYER_Detached was. */
    pd->pd_Detached = 0;
    pd->pd_NeedAttach = 0;
    {
        struct TagItem htags[2];
        ULONG hasV;

        hasV = 0;
        htags[0].ti_Tag = FFMT_HasVideo;
        htags[0].ti_Data = (ULONG)&hasV;
        htags[1].ti_Tag = TAG_DONE;
        htags[1].ti_Data = 0;
        GetFFMovieAttrsA(pd->pd_Movie, htags);
        pd->pd_HasVideo = (UBYTE)(hasV ? 1 : 0);
    }
    PG_Debug((CONST_STRPTR)"OpenMovie: ok movie=$%08lx", (unsigned long)pd->pd_Movie);
    PG_UpdateVideoSize(pd);
    if (pd->pd_VidWidth != 0 && pd->pd_VidHeight != 0) {
        /* Host task (callers check PG_OnHost): apply PLAYER_FitMode. */
        PG_UpdateMovieTarget(gad, pd);
    }
    PG_PushToControls(pd);
    PG_NotifySnapshot((Object *)gad, gi, pd);
    return TRUE;
}

/*
 * Paint the gadget rectangle with the chosen background pen.
 *
 * The engine's video sink writes decoded frames straight to the host
 * RastPort on its own decoder task. To avoid fighting with that, we
 * only paint when we know the engine isn't going to overwrite us:
 *
 *   - movie not yet open (PendingOpen / open failed): paint, so the
 *     gadget rect has a defined colour instead of showing whatever
 *     was on the screen below it.
 *   - movie open but stopped: paint, same rationale.
 *   - movie playing or paused: leave the area alone, the engine
 *     owns those pixels.
 */
static void
PG_PaintBackground(struct Gadget *gad, struct PlayerData *pd,
    struct RastPort *rp)
{
    WORD x;
    WORD y;
    WORD w;
    WORD h;
    ULONG state;

    if (gad == NULL || pd == NULL || rp == NULL) {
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
     * An audio-only movie with a visualiser: the visual owns the box
     * and clears it to pen 0 (scope.visual), so paint it pen 0 too.
     * PLAYER_Background (RePlay: pen 1, black) over it left the scope
     * drawing on black whenever a render came after its own clear,
     * e.g. reopening the movie while the window kept its size.
     */
    if (pd->pd_Movie != NULL && !pd->pd_HasVideo && pd->pd_Visual != NULL) {
        SetAPen(rp, 0UL);
    } else {
        SetAPen(rp, (ULONG)pd->pd_Background);
    }
    /* Detached: the engine draws nothing here until it is attached. */
    if (pd->pd_Movie != NULL && !pd->pd_Detached && !pd->pd_NeedAttach) {
        PG_UseFF(pd);
        state = GetFFMovieState(pd->pd_Movie);
        if (state == FFMS_PLAYING || state == FFMS_PAUSED) {
            /*
             * The engine owns the video rectangle. Paint only the
             * letterbox / centre bars around it (none for STRETCH or
             * before the frame size is known, when the destination is
             * the whole box).
             */
            WORD dx0;
            WORD dy0;
            WORD dx1;
            WORD dy1;

            dx0 = pd->pd_DestBox.Left;
            dy0 = pd->pd_DestBox.Top;
            dx1 = (WORD)(dx0 + pd->pd_DestBox.Width - 1);
            dy1 = (WORD)(dy0 + pd->pd_DestBox.Height - 1);
            if (pd->pd_DestBox.Width < 1 || pd->pd_DestBox.Height < 1 ||
                dx0 < x || dy0 < y ||
                dx1 > x + w - 1 || dy1 > y + h - 1) {
                return;     /* stale box: leave the area to the engine */
            }
            if (dy0 > y) {
                RectFill(rp, x, y, x + w - 1, dy0 - 1);
            }
            if (dy1 < y + h - 1) {
                RectFill(rp, x, dy1 + 1, x + w - 1, y + h - 1);
            }
            if (dx0 > x) {
                RectFill(rp, x, dy0, dx0 - 1, dy1);
            }
            if (dx1 < x + w - 1) {
                RectFill(rp, dx1 + 1, dy0, x + w - 1, dy1);
            }
            return;
        }
    }
    RectFill(rp, x, y, x + w - 1, y + h - 1);
}

/*
 * Destination rectangle for the current gadget box, video size and
 * PLAYER_FitMode. Before the frame size is known (or for STRETCH) it
 * is the whole gadget box.
 */
static void
PG_ComputeDest(struct Gadget *gad, struct PlayerData *pd, struct IBox *box)
{
    LONG gw;
    LONG gh;
    LONG vw;
    LONG vh;
    LONG w;
    LONG h;

    box->Left = gad->LeftEdge;
    box->Top = gad->TopEdge;
    box->Width = gad->Width;
    box->Height = gad->Height;
    gw = (LONG)gad->Width;
    gh = (LONG)gad->Height;
    vw = (LONG)pd->pd_VidWidth;
    vh = (LONG)pd->pd_VidHeight;
    if (gw < 1 || gh < 1 || vw < 1 || vh < 1 ||
        pd->pd_FitMode == PLFM_STRETCH) {
        return;
    }
    if (pd->pd_FitMode == PLFM_CENTER) {
        w = (vw < gw) ? vw : gw;
        h = (vh < gh) ? vh : gh;
    } else {
        /* PLFM_LETTERBOX: fit inside the box, keep the aspect ratio. */
        w = gw;
        h = (vh * gw) / vw;
        if (h > gh) {
            h = gh;
            w = (vw * gh) / vh;
        }
    }
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    box->Left = (WORD)(gad->LeftEdge + (gw - w) / 2);
    box->Top = (WORD)(gad->TopEdge + (gh - h) / 2);
    box->Width = (WORD)w;
    box->Height = (WORD)h;
}

/* Host task only: hand the engine the current destination rectangle. */
static void
PG_UpdateMovieTarget(struct Gadget *gad, struct PlayerData *pd)
{
    struct TagItem tags[5];

    if (gad == NULL || pd == NULL || pd->pd_Movie == NULL) {
        return;
    }
    PG_ComputeDest(gad, pd, &pd->pd_DestBox);
    pd->pd_LayoutBox.Left = gad->LeftEdge;
    pd->pd_LayoutBox.Top = gad->TopEdge;
    pd->pd_LayoutBox.Width = gad->Width;
    pd->pd_LayoutBox.Height = gad->Height;
    PG_Debug((CONST_STRPTR)"UpdateMovieTarget: dest=(%ld,%ld %ldx%ld)",
        (long)pd->pd_DestBox.Left, (long)pd->pd_DestBox.Top,
        (long)pd->pd_DestBox.Width, (long)pd->pd_DestBox.Height);
    PG_UseFF(pd);
    tags[0].ti_Tag = FFMT_DestX;
    tags[0].ti_Data = (ULONG)pd->pd_DestBox.Left;
    tags[1].ti_Tag = FFMT_DestY;
    tags[1].ti_Data = (ULONG)pd->pd_DestBox.Top;
    tags[2].ti_Tag = FFMT_DestWidth;
    tags[2].ti_Data = (ULONG)pd->pd_DestBox.Width;
    tags[3].ti_Tag = FFMT_DestHeight;
    tags[3].ti_Data = (ULONG)pd->pd_DestBox.Height;
    tags[4].ti_Tag = TAG_DONE;
    tags[4].ti_Data = 0;
    SetFFMovieAttrsA(pd->pd_Movie, tags);
}

/*
 * Retarget from any task. layout.gadget moves its children with
 * SetAttrs() and GM_LAYOUT, which can run on input.device during a
 * window resize; the engine call is deferred to the host task there.
 */
static void
PG_RequestTarget(struct Gadget *gad, struct PlayerData *pd)
{
    if (gad == NULL || pd == NULL || pd->pd_Movie == NULL) {
        return;
    }
    if (PG_OnHost(pd)) {
        PG_UpdateMovieTarget(gad, pd);
    } else {
        PG_Defer(pd, PGC_TARGET);
    }
}

/*
 * PLAYER_Detached TRUE, host task only: the engine lets go of the
 * window (and waits for a frame being drawn) before this returns.
 */
static void
PG_DetachMovie(struct PlayerData *pd)
{
    struct TagItem tags[4];

    if (pd == NULL || pd->pd_Movie == NULL) {
        return;
    }
    PG_UseFF(pd);
    tags[0].ti_Tag = FFMT_Window;
    tags[0].ti_Data = 0;
    tags[1].ti_Tag = FFMT_RastPort;
    tags[1].ti_Data = 0;
    tags[2].ti_Tag = FFMT_BitMap;
    tags[2].ti_Data = 0;
    tags[3].ti_Tag = TAG_DONE;
    tags[3].ti_Data = 0;
    SetFFMovieAttrsA(pd->pd_Movie, tags);
    PG_Debug((CONST_STRPTR)"DetachMovie: movie=$%08lx", (unsigned long)pd->pd_Movie);
}

/*
 * Host task only: give the engine the window GM_LAYOUT last recorded,
 * its RastPort and the current destination box.
 */
static void
PG_AttachMovie(struct Gadget *gad, struct PlayerData *pd)
{
    struct TagItem tags[8];
    struct Window *win;
    struct RastPort *rp;

    if (gad == NULL || pd == NULL || pd->pd_Movie == NULL ||
        pd->pd_Detached || pd->pd_Window == NULL ||
        pd->pd_Window->RPort == NULL) {
        return;
    }
    win = pd->pd_Window;
    rp = win->RPort;
    PG_ComputeDest(gad, pd, &pd->pd_DestBox);
    pd->pd_LayoutBox.Left = gad->LeftEdge;
    pd->pd_LayoutBox.Top = gad->TopEdge;
    pd->pd_LayoutBox.Width = gad->Width;
    pd->pd_LayoutBox.Height = gad->Height;
    PG_UseFF(pd);
    tags[0].ti_Tag = FFMT_Window;
    tags[0].ti_Data = (ULONG)win;
    tags[1].ti_Tag = FFMT_RastPort;
    tags[1].ti_Data = (ULONG)rp;
    tags[2].ti_Tag = FFMT_BitMap;
    tags[2].ti_Data = (ULONG)rp->BitMap;
    tags[3].ti_Tag = FFMT_DestX;
    tags[3].ti_Data = (ULONG)pd->pd_DestBox.Left;
    tags[4].ti_Tag = FFMT_DestY;
    tags[4].ti_Data = (ULONG)pd->pd_DestBox.Top;
    tags[5].ti_Tag = FFMT_DestWidth;
    tags[5].ti_Data = (ULONG)pd->pd_DestBox.Width;
    tags[6].ti_Tag = FFMT_DestHeight;
    tags[6].ti_Data = (ULONG)pd->pd_DestBox.Height;
    tags[7].ti_Tag = TAG_DONE;
    tags[7].ti_Data = 0;
    SetFFMovieAttrsA(pd->pd_Movie, tags);
    pd->pd_NeedAttach = 0;
    PG_Debug((CONST_STRPTR)"AttachMovie: win=$%08lx dest=(%ld,%ld) width=%ld",
        (unsigned long)win, (long)pd->pd_DestBox.Left,
        (long)pd->pd_DestBox.Top,
        (long)pd->pd_DestBox.Width);
}

/*
 * Attach now when we can (host task, window known), else when the host
 * next runs PLAYERM_HandleEvents with a window (GM_LAYOUT re-requests
 * it once the new window has laid us out).
 */
static void
PG_RequestAttach(struct Gadget *gad, struct PlayerData *pd)
{
    if (pd == NULL || pd->pd_Movie == NULL || !pd->pd_NeedAttach) {
        return;
    }
    if (PG_OnHost(pd) && pd->pd_Window != NULL) {
        PG_AttachMovie(gad, pd);
    } else if (pd->pd_Window != NULL) {
        PG_Defer(pd, PGC_ATTACH);
    }
}

/* OM_SET PLAYER_Detached, after the super class has seen the tags. */
static void
PG_SetDetached(struct Gadget *gad, struct PlayerData *pd)
{
    if (pd->pd_DetachWant) {
        if (pd->pd_Detached) {
            return;
        }
        pd->pd_Detached = 1;
        pd->pd_NeedAttach = 0;
        /* The window is about to close: forget it until GM_LAYOUT. */
        pd->pd_Window = NULL;
        pd->pd_Screen = NULL;
        if (pd->pd_Movie != NULL) {
            if (PG_OnHost(pd)) {
                PG_DetachMovie(pd);
            } else {
                PG_Defer(pd, PGC_DETACH);
            }
        }
    } else {
        if (!pd->pd_Detached) {
            return;
        }
        pd->pd_Detached = 0;
        if (pd->pd_Movie != NULL) {
            pd->pd_NeedAttach = 1;
            PG_RequestAttach(gad, pd);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Notification helpers                                                 */
/* ------------------------------------------------------------------ */
static void
PG_NotifyAttrsA(Object *o, struct GadgetInfo *gi, struct TagItem *tags)
{
    struct opUpdate ou;
    Object *target;
    ULONG targetAttr;

    if (o == NULL || tags == NULL) {
        return;
    }

    /*
     * Prefer rootclass' OM_NOTIFY path whenever Intuition supplied a
     * GadgetInfo. That is the canonical BOOPSI interconnection entry
     * point: rootclass applies ICA_MAP, sends to ICA_TARGET, and can
     * deliver ICTARGET_IDCMP messages to the host window.
     *
     * FastForward event draining is different: the host calls
     * PLAYERM_HandleEvents from its Wait() loop and usually has no
     * GadgetInfo to hand us. In that case we still want modelclass to
     * receive the player's state changes, so we read ICA_TARGET and
     * send OM_UPDATE directly when it is an object target. We do not
     * try to synthesize ICTARGET_IDCMP without GadgetInfo because
     * rootclass needs the real window/UserPort context for that.
     */
    ou.MethodID = (gi != NULL) ? OM_NOTIFY : OM_UPDATE;
    ou.opu_AttrList = tags;
    ou.opu_GInfo = gi;
    ou.opu_Flags = 0;

    if (gi != NULL) {
        DoMethodA(o, (Msg)&ou);
        return;
    }

    targetAttr = 0;
    GetAttr(ICA_TARGET, o, &targetAttr);
    target = (Object *)targetAttr;
    if (target != NULL && targetAttr != (ULONG)ICTARGET_IDCMP) {
        ou.MethodID = OM_UPDATE;
        ou.opu_GInfo = NULL;
        DoMethodA(target, (Msg)&ou);
    }
}

static void
PG_PushToControls(struct PlayerData *pd)
{
    ULONG dur;
    ULONG state;
    ULONG pos;

    if (pd == NULL || pd->pd_Controls == NULL) {
        PG_Trace((CONST_STRPTR)"PushToControls: skip pd=$%08lx controls=$%08lx",
            (unsigned long)pd,
            (unsigned long)(pd != NULL ? pd->pd_Controls : NULL));
        return;
    }
    dur = 0;
    state = FFMS_STOPPED;
    pos = 0;
    if (pd->pd_Movie != NULL) {
        PG_UseFF(pd);
        dur = PG_MovieMs(pd->pd_Movie, TRUE);
        state = GetFFMovieState(pd->pd_Movie);
        pos = PG_MovieMs(pd->pd_Movie, FALSE);
    }
    /*
     * Build a proper struct opUpdate so the dispatcher sees an
     * (OM_UPDATE, attrlist, gi, flags) message in the layout
     * Reaction expects. Calling DoMethod() with raw tag varargs
     * here would be silently misinterpreted as opSet's first
     * three pointer fields.
     */
    {
        struct opUpdate ou;
        struct TagItem tags[6];

        tags[0].ti_Tag = PB_Duration;
        tags[0].ti_Data = dur;
        tags[1].ti_Tag = PB_State;
        tags[1].ti_Data = state;
        tags[2].ti_Tag = PB_Position;
        tags[2].ti_Data = pos;
        tags[3].ti_Tag = PB_Volume;
        tags[3].ti_Data = pd->pd_Volume;
        tags[4].ti_Tag = PB_Mute;
        tags[4].ti_Data = (ULONG)pd->pd_Mute;
        tags[5].ti_Tag = TAG_DONE;
        tags[5].ti_Data = 0;
        ou.MethodID = OM_UPDATE;
        ou.opu_AttrList = tags;
        ou.opu_GInfo = NULL;
        ou.opu_Flags = 0;
        PG_Trace((CONST_STRPTR)"PushToControls: ctrls=$%08lx state=%ld dur=%ld pos=%ld",
            (unsigned long)pd->pd_Controls,
            (long)state, (long)dur, (long)pos);
        DoMethodA(pd->pd_Controls, (Msg)&ou);
    }
}

static void
PG_NotifySnapshot(Object *o, struct GadgetInfo *gi, struct PlayerData *pd)
{
    struct TagItem tags[6];
    ULONG dur;
    ULONG state;
    ULONG pos;

    if (pd == NULL) {
        return;
    }
    dur = 0;
    state = FFMS_STOPPED;
    pos = 0;
    if (pd->pd_Movie != NULL) {
        PG_UseFF(pd);
        dur = PG_MovieMs(pd->pd_Movie, TRUE);
        state = GetFFMovieState(pd->pd_Movie);
        pos = PG_MovieMs(pd->pd_Movie, FALSE);
    }

    /*
     * Full player -> modelclass snapshot. The host maps these PLAYER_*
     * attributes to PB_* attributes with icclass, so playback.gadget
     * can be kept in sync without PLAYER_Controls direct coupling.
     */
    tags[0].ti_Tag = PLAYER_Duration;
    tags[0].ti_Data = dur;
    tags[1].ti_Tag = PLAYER_State;
    tags[1].ti_Data = state;
    tags[2].ti_Tag = PLAYER_Position;
    tags[2].ti_Data = pos;
    tags[3].ti_Tag = PLAYER_Volume;
    tags[3].ti_Data = pd->pd_Volume;
    tags[4].ti_Tag = PLAYER_Mute;
    tags[4].ti_Data = (ULONG)pd->pd_Mute;
    tags[5].ti_Tag = TAG_DONE;
    tags[5].ti_Data = 0;
    PG_NotifyAttrsA(o, gi, tags);
}

static void
PG_NotifyState(Class *cl, Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd, ULONG state)
{
    struct TagItem ntags[2];

    (void)cl;
    ntags[0].ti_Tag = PLAYER_State;
    ntags[0].ti_Data = state;
    ntags[1].ti_Tag = TAG_DONE;
    ntags[1].ti_Data = 0;
    PG_NotifyAttrsA(o, gi, ntags);

    if (pd != NULL && pd->pd_Controls != NULL) {
        struct opUpdate ou;
        struct TagItem tags[2];

        tags[0].ti_Tag = PB_State;
        tags[0].ti_Data = state;
        tags[1].ti_Tag = TAG_DONE;
        tags[1].ti_Data = 0;
        ou.MethodID = OM_UPDATE;
        ou.opu_AttrList = tags;
        ou.opu_GInfo = NULL;
        ou.opu_Flags = 0;
        DoMethodA(pd->pd_Controls, (Msg)&ou);
    }
}

static void
PG_NotifyError(Class *cl, Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd)
{
    struct TagItem ntags[2];

    (void)cl;
    if (pd != NULL) {
        ntags[0].ti_Tag = PLAYER_LastError;
        ntags[0].ti_Data = (ULONG)pd->pd_LastError;
        ntags[1].ti_Tag = TAG_DONE;
        ntags[1].ti_Data = 0;
        PG_NotifyAttrsA(o, gi, ntags);
    }
}

static void
PG_NotifyPosition(Class *cl, Object *o, struct GadgetInfo *gi,
    struct PlayerData *pd, ULONG pos)
{
    struct TagItem ntags[2];

    (void)cl;
    ntags[0].ti_Tag = PLAYER_Position;
    ntags[0].ti_Data = pos;
    ntags[1].ti_Tag = TAG_DONE;
    ntags[1].ti_Data = 0;
    if (pd != NULL) {
        pd->pd_InNotifyPos = 1;
    }
    PG_NotifyAttrsA(o, gi, ntags);
    if (pd != NULL) {
        pd->pd_InNotifyPos = 0;
    }

    if (pd != NULL && pd->pd_Controls != NULL) {
        struct opUpdate ou;
        struct TagItem tags[2];

        tags[0].ti_Tag = PB_Position;
        tags[0].ti_Data = pos;
        tags[1].ti_Tag = TAG_DONE;
        tags[1].ti_Data = 0;
        ou.MethodID = OM_UPDATE;
        ou.opu_AttrList = tags;
        ou.opu_GInfo = NULL;
        ou.opu_Flags = 0;
        DoMethodA(pd->pd_Controls, (Msg)&ou);
    }
}

/* ------------------------------------------------------------------ */
/* OM_SET tag-walker                                                   */
/* ------------------------------------------------------------------ */
static ULONG
PG_ApplyTag(struct PlayerData *pd, ULONG tag, ULONG data)
{
    ULONG rerender;
    struct TagItem st[2];

    rerender = 0;
    if (pd == NULL) {
        return 0;
    }
    switch (tag) {
    case PLAYER_Path:
        PG_ClearSources(pd, 0);
        pd->pd_Path = PG_DupString((STRPTR)data, &pd->pd_PathLen);
        PG_CloseMovie(pd);
        pd->pd_PendingOpen = (pd->pd_Path != NULL) ? 1 : 0;
        rerender = 1;
        break;
    case PLAYER_URL:
        PG_ClearSources(pd, 0);
        pd->pd_URL = PG_DupString((STRPTR)data, &pd->pd_URLLen);
        PG_CloseMovie(pd);
        pd->pd_PendingOpen = (pd->pd_URL != NULL) ? 1 : 0;
        rerender = 1;
        break;
    case PLAYER_FileHandle:
        PG_ClearSources(pd, 0);
        pd->pd_FileHandle = (BPTR)data;
        PG_CloseMovie(pd);
        pd->pd_PendingOpen = (data != 0) ? 1 : 0;
        rerender = 1;
        break;
    case PLAYER_MemData:
        PG_ClearSources(pd, PG_SRC_MEM);
        pd->pd_MemData = (APTR)data;
        if (pd->pd_MemData != NULL && pd->pd_MemSize != 0) {
            PG_CloseMovie(pd);
            pd->pd_PendingOpen = 1;
            rerender = 1;
        }
        break;
    case PLAYER_MemSize:
        /*
         * Size can arrive before or after MemData. Only kick the open
         * once both pieces of the in-memory source are in place.
         */
        pd->pd_MemSize = data;
        if (pd->pd_MemData != NULL && pd->pd_MemSize != 0) {
            PG_CloseMovie(pd);
            pd->pd_PendingOpen = 1;
            rerender = 1;
        }
        break;
    case PLAYER_IOCallbacks:
        PG_ClearSources(pd, PG_SRC_IOCB);
        pd->pd_IOCB = (APTR)data;
        PG_CloseMovie(pd);
        pd->pd_PendingOpen = (pd->pd_IOCB != NULL) ? 1 : 0;
        rerender = 1;
        break;
    case PLAYER_IOUserData:
        /* Plain pointer companion - does not re-trigger open on its own. */
        pd->pd_IOUserData = (APTR)data;
        break;
    case PLAYER_Timeout:
        pd->pd_Timeout = data;
        break;
    case PLAYER_UserAgent:
        PG_FreeString(&pd->pd_UserAgent, &pd->pd_UserAgentLen);
        pd->pd_UserAgent = PG_DupString((STRPTR)data, &pd->pd_UserAgentLen);
        break;
    case PLAYER_ProxyServer:
        PG_FreeString(&pd->pd_ProxyServer, &pd->pd_ProxyServerLen);
        pd->pd_ProxyServer = PG_DupString((STRPTR)data,
            &pd->pd_ProxyServerLen);
        break;
    case PLAYER_ProxyPort:
        pd->pd_ProxyPort = data;
        break;
    case PLAYER_PluginDir:
        /*
         * Allow a host to load an additional plugin directory on top
         * of the standard LIBS:FastForward/Plugins/ set that
         * _UserLibInit already scanned. LoadFFPlugins is additive in
         * the engine, so passing a private directory just registers
         * more plugins without dropping the ones we already have.
         */
        /* Loaded on the host task before the next open. */
        if ((STRPTR)data != NULL) {
            if (pd->pd_PluginDir != NULL) {
                FreeMem(pd->pd_PluginDir, pd->pd_PluginDirLen + 1);
            }
            pd->pd_PluginDir = PG_DupString((CONST_STRPTR)data,
                &pd->pd_PluginDirLen);
        }
        break;
    case PLAYER_Visual:
        /* Copied; used by the next open. NULL turns it off. */
        PG_FreeString(&pd->pd_Visual, &pd->pd_VisualLen);
        pd->pd_Visual = PG_DupString((CONST_STRPTR)data, &pd->pd_VisualLen);
        break;
    case PLAYER_VisualHeight:
        pd->pd_VisualHeight = data;
        break;
    case PLAYER_AutoPlay:
        pd->pd_AutoPlay = (UBYTE)(data ? 1 : 0);
        break;
    case PLAYER_Loop:
        pd->pd_Loop = (UBYTE)(data ? 1 : 0);
        PG_SetMovieAttrs(pd);
        break;
    case PLAYER_Volume:
        pd->pd_Volume = data;
        PG_SetMovieAttrs(pd);
        break;
    case PLAYER_Mute:
        pd->pd_Mute = (UBYTE)(data ? 1 : 0);
        PG_SetMovieAttrs(pd);
        break;
    case PLAYER_AHIUnit:
        pd->pd_AHIUnit = data;
        break;
    case PLAYER_PlayRate:
        pd->pd_PlayRate = (LONG)data;
        PG_SetMovieAttrs(pd);
        break;
    case PLAYER_State:
        /* Always through the host task (see PG_Defer). */
        if (pd->pd_Movie != NULL) {
            switch (data) {
            case FFMS_PLAYING:
                PG_Defer(pd, PGC_PLAY);
                break;
            case FFMS_PAUSED:
                PG_Defer(pd, PGC_PAUSE);
                break;
            case FFMS_STOPPED:
                PG_Defer(pd, PGC_STOP);
                break;
            default:
                break;
            }
        }
        break;
    case PLAYER_Position:
        if (pd->pd_Movie != NULL && !pd->pd_InNotifyPos) {
            pd->pd_PendingSeekMs = data;
            pd->pd_PendingSeekFlags = FFCF_ACCURATE;
            PG_Defer(pd, PGC_SEEK);
        }
        break;
    case PLAYER_FitMode:
        if (data <= PLFM_CENTER) {
            pd->pd_FitMode = data;
            rerender = 1;
        }
        break;
    case PLAYER_Background:
        pd->pd_Background = data;
        rerender = 1;
        break;
    case PLAYER_DoubleBuffer:
        /*
         * Legacy attribute. The engine now handles its own off-screen
         * compositing so the gadget no longer maintains a private
         * front/back pair. Accepted for source compatibility but the
         * value is a no-op.
         */
        (void)data;
        break;
    case PLAYER_AspectAuto:
        pd->pd_AspectAuto = (UBYTE)(data ? 1 : 0);
        break;
    case PLAYER_SyncToBeam:
        pd->pd_SyncToBeam = (UBYTE)(data ? 1 : 0);
        break;
    case PLAYER_DataTypeMode:
        pd->pd_DataTypeMode = (UBYTE)(data ? 1 : 0);
        break;
    case PLAYER_Controls:
        pd->pd_Controls = (Object *)data;
        PG_PushToControls(pd);
        break;
    case PLAYER_Detached:
        /* Acted on in PG_OMSet, which has the gadget for the box. */
        pd->pd_DetachWant = (UBYTE)(data ? 1 : 0);
        pd->pd_DetachSet = 1;
        break;
    default:
        break;
    }
    return rerender;
}

/* ------------------------------------------------------------------ */
/* Dispatcher                                                          */
/* ------------------------------------------------------------------ */
static ULONG HOOKCALL
PlayerDispatcher(REG(a0, Class *cl), REG(a2, Object *o), REG(a1, Msg msg))
{
    struct Gadget *gad;

    gad = (struct Gadget *)o;
    switch (msg->MethodID) {
    case OM_NEW:
        return PG_OMNew(cl, gad, (struct opSet *)msg);
    case OM_DISPOSE:
        PG_OMDispose(cl, gad, msg);
        return 0;
    case OM_SET:
    case OM_UPDATE:
        return PG_OMSet(cl, gad, (struct opSet *)msg);
    case OM_GET:
        return PG_OMGet(cl, gad, (struct opGet *)msg);
    case GM_LAYOUT:
        return PG_GMLayout(cl, gad, (struct gpLayout *)msg);
    case GM_RENDER:
        return PG_GMRender(cl, gad, (struct gpRender *)msg);
    case GM_HITTEST:
        return PG_GMHitTest(gad, (struct gpHitTest *)msg);
    case GM_HANDLEINPUT:
        return PG_GMHandleInput();
    case PLAYERM_HandleEvents:
        return PG_HandleEvents(cl, gad, (struct plmHandleEvents *)msg);
    case PLAYERM_Play:
        return PG_Play(cl, gad);
    case PLAYERM_Pause:
        return PG_Pause(cl, gad);
    case PLAYERM_Stop:
        return PG_Stop(cl, gad);
    case PLAYERM_Seek:
        return PG_Seek(cl, gad, (struct plmSeek *)msg);
    case PLAYERM_Refresh:
        return PG_Refresh(cl, gad, (struct gpRender *)msg);
    case PLAYERM_TogglePlayPause:
        return PG_Toggle(cl, gad);
    default:
        return DoSuperMethodA(cl, o, msg);
    }
}

/* ------------------------------------------------------------------ */
/* OM_NEW                                                              */
/* ------------------------------------------------------------------ */
static ULONG
PG_OMNew(Class *cl, struct Gadget *gad, struct opSet *ops)
{
    struct PlayerData *pd;
    struct TagItem *t;
    struct TagItem *attrs;

    gad = (struct Gadget *)DoSuperMethodA(cl, (Object *)gad, (Msg)ops);
    if (gad == NULL) {
        return 0;
    }
    pd = PG_Data(cl, gad);
    if (pd == NULL) {
        CoerceMethod(cl, (Object *)gad, OM_DISPOSE);
        return 0;
    }
    memset(pd, 0, sizeof(struct PlayerData));
    /* OM_NEW runs on the host task: it owns the engine (see PG_Defer). */
    pd->pd_HostTask = FindTask(NULL);
    pd->pd_WakeSig = (BYTE)AllocSignal(-1L);

    pd->pd_FFBase = OpenLibrary(FASTFORWARDNAME, FF_API_VERSION);
    if (pd->pd_FFBase == NULL) {
        CoerceMethod(cl, (Object *)gad, OM_DISPOSE);
        return 0;
    }
    pd->pd_Volume = 0x10000UL;
    pd->pd_FitMode = PLFM_LETTERBOX;
    pd->pd_PlayRate = FF_RATE_PLAY;
    pd->pd_LastError = FFERR_NONE;
    pd->pd_SyncToBeam = 0;

    attrs = ops->ops_AttrList;
    if (attrs != NULL) {
        while ((t = NextTagItem(&attrs)) != NULL) {
            PG_ApplyTag(pd, t->ti_Tag, t->ti_Data);
        }
    }
    {
        CONST_STRPTR srcName;
        CONST_STRPTR srcVal;

        srcName = (CONST_STRPTR)"<none>";
        srcVal  = (CONST_STRPTR)"";
        if (pd->pd_Path != NULL) {
            srcName = (CONST_STRPTR)"path";
            srcVal  = pd->pd_Path;
        } else if (pd->pd_URL != NULL) {
            srcName = (CONST_STRPTR)"url";
            srcVal  = pd->pd_URL;
        } else if (pd->pd_FileHandle != (BPTR)0) {
            srcName = (CONST_STRPTR)"file-handle";
        } else if (pd->pd_MemData != NULL) {
            srcName = (CONST_STRPTR)"memory";
        } else if (pd->pd_IOCB != NULL) {
            srcName = (CONST_STRPTR)"io-callbacks";
        }
        PG_Trace((CONST_STRPTR)"OMNew: gad=$%08lx pd=$%08lx src=%s val=%s",
            (unsigned long)gad, (unsigned long)pd,
            (unsigned long)srcName, (unsigned long)srcVal);
    }
    return (ULONG)gad;
}

/* ------------------------------------------------------------------ */
/* OM_DISPOSE                                                          */
/* ------------------------------------------------------------------ */
static void
PG_OMDispose(Class *cl, struct Gadget *gad, Msg msg)
{
    struct PlayerData *pd;

    pd = PG_Data(cl, gad);
    if (pd != NULL) {
        PG_CloseMovie(pd);
        PG_FreePath(pd);
        PG_FreeString(&pd->pd_Visual, &pd->pd_VisualLen);
        if (pd->pd_PluginDir != NULL) {
            FreeMem(pd->pd_PluginDir, pd->pd_PluginDirLen + 1);
            pd->pd_PluginDir = NULL;
        }
        /* A signal can only be freed by the task that allocated it. */
        if (pd->pd_WakeSig >= 0 && FindTask(NULL) == pd->pd_HostTask) {
            FreeSignal((LONG)pd->pd_WakeSig);
        }
        pd->pd_WakeSig = -1;
        if (pd->pd_FFBase != NULL) {
            CloseLibrary(pd->pd_FFBase);
            pd->pd_FFBase = NULL;
        }
    }
    DoSuperMethodA(cl, (Object *)gad, msg);
}

/* ------------------------------------------------------------------ */
/* OM_SET / OM_UPDATE                                                  */
/* ------------------------------------------------------------------ */
static ULONG
PG_OMSet(Class *cl, struct Gadget *gad, struct opSet *ops)
{
    struct PlayerData *pd;
    struct TagItem *t;
    struct TagItem *attrs;
    ULONG rerender;
    ULONG geom;
    ULONG superRet;

    pd = PG_Data(cl, gad);
    rerender = 0;
    geom = 0;
    attrs = ops->ops_AttrList;
    if (attrs != NULL && pd != NULL) {
        while ((t = NextTagItem(&attrs)) != NULL) {
            if (t->ti_Tag == GA_Left || t->ti_Tag == GA_Top ||
                t->ti_Tag == GA_Width || t->ti_Tag == GA_Height ||
                t->ti_Tag == PLAYER_FitMode) {
                geom = 1;
            }
            rerender |= PG_ApplyTag(pd, t->ti_Tag, t->ti_Data);
        }
    }
    superRet = DoSuperMethodA(cl, (Object *)gad, (Msg)ops);
    if (pd != NULL) {
        struct Window *opsWin;

        opsWin = (ops->ops_GInfo != NULL) ? ops->ops_GInfo->gi_Window : NULL;
        PG_Trace((CONST_STRPTR)"OMSet: pending=%ld geom=%ld gi=$%08lx win=$%08lx",
            (long)pd->pd_PendingOpen, (long)geom,
            (unsigned long)ops->ops_GInfo, (unsigned long)opsWin);
        if (pd->pd_DetachSet) {
            pd->pd_DetachSet = 0;
            PG_SetDetached(gad, pd);
        }

        /*
         * If a new PLAYER_Path arrived from the host with the gadget
         * already attached to a window, open the movie immediately.
         * This is the same process-context entry point that play.c
         * uses, so OpenFFMovieA is safe (it can task-switch for I/O
         * without deadlocking the input.device).
         */
        if (pd->pd_PendingOpen && opsWin != NULL) {
            if (PG_OpenMovie(cl, gad, pd, ops->ops_GInfo)) {
                pd->pd_Initialized = 1;
                rerender = 1;
            }
        } else if (geom && pd->pd_Movie != NULL) {
            /* May be layout.gadget on input.device: see PG_RequestTarget. */
            PG_RequestTarget(gad, pd);
        }
    }
    if (rerender) {
        return 1;
    }
    return superRet;
}

/* ------------------------------------------------------------------ */
/* OM_GET                                                              */
/* ------------------------------------------------------------------ */
static ULONG
PG_OMGet(Class *cl, struct Gadget *gad, struct opGet *opg)
{
    struct PlayerData *pd;
    struct TagItem qtags[2];

    pd = PG_Data(cl, gad);
    if (pd == NULL || opg == NULL || opg->opg_Storage == NULL) {
        return 0;
    }
    switch (opg->opg_AttrID) {
    case PLAYER_Movie:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_Movie;
        return 1;
    case PLAYER_AutoPlay:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_AutoPlay;
        return 1;
    case PLAYER_Loop:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_Loop;
        return 1;
    case PLAYER_Volume:
        *(ULONG *)opg->opg_Storage = pd->pd_Volume;
        return 1;
    case PLAYER_Mute:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_Mute;
        return 1;
    case PLAYER_PlayRate:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_PlayRate;
        return 1;
    case PLAYER_FitMode:
        *(ULONG *)opg->opg_Storage = pd->pd_FitMode;
        return 1;
    case PLAYER_Background:
        *(ULONG *)opg->opg_Storage = pd->pd_Background;
        return 1;
    case PLAYER_SyncToBeam:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_SyncToBeam;
        return 1;
    case PLAYER_Controls:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_Controls;
        return 1;
    case PLAYER_KeyFrame:
        /*
         * Legacy attribute. The gadget no longer owns a friend bitmap
         * so the closest equivalent we can hand back is the window
         * rastport's bitmap, which is what the engine's video sink is
         * currently writing into.
         */
        if (pd->pd_Window != NULL && pd->pd_Window->RPort != NULL) {
            *(ULONG *)opg->opg_Storage =
                (ULONG)pd->pd_Window->RPort->BitMap;
        } else {
            *(ULONG *)opg->opg_Storage = 0;
        }
        return 1;
    case PLAYER_VideoBox:
        *(ULONG *)opg->opg_Storage =
            (pd->pd_Movie != NULL) ? (ULONG)&pd->pd_DestBox : 0UL;
        return 1;
    case PLAYER_Detached:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_Detached;
        return 1;
    case PLAYER_SignalMask:
        {
            ULONG mask;

            mask = 0;
            if (pd->pd_Movie != NULL) {
                PG_UseFF(pd);
                mask = GetFFMovieSignalMask(pd->pd_Movie);
            }
            /* Deferred requests from input.device wake the host too. */
            if (pd->pd_WakeSig >= 0) {
                mask |= 1UL << (ULONG)pd->pd_WakeSig;
            }
            *(ULONG *)opg->opg_Storage = mask;
        }
        return 1;
    case PLAYER_LastError:
        *(ULONG *)opg->opg_Storage = (ULONG)pd->pd_LastError;
        return 1;
    case PLAYER_ReadyToPlay:
        *(ULONG *)opg->opg_Storage = (pd->pd_Movie != NULL) ? 1UL : 0UL;
        return 1;
    case PLAYER_State:
        if (pd->pd_Movie != NULL) {
            PG_UseFF(pd);
            *(ULONG *)opg->opg_Storage = GetFFMovieState(pd->pd_Movie);
        } else {
            *(ULONG *)opg->opg_Storage = FFMS_STOPPED;
        }
        return 1;
    case PLAYER_Position:
        if (pd->pd_Movie != NULL) {
            PG_UseFF(pd);
            *(ULONG *)opg->opg_Storage = PG_MovieMs(pd->pd_Movie, FALSE);
        } else {
            *(ULONG *)opg->opg_Storage = 0;
        }
        return 1;
    case PLAYER_Duration:
        if (pd->pd_Movie != NULL) {
            PG_UseFF(pd);
            *(ULONG *)opg->opg_Storage = PG_MovieMs(pd->pd_Movie, TRUE);
        } else {
            *(ULONG *)opg->opg_Storage = 0;
        }
        return 1;
    case PLAYER_Width:
    case PLAYER_Height:
    case PLAYER_HasAudio:
    case PLAYER_HasVideo:
    case PLAYER_Title:
        if (pd->pd_Movie != NULL) {
            ULONG fft;

            switch (opg->opg_AttrID) {
            case PLAYER_Width:    fft = FFMT_Width; break;
            case PLAYER_Height:   fft = FFMT_Height; break;
            case PLAYER_HasAudio: fft = FFMT_HasAudio; break;
            case PLAYER_HasVideo: fft = FFMT_HasVideo; break;
            case PLAYER_Title:    fft = FFMT_Title; break;
            default:              fft = FFMT_Width; break;
            }
            PG_UseFF(pd);
            qtags[0].ti_Tag = fft;
            qtags[0].ti_Data = (ULONG)opg->opg_Storage;
            qtags[1].ti_Tag = TAG_DONE;
            qtags[1].ti_Data = 0;
            GetFFMovieAttrsA(pd->pd_Movie, qtags);
            return 1;
        }
        *(ULONG *)opg->opg_Storage = 0;
        return 1;
    default:
        break;
    }
    return DoSuperMethod(cl, (Object *)gad, OM_GET, opg);
}

/* ------------------------------------------------------------------ */
/* GM_LAYOUT                                                            */
/*                                                                      */
/* Intuition invokes this in two contexts:                              */
/*                                                                      */
/*   1. host main thread (AddGList / RefreshGList): safe to call        */
/*      OpenFFMovieA() because Open() may task-switch for file I/O.    */
/*                                                                      */
/*   2. input.device task during an interactive resize, inside          */
/*      Forbid(): MUST NOT call OpenFFMovieA() here or the system      */
/*      deadlocks.                                                      */
/*                                                                      */
/* The pd_Initialized latch separates the two paths. After the first   */
/* successful open this method becomes a near no-op.                    */
/* ------------------------------------------------------------------ */
static ULONG
PG_GMLayout(Class *cl, struct Gadget *gad, struct gpLayout *gpl)
{
    struct PlayerData *pd;
    struct GadgetInfo *gi;

    pd = PG_Data(cl, gad);
    if (pd == NULL || gpl == NULL) {
        return 0;
    }
    gi = gpl->gpl_GInfo;
    if (gi != NULL && gi->gi_Window != NULL) {
        pd->pd_Window = gi->gi_Window;
        pd->pd_Screen = gi->gi_Window->WScreen;
        /*
         * Waiting to be attached to a new window: never from here
         * (input.device, or Intuition locks held), always via the host.
         */
        if (pd->pd_NeedAttach && pd->pd_Movie != NULL) {
            PG_Defer(pd, PGC_ATTACH);
        }
    }

    /*
     * The first GM_LAYOUT after AddGList/RefreshGList from the host's
     * main thread is the safe place to call OpenFFMovieA. After that
     * we never repeat it from GM_LAYOUT - this method may be invoked
     * from input.device during a window resize and OpenFFMovieA cannot
     * task-switch from there without deadlocking.
     */
    if (!pd->pd_Initialized && pd->pd_PendingOpen && pd->pd_Path != NULL &&
        pd->pd_Movie == NULL && gi != NULL && gi->gi_Window != NULL) {
        if (!PG_OnHost(pd)) {
            /* Resize on input.device: open from the host task instead. */
            PG_Defer(pd, PGC_OPEN);
        } else if (PG_OpenMovie(cl, gad, pd, gi)) {
            pd->pd_Initialized = 1;
        }
    }
    /*
     * layout.gadget positions its children with SetAttrs() before
     * GM_LAYOUT, but a host may also write the box directly: compare
     * with the box the destination was last computed from.
     */
    if (pd->pd_Movie != NULL &&
        (pd->pd_LayoutBox.Left != gad->LeftEdge ||
         pd->pd_LayoutBox.Top != gad->TopEdge ||
         pd->pd_LayoutBox.Width != gad->Width ||
         pd->pd_LayoutBox.Height != gad->Height)) {
        PG_RequestTarget(gad, pd);
    }
    return DoSuperMethodA(cl, (Object *)gad, (Msg)gpl);
}

/* ------------------------------------------------------------------ */
/* GM_RENDER                                                            */
/*                                                                     */
/* The gadget no longer composites video itself; the engine's video    */
/* sink writes decoded frames straight onto the host RastPort on its   */
/* decoder task. All we do here is repaint the gadget rectangle to     */
/* the configured background pen so the area looks sane before the    */
/* first frame arrives (and during seeks).                             */
/* ------------------------------------------------------------------ */
static ULONG
PG_GMRender(Class *cl, struct Gadget *gad, struct gpRender *gpr)
{
    struct PlayerData *pd;
    struct GadgetInfo *gi;

    pd = PG_Data(cl, gad);
    if (pd != NULL && gpr != NULL) {
        gi = gpr->gpr_GInfo;
        if (gi != NULL && gi->gi_Window != NULL) {
            pd->pd_Window = gi->gi_Window;
            pd->pd_Screen = gi->gi_Window->WScreen;
        }
        /*
         * Last-chance lazy open. Some hosts add the gadget with
         * AddGList() and then never SetGadgetAttrs() it; in that case
         * GM_RENDER is the first time we see a real GadgetInfo.
         */
        if (!pd->pd_Initialized && pd->pd_PendingOpen &&
            pd->pd_Path != NULL && pd->pd_Movie == NULL &&
            gi != NULL && gi->gi_Window != NULL) {
            if (PG_OpenMovie(cl, gad, pd, gi)) {
                pd->pd_Initialized = 1;
            }
        }
        PG_PaintBackground(gad, pd, gpr->gpr_RPort);
    }
    return DoSuperMethodA(cl, (Object *)gad, (Msg)gpr);
}

/* ------------------------------------------------------------------ */
/* GM_HITTEST                                                          */
/* ------------------------------------------------------------------ */
static ULONG
PG_GMHitTest(struct Gadget *gad, struct gpHitTest *gpht)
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
/* GM_HANDLEINPUT                                                       */
/* ------------------------------------------------------------------ */
static ULONG
PG_GMHandleInput(void)
{
    return GMR_NOREUSE;
}

/* ------------------------------------------------------------------ */
/* PLAYERM_HandleEvents                                                */
/* ------------------------------------------------------------------ */
static ULONG
PG_HandleEvents(Class *cl, struct Gadget *gad, struct plmHandleEvents *plm)
{
    struct PlayerData *pd;
    struct FFEvent ev;
    struct GadgetInfo *gi;
    ULONG state;
    ULONG pos;
    LONG got;

    pd = PG_Data(cl, gad);
    if (pd == NULL) {
        return 0;
    }
    gi = NULL;
    if (plm != NULL) {
        gi = plm->plm_GInfo;
    }
    got = 0;
    /* Requests deferred from input.device (PG_Defer). */
    if (PG_OnHost(pd)) {
        ULONG cmds;

        Forbid();
        cmds = pd->pd_PendingCmds;
        pd->pd_PendingCmds = 0;
        Permit();
        if (cmds != 0) {
            got = 1;
        }
        if ((cmds & PGC_OPEN) && !pd->pd_Initialized &&
            pd->pd_Movie == NULL && pd->pd_Window != NULL) {
            if (PG_OpenMovie(cl, gad, pd, gi)) {
                pd->pd_Initialized = 1;
            }
        }
        if (cmds & PGC_ATTRS) {
            PG_ApplyMovieAttrs(pd);
        }
        if ((cmds & PGC_DETACH) && pd->pd_Detached) {
            PG_DetachMovie(pd);
        }
        if ((cmds & PGC_ATTACH) || pd->pd_NeedAttach) {
            PG_RequestAttach(gad, pd);
        }
        /*
         * Retarget whenever the box differs from the one the engine
         * last got, not only on PGC_TARGET: layout.gadget resizes us on
         * input.device, and this host-side check does not depend on
         * that path reaching PG_Defer.
         */
        if ((cmds & PGC_TARGET) ||
            (pd->pd_Movie != NULL &&
             (pd->pd_LayoutBox.Left != gad->LeftEdge ||
              pd->pd_LayoutBox.Top != gad->TopEdge ||
              pd->pd_LayoutBox.Width != gad->Width ||
              pd->pd_LayoutBox.Height != gad->Height))) {
            PG_UpdateMovieTarget(gad, pd);
        }
        if (cmds & PGC_SEEK) {
            struct plmSeek sk;

            sk.MethodID = PLAYERM_Seek;
            sk.plm_Time = pd->pd_PendingSeekMs;
            sk.plm_Flags = pd->pd_PendingSeekFlags;
            PG_Seek(cl, gad, &sk);
        }
        if (cmds & PGC_PLAY) {
            PG_Play(cl, gad);
        } else if (cmds & PGC_PAUSE) {
            PG_Pause(cl, gad);
        } else if (cmds & PGC_STOP) {
            PG_Stop(cl, gad);
        } else if (cmds & PGC_TOGGLE) {
            PG_Toggle(cl, gad);
        }
    }
    if (pd->pd_Movie == NULL) {
        return (ULONG)got;
    }
    PG_UseFF(pd);
    while (PollFFMovieEvent(pd->pd_Movie, &ev) > 0) {
        got = 1;
        switch (ev.fe_Kind) {
        case FFEV_FORMAT:
            PG_UpdateVideoSize(pd);
            /* Frame size known or changed: re-apply PLAYER_FitMode. */
            PG_UpdateMovieTarget(gad, pd);
            /*
             * AspectAuto: if the host opted in, resize the window
             * so the gadget rectangle matches the video's aspect.
             * play.c does this dance by hand today (see
             * PlayResizeWindowForVideo in FastForward/Source/play);
             * by hiding it inside the gadget the host just gets
             * back a window that looks right for the clip.
             *
             * Datatype mode suppresses the resize, because the
             * datatype framework controls window geometry itself.
             */
            if (pd->pd_AspectAuto && !pd->pd_DataTypeMode &&
                pd->pd_Window != NULL && pd->pd_VidWidth > 0 &&
                pd->pd_VidHeight > 0) {
                struct Window *w;
                LONG dx;
                LONG dy;

                w = pd->pd_Window;
                dx = (LONG)pd->pd_VidWidth - (LONG)gad->Width;
                dy = (LONG)pd->pd_VidHeight - (LONG)gad->Height;
                if (dx != 0 || dy != 0) {
                    LONG newW;
                    LONG newH;

                    newW = (LONG)w->Width + dx;
                    newH = (LONG)w->Height + dy;
                    if (newW < 64) {
                        newW = 64;
                    }
                    if (newH < 32) {
                        newH = 32;
                    }
                    ChangeWindowBox(w, w->LeftEdge, w->TopEdge,
                        newW, newH);
                }
            }
            /*
             * Tell observers the new dimensions. We deliberately do
             * NOT recursively call GM_RENDER here: the engine task
             * pushes its own frames straight to the host rastport,
             * and re-entering our renderer from inside the event
             * drain was the cause of the previous play-time hang.
             */
            if (gi != NULL) {
                struct TagItem ntags[3];

                ntags[0].ti_Tag = PLAYER_Width;
                ntags[0].ti_Data = pd->pd_VidWidth;
                ntags[1].ti_Tag = PLAYER_Height;
                ntags[1].ti_Data = pd->pd_VidHeight;
                ntags[2].ti_Tag = TAG_DONE;
                ntags[2].ti_Data = 0;
                PG_NotifyAttrsA((Object *)gad, gi, ntags);
            }
            break;
        case FFEV_EOS:
            PG_NotifyState(cl, (Object *)gad, gi, pd, FFMS_FINISHED);
            if (pd->pd_Loop) {
                PG_SeekMs(pd->pd_Movie, 0UL, 0UL);
                PlayFFMovie(pd->pd_Movie);
                PG_NotifyState(cl, (Object *)gad, gi, pd, FFMS_PLAYING);
            }
            break;
        case FFEV_ERROR:
            {
                struct FFErrorInfo err;

                PG_UseFF(pd);
                memset(&err, 0, sizeof(err));
                err.ei_StructSize = sizeof(err);
                pd->pd_LastError = GetFFLastError(&err);
            }
            PG_NotifyError(cl, (Object *)gad, gi, pd);
            PG_NotifyState(cl, (Object *)gad, gi, pd, FFMS_ERROR);
            break;
        case FFEV_TAGS:
            {
                struct TagItem ntags[2];

                ntags[0].ti_Tag = PLAYER_Title;
                ntags[0].ti_Data = 0;
                ntags[1].ti_Tag = TAG_DONE;
                ntags[1].ti_Data = 0;
                PG_NotifyAttrsA((Object *)gad, gi, ntags);
            }
            break;
        default:
            break;
        }
    }
    /*
     * Once per HandleEvents tick we push position to the bound
     * controls gadget. Going through PB_Position lets the controls
     * gadget refresh its scrubber without the host having to poll.
     */
    PG_UseFF(pd);
    pos = PG_MovieMs(pd->pd_Movie, FALSE);
    state = GetFFMovieState(pd->pd_Movie);
    if (pos != pd->pd_LastPosBroadcast) {
        pd->pd_LastPosBroadcast = pos;
        PG_NotifyPosition(cl, (Object *)gad, gi, pd, pos);
    }
    if (pd->pd_Controls != NULL) {
        struct opUpdate ou;
        struct TagItem tags[2];

        tags[0].ti_Tag = PB_State;
        tags[0].ti_Data = state;
        tags[1].ti_Tag = TAG_DONE;
        tags[1].ti_Data = 0;
        ou.MethodID = OM_UPDATE;
        ou.opu_AttrList = tags;
        ou.opu_GInfo = NULL;
        ou.opu_Flags = 0;
        DoMethodA(pd->pd_Controls, (Msg)&ou);
    }
    return (ULONG)got;
}

/* ------------------------------------------------------------------ */
/* Transport helper methods                                            */
/* ------------------------------------------------------------------ */
static ULONG
PG_Play(Class *cl, struct Gadget *gad)
{
    struct PlayerData *pd;

    pd = PG_Data(cl, gad);
    if (pd != NULL && pd->pd_Movie != NULL && !PG_OnHost(pd)) {
        PG_Defer(pd, PGC_PLAY);
        return 0;
    }
    if (pd != NULL && pd->pd_Movie != NULL) {
        PG_UseFF(pd);
        PlayFFMovie(pd->pd_Movie);
        PG_NotifyState(cl, (Object *)gad, NULL, pd, FFMS_PLAYING);
    }
    return 0;
}

static ULONG
PG_Pause(Class *cl, struct Gadget *gad)
{
    struct PlayerData *pd;

    pd = PG_Data(cl, gad);
    if (pd != NULL && pd->pd_Movie != NULL && !PG_OnHost(pd)) {
        PG_Defer(pd, PGC_PAUSE);
        return 0;
    }
    if (pd != NULL && pd->pd_Movie != NULL) {
        PG_UseFF(pd);
        PauseFFMovie(pd->pd_Movie);
        PG_NotifyState(cl, (Object *)gad, NULL, pd, FFMS_PAUSED);
    }
    return 0;
}

static ULONG
PG_Stop(Class *cl, struct Gadget *gad)
{
    struct PlayerData *pd;

    pd = PG_Data(cl, gad);
    if (pd != NULL && pd->pd_Movie != NULL && !PG_OnHost(pd)) {
        PG_Defer(pd, PGC_STOP);
        return 0;
    }
    if (pd != NULL && pd->pd_Movie != NULL) {
        PG_UseFF(pd);
        StopFFMovie(pd->pd_Movie);
        PG_NotifyState(cl, (Object *)gad, NULL, pd, FFMS_STOPPED);
    }
    return 0;
}

static ULONG
PG_Seek(Class *cl, struct Gadget *gad, struct plmSeek *plm)
{
    struct PlayerData *pd;

    pd = PG_Data(cl, gad);
    if (pd != NULL && pd->pd_Movie != NULL && plm != NULL &&
        !PG_OnHost(pd)) {
        pd->pd_PendingSeekMs = plm->plm_Time;
        pd->pd_PendingSeekFlags = plm->plm_Flags;
        PG_Defer(pd, PGC_SEEK);
        return 0;
    }
    if (pd != NULL && pd->pd_Movie != NULL && plm != NULL) {
        PG_UseFF(pd);
        PG_SeekMs(pd->pd_Movie, plm->plm_Time, plm->plm_Flags);
        PG_NotifyPosition(cl, (Object *)gad, NULL, pd, plm->plm_Time);
    }
    return 0;
}

static ULONG
PG_Refresh(Class *cl, struct Gadget *gad, struct gpRender *gpr)
{
    struct PlayerData *pd;

    pd = PG_Data(cl, gad);
    if (pd != NULL && gpr != NULL && gpr->gpr_RPort != NULL) {
        PG_PaintBackground(gad, pd, gpr->gpr_RPort);
    }
    return 0;
}

static ULONG
PG_Toggle(Class *cl, struct Gadget *gad)
{
    struct PlayerData *pd;
    ULONG state;

    pd = PG_Data(cl, gad);
    if (pd == NULL || pd->pd_Movie == NULL) {
        return 0;
    }
    if (!PG_OnHost(pd)) {
        PG_Defer(pd, PGC_TOGGLE);
        return 0;
    }
    PG_UseFF(pd);
    state = GetFFMovieState(pd->pd_Movie);
    if (state == FFMS_PLAYING) {
        PauseFFMovie(pd->pd_Movie);
        PG_NotifyState(cl, (Object *)gad, NULL, pd, FFMS_PAUSED);
    } else {
        PlayFFMovie(pd->pd_Movie);
        PG_NotifyState(cl, (Object *)gad, NULL, pd, FFMS_PLAYING);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Class registrar - called from _UserLibInit below                    */
/* ------------------------------------------------------------------ */
Class *
PlayerCreateClass(void)
{
    Class *cl;

    cl = MakeClass(PLAYERCLASS, GADGETCLASS, NULL,
        (ULONG)sizeof(struct PlayerData), 0);
    if (cl != NULL) {
        cl->cl_Dispatcher.h_Entry = (ULONG (*)())PlayerDispatcher;
        AddClass(cl);
    }
    return cl;
}

/* ------------------------------------------------------------------ */
/* Library auto-init entry points                                       */
/*                                                                      */
/* Plain C calling convention on purpose - see the long comment at the */
/* top of this file and in ClassLib.c. ClassLib.c's LibInit passes     */
/* mybase via the C stack, and inside this function SAS/C is free to  */
/* use A6 for every inline OpenLibrary() / CloseLibrary() call. The    */
/* alternative (`REG(a6, mybase)`) deadlocked OpenLibrary on the live */
/* PlayerDemo run; do not reintroduce it.                              */
/* ------------------------------------------------------------------ */
struct ClassLibrary * SAVEDS
_UserLibInit(struct ClassLibrary *mybase)
{
    SysBase = *((struct ExecBase **)4);

    IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", WANTED_LIBVER);
    GfxBase = (struct GfxBase *)OpenLibrary("graphics.library", WANTED_LIBVER);
    UtilityBase = OpenLibrary("utility.library", WANTED_LIBVER);
    /* Optional (diagnostics go through fastforward.library now). */
    DOSBase = (struct DosLibrary *)OpenLibrary("dos.library", 36);

    if (IntuitionBase == NULL || GfxBase == NULL || UtilityBase == NULL) {
        _UserLibCleanup(mybase);
        return NULL;
    }

    /*
     * No engine work here. LibInit runs inside OpenLibrary() and
     * LibExpunge under Forbid(), so neither may scan plugins (DOS,
     * LoadSeg) or close the engine's plugin registry. Each gadget
     * opens fastforward.library in OM_NEW and scans plugins on its
     * host task before the first OpenFFMovieA (PG_EnsurePlugins).
     */
    PlayerClass = PlayerCreateClass();
    if (PlayerClass == NULL) {
        _UserLibCleanup(mybase);
        return NULL;
    }
    mybase->cl_Class = PlayerClass;

    /*
     * Register the companion playback.gadget class. Failure is not
     * fatal - apps that don't need the controls keep working - so we
     * fall through and report success either way.
     */
    PlaybackClass = PlaybackCreateClass();
    return mybase;
}

struct ClassLibrary * SAVEDS
_UserLibCleanup(struct ClassLibrary *mybase)
{
    /*
     * Refuse while either class has objects or subclasses, BEFORE
     * freeing either: freeing playback.gadget and then finding
     * player.gadget busy left live controls on a removed class.
     */
    if ((PlayerClass != NULL && (PlayerClass->cl_ObjectCount != 0 ||
            PlayerClass->cl_SubclassCount != 0)) ||
        (PlaybackClass != NULL && (PlaybackClass->cl_ObjectCount != 0 ||
            PlaybackClass->cl_SubclassCount != 0))) {
        return NULL;
    }
    if (PlaybackClass != NULL) {
        if (!PlaybackDeleteClass(PlaybackClass)) {
            return NULL;
        }
        PlaybackClass = NULL;
    }
    if (PlayerClass != NULL) {
        RemoveClass(PlayerClass);
        if (!FreeClass(PlayerClass)) {
            AddClass(PlayerClass);
            return NULL;
        }
        PlayerClass = NULL;
        mybase->cl_Class = NULL;
    }
    /* The engine is opened per object (OM_NEW), never here. */
    FastForwardBase = NULL;
    if (UtilityBase != NULL) {
        CloseLibrary(UtilityBase);
        UtilityBase = NULL;
    }
    if (GfxBase != NULL) {
        CloseLibrary((struct Library *)GfxBase);
        GfxBase = NULL;
    }
    if (IntuitionBase != NULL) {
        CloseLibrary((struct Library *)IntuitionBase);
        IntuitionBase = NULL;
    }
    if (DOSBase != NULL) {
        CloseLibrary((struct Library *)DOSBase);
        DOSBase = NULL;
    }
    return mybase;
}

/*
 * _GetEngine IS an LVO: Exec puts the class library base in A6 before
 * calling through the FuncTab in ClassLib.c, so the REG(a6, ...) form
 * is correct here. The body only reads a global and returns - no
 * inline library calls - so the A6/SysBase clobber we worry about in
 * _UserLibInit cannot occur.
 */
Class *HOOKCALL
_GetEngine(REG(a6, struct ClassLibrary *mybase))
{
    (void)mybase;
    return PlayerClass;
}
