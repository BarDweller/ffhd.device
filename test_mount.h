#ifndef AMIGAVIEWER_H
#define AMIGAVIEWER_H

#include <exec/types.h>
#include <graphics/copper.h>
#include <graphics/gfxbase.h>
#include <graphics/videocontrol.h>
#include <graphics/view.h>
#include <hardware/cia.h>
#include <hardware/custom.h>
#include <libraries/dos.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>

#include "support/gcc8_c_support.h"

// Global state declared in amigaviewer.c
extern struct ExecBase *SysBase;
extern struct DosLibrary *DOSBase;

void CleanUp(void);

#endif
