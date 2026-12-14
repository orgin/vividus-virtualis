/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * lib.c -- the vividus.chip library: its resident (started on demand by board.c's
 * InitBoard hook) and its "main" interface, whose first method is HardwareInit
 * (FindCard + InitCard in one, as OS4's chip drivers have it).
 */
#include "vgc.h"
#include <proto/exec.h>

static const char chipName[] __attribute__((used)) = VGC_NAME;
static const char chipId[] __attribute__((used)) = "$VER: vividus.chip " VGC_VERSTRING "\r\n";

struct ExecIFace *g_IExec;

/* PCIGraphics.card adds bi->HardInterrupt to the interrupt chain once HardwareInit succeeds:
   it must be a valid node with code. The device's interrupt belongs to vividus.library. */
static ULONG irqNop(void) { return 0; }

static APTR hardwareInit(struct Interface *Self, struct BoardInfo *bi, APTR cardDesc) {
    (void)Self;
    (void)cardDesc; /* never call it */
    bi->HardInterrupt.is_Node.ln_Type = NT_INTERRUPT;
    bi->HardInterrupt.is_Node.ln_Pri = 0;
    bi->HardInterrupt.is_Node.ln_Name = (STRPTR)VGC_BOARDNAME;
    bi->HardInterrupt.is_Data = bi;
    bi->HardInterrupt.is_Code = (VOID (*)())irqNop;
    return vgc_InitBoard(bi) ? (APTR)TRUE : NULL;
}

static uint32 lmObtain(struct LibraryManagerInterface *Self) { return ++Self->Data.RefCount; }
static uint32 lmRelease(struct LibraryManagerInterface *Self) { return --Self->Data.RefCount; }
static struct Library *lmOpen(struct LibraryManagerInterface *Self, uint32 version) {
    struct Library *lib = Self->Data.LibBase;
    lib->lib_OpenCnt++;
    lib->lib_Flags &= ~LIBF_DELEXP;
    return lib;
}
static BPTR lmClose(struct LibraryManagerInterface *Self) {
    Self->Data.LibBase->lib_OpenCnt--;
    return 0;
}
static BPTR lmExpunge(struct LibraryManagerInterface *Self) { return 0; } /* never: the board uses it */

static const APTR lmVectors[] = {(APTR)lmObtain, (APTR)lmRelease, NULL, NULL, (APTR)lmOpen,
                                 (APTR)lmClose,  (APTR)lmExpunge, NULL, (APTR)-1};
static const struct TagItem lmTags[] = {
    {MIT_Name, (Tag) "__library"}, {MIT_VectorTable, (Tag)lmVectors}, {MIT_Version, 1}, {TAG_DONE, 0}};

static uint32 mObtain(struct Interface *Self) { return ++Self->Data.RefCount; }
static uint32 mRelease(struct Interface *Self) { return --Self->Data.RefCount; }
static const APTR mainVectors[] = {(APTR)mObtain, (APTR)mRelease, NULL, NULL, (APTR)hardwareInit, (APTR)-1};
static const struct TagItem mainTags[] = {
    {MIT_Name, (Tag) "main"}, {MIT_VectorTable, (Tag)mainVectors}, {MIT_Version, 1}, {TAG_DONE, 0}};
static const CONST_APTR interfaces[] = {lmTags, mainTags, NULL};

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec) {
    g_IExec = iexec;
    g_vgc = NULL; /* data survives a warm reboot (Kickstart image restarted, not reloaded) */
    vgc_ComposeReset();
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Name = (STRPTR)chipName;
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = VGC_VERSION;
    lib->lib_Revision = VGC_REVISION;
    lib->lib_IdString = (STRPTR)chipId;
    return lib;
}

static const struct TagItem createTags[] = {{CLT_DataSize, sizeof(struct Library)},
                                            {CLT_InitFunc, (Tag)libInit},
                                            {CLT_Interfaces, (Tag)interfaces},
                                            {CLT_NoLegacyIFace, TRUE},
                                            {TAG_DONE, 0}};

static const struct Resident chipRes __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&chipRes, (APTR)(&chipRes + 1), RTF_NATIVE | RTF_AUTOINIT, 1,
    NT_LIBRARY,    -128, (STRPTR)chipName, (STRPTR)chipId, (APTR)createTags};

/* not a program */
int32 _start(void) { return 20; }
