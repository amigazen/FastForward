/*
 * gst.c - Global Symbol Table seed for player.gadget
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <graphics/gfxbase.h>
#include <graphics/gfx.h>
#include <intuition/intuition.h>
#include <intuition/intuitionbase.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <intuition/cghooks.h>
#include <utility/tagitem.h>

#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/utility.h>
#include <proto/dos.h>

#include <libraries/fastforward.h>
#include <libraries/ffplugin.h>
#include <proto/fastforward.h>

#include "CompilerSpecific.h"
#include "Debug.h"
#include "PlayerGClass.h"
#include "PlaybackGClass.h"
