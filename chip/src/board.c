/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * board.c -- gets vividus.chip loaded for the virtio-gpu.
 *
 * PCIGraphics.card only knows the cards in its own table. A resident of ours (priority 65,
 * before graphics.library at 63) finds the virtio-gpu (1AF4:1050), starts PCIGraphics.card
 * early and hooks two of its methods (the technique of RadeonRX.chip's RXCardPatch):
 *   FindCard (main interface offset 76): when PCIGraphics.card finds no further card of its
 *     own, the virtio-gpu becomes the next board (its PCIDevice at BoardInfo+1630).
 *   InitBoard (offset 80): for that board, open vividus.chip and call its HardwareInit
 *     (first method of its main interface) ourselves.
 * PCIGraphics.card's cardDesc object must never be called (short vtable).
 */
#include "vgc.h"
#include <proto/exec.h>

static const char boardName[] __attribute__((used)) = "VividusBoard";
/* the same version as the library: typed by hand, it stayed at 1.27 in 1.28-1.31 */
static const char boardId[] __attribute__((used)) = "$VER: VividusBoard " VGC_VERSTRING "\r\n";

struct Patch {
    struct PCIDevice *pci;
    APTR origFindCard, origInitBoard;
    int injected;
};
static struct Patch *patch;

typedef BOOL (*CardFunc)(struct Interface *, struct BoardInfo *);
typedef APTR (*HwInitFunc)(struct Interface *, struct BoardInfo *, APTR);

static BOOL hookFindCard(struct Interface *Self, struct BoardInfo *bi) {
    BOOL found = ((CardFunc)patch->origFindCard)(Self, bi);
    if (found) {
        return found; /* one of PCIGraphics.card's own cards (sm501, Radeon, ...) */
    }
    if (!patch->injected && patch->pci) {
        patch->injected = 1;
        BI_AT(bi, BI_PCIDEVICEPTR, struct PCIDevice *) = patch->pci;
        bi->BoardName = (STRPTR)VGC_BOARDNAME;
        return TRUE;
    }
    return FALSE;
}

static BOOL hookInitBoard(struct Interface *Self, struct BoardInfo *bi) {
    struct ExecIFace *IExec = vgc_MainIExec();
    if (patch->pci == NULL || BI_AT(bi, BI_PCIDEVICEPTR, struct PCIDevice *) != patch->pci) {
        return ((CardFunc)patch->origInitBoard)(Self, bi);
    }
    struct Library *chip = IExec->OpenLibrary(VGC_NAME, 0);
    if (chip == NULL) {
        struct Resident *r = IExec->FindResident(VGC_NAME);
        if (r) {
            IExec->InitResident(r, 0);
            chip = IExec->OpenLibrary(VGC_NAME, 0);
        }
    }
    if (chip == NULL) {
        IExec->DebugPrintF("[vividus.chip] cannot open %s\n", VGC_NAME);
        return FALSE;
    }
    /* graphics.library shows these names; PCIGraphics.card's own InitBoard would set them */
    bi->CardBase = Self->Data.LibBase;
    bi->ChipBase = chip;
    struct Interface *ci = IExec->GetInterface(chip, "main", 1, NULL);
    if (ci == NULL) {
        bi->ChipBase = NULL;
        IExec->CloseLibrary(chip);
        return FALSE;
    }
    /* HardwareInit: first method after Obtain/Release/Expunge/Clone (offset 76) */
    APTR ok = ((HwInitFunc)((APTR *)ci)[76 / 4])(ci, bi, NULL);
    IExec->DropInterface(ci);
    return ok != NULL; /* the chip library stays open */
}

static APTR boardInit(void) {
    struct ExecIFace *IExec = vgc_MainIExec();
    struct Library *expansion = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI = expansion ? (struct PCIIFace *)IExec->GetInterface(expansion, "pci", 1, NULL) : NULL;
    if (IPCI == NULL) {
        return NULL;
    }
    struct PCIDevice *pci = IPCI->FindDeviceTags(FDT_VendorID, 0x1AF4, FDT_DeviceID, 0x1050, TAG_DONE);
    if (pci == NULL) {
        IExec->DebugPrintF("[vividus.chip] no virtio-gpu: nothing to do\n");
        return NULL; /* expansion.library stays open: harmless */
    }
    patch = IExec->AllocVecTags(sizeof(*patch), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    struct Resident *pg = IExec->FindResident("PCIGraphics.card");
    if (patch == NULL || pg == NULL) {
        IExec->DebugPrintF("[vividus.chip] PCIGraphics.card not in the Kickstart\n");
        return NULL;
    }
    patch->pci = pci;
    /* PCIGraphics.card is normally started by graphics.library: start it now */
    IExec->InitResident(pg, 0);
    struct Library *pgLib = IExec->OpenLibrary("PCIGraphics.card", 0);
    struct Interface *pgi = pgLib ? IExec->GetInterface(pgLib, "main", 1, NULL) : NULL;
    if (pgi == NULL) {
        IExec->DebugPrintF("[vividus.chip] cannot open PCIGraphics.card\n");
        return NULL;
    }
    patch->origFindCard = ((APTR *)pgi)[76 / 4];
    patch->origInitBoard = ((APTR *)pgi)[80 / 4];
    IExec->SetMethod(pgi, 76, (APTR)hookFindCard);
    IExec->SetMethod(pgi, 80, (APTR)hookInitBoard);
    IExec->DropInterface(pgi); /* the library stays open: the hooks live in its interface */
    IExec->DebugPrintF("[vividus.chip] board hooks installed (virtio-gpu %p)\n", pci);
    return (APTR)1;
}

static const struct Resident boardRes __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&boardRes, (APTR)(&boardRes + 1), RTF_NATIVE | RTF_COLDSTART, 1,
    NT_RESOURCE,   65, (STRPTR)boardName, (STRPTR)boardId, (APTR)boardInit};
