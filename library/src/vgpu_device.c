/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_device.c -- part of vividus.library, included by vgpu.c (see there): the device: PCI, the BAR5 fix, virtio start-up or takeover of a live device, settings. */

/* ---- device ------------------------------------------------------------------------------ */

struct VCap {
    int present;
    uint8 bar, id;
    uint32 offset, notifyMult, length;
};

static int resetDevice(volatile uint8 *cc) {
    wr8(cc + CC_STATUS, 0);
    for (int i = 0; i < 100; i++) {
        if (rd8(cc + CC_STATUS) == 0) {
            return 1;
        }
        sleepTick();
    }
    return 0;
}

static int setUpQueue(void) {
    volatile uint8 *cc = base->common;
    wr16le(cc + CC_QSELECT, 0);
    uint16 max = rd16le(cc + CC_QSIZE);
    if (max < QSIZE) {
        LOG(0, "control queue too small (%lu)\n", (uint32)max);
        return 0;
    }
    memset(base->ring, 0, RING_BYTES);
    for (int i = 0; i < QSIZE; i++) {
        base->nextDesc[i] = (uint16)((i + 1) % QSIZE);
        base->slot[i] = NULL;
    }
    base->freeHead = 0;
    base->numFree = QSIZE;
    base->availIdx = base->lastUsed = 0;
    base->scanFlight = 0; /* (their answers never come) */
    base->notifyPending = 0;
    put16(base->avail, base->pollMode ? 1 : 0); /* VIRTQ_AVAIL_F_NO_INTERRUPT in poll mode */
    wr16le(cc + CC_QSIZE, QSIZE);
    wr16le(cc + CC_QMSIX, 0xFFFF);
    uint16 noff = rd16le(cc + CC_QNOTIFYOFF);
    wr32le(cc + CC_QDESC, base->ringPhys + RING_DESC);
    wr32le(cc + CC_QDESC + 4, 0);
    wr32le(cc + CC_QDRIVER, base->ringPhys + RING_AVAIL);
    wr32le(cc + CC_QDRIVER + 4, 0);
    wr32le(cc + CC_QDEVICE, base->ringPhys + RING_USED);
    wr32le(cc + CC_QDEVICE + 4, 0);
    base->qnotify = base->notify + noff * base->notifyMult;
    wr16le(cc + CC_QENABLE, 1);
    return 1;
}

/* Removes contexts and resources a previous session left on the host (after a warm reboot the
   device is still live). Mutex held. */
static void removeLeftovers(void) {
    uint8 req[HDR + 8];
    uint32 n = 0, saved = base->debug;
    base->debug = 0; /* the misses are expected */
    for (uint32 c = 1; c <= MAX_CTX; c++) {
        header(req, CMD_CTX_DESTROY, c);
        simpleCmd(req, HDR); /* not counted: QEMU answers OK for any context (1.20) */
    }
    uint32 gap = 0;
    for (uint32 id = 1; id < BACKED_FIRST && gap < LEFTOVER_GAP; id++) {
        header(req, CMD_RESOURCE_UNREF, 0);
        put32(req + HDR, id);
        put32(req + HDR + 4, 0);
        if (simpleCmd(req, HDR + 8) == VGPU_OK) {
            n++;
            gap = 0;
        } else {
            gap++;
        }
    }
    for (uint32 id = BACKED_FIRST; id < MAX_RES; id++) { /* all of these: what blobs back, then the blobs */
        header(req, CMD_RESOURCE_UNREF, 0);
        put32(req + HDR, id);
        put32(req + HDR + 4, 0);
        if (simpleCmd(req, HDR + 8) == VGPU_OK) {
            n++;
        }
    }
    base->debug = saved;
    base->hostErrors = 0;
    base->lastHostError = 0;
    base->leftovers = n;
    LOG(1, "takeover: removed %lu leftover resources\n", n);
}

/* 1.15: sends a command that creates resource id (RESOURCE_CREATE_3D or _BLOB). If the host
   already has a resource of that id, a previous session left it there and the takeover's scan
   did not reach it (it stops after LEFTOVER_GAP unknown ids, and ids are not always dense: a
   resource made while a large block below it was in use stays above a gap once the block is
   freed). Every id this library does not hold is such a leftover (nothing else on the guest
   talks to the device), so it is removed and the command sent again. Before 1.15 every later
   create picked the same lowest free id and failed (and QEMU 11.0.1 crashed soon after).
   Mutex held. */
static int createCmd(uint8 *req, uint32 len, uint32 id) {
    uint32 errors = base->hostErrors, last = base->lastHostError;
    int rc = simpleCmd(req, len);
    if (rc != VGPU_ERR_HOST || base->lastHostError != RESP_ERR_INVALID_RESOURCE_ID) {
        return rc;
    }
    uint8 unref[HDR + 8];
    header(unref, CMD_RESOURCE_UNREF, 0);
    put32(unref + HDR, id);
    put32(unref + HDR + 4, 0);
    if (simpleCmd(unref, HDR + 8) != VGPU_OK || (rc = simpleCmd(req, len)) != VGPU_OK) {
        return rc == VGPU_OK ? VGPU_ERR_HOST : rc;
    }
    base->hostErrors = errors; /* handled: not a host error */
    base->lastHostError = last;
    base->leftovers++;
    LOG(1, "removed leftover resource %lu (left on the host by an earlier session)\n", id);
    return VGPU_OK;
}

/* 1.28: GetVar needs a process; the first callers can be the display driver's tasks (its init and
   flush tasks open sessions and start the device). From those the settings are left for the next
   process (review 12-13, B L2) */
static int isProcess(void) { return IExec->FindTask(NULL)->tc_Node.ln_Type == NT_PROCESS; }

static int32 readEnvNum(CONST_STRPTR name, int32 dflt) {
    char buf[12];
    if (IDOS && isProcess() && IDOS->GetVar(name, buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0) {
        int32 v = 0;
        for (char *c = buf; *c >= '0' && *c <= '9'; c++) {
            v = v * 10 + (*c - '0');
        }
        return v;
    }
    return dflt;
}

static int readEnvFlag(CONST_STRPTR name) {
    char buf[8];
    if (IDOS && isProcess() && IDOS->GetVar(name, buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0) {
        return buf[0] - '0';
    }
    return -1;
}

/* 1.23: ENV:Vividus/YieldMs (stalled wait time before a short sleep, 0: never; default 20) and
   ENV:Vividus/YieldUs (that sleep; default 1000) */
static void readYieldSettings(void) {
    int32 ms = readEnvNum("Vividus/YieldMs", 20);
    base->yieldAfterUs = ms <= 0 ? 0 : (uint32)(ms > 1000 ? 1000 : ms) * 1000;
    int32 us = readEnvNum("Vividus/YieldUs", 1000);
    base->yieldUs = us < 1 ? 1 : us > 20000 ? 20000 : (uint32)us;
}

/* 1.26: ENV:Vividus/GpuClut 0: the display driver converts 8-bit screens on the AmigaOS CPU
   (vividus.chip 1.34 reads the share; not set or anything else: the host GPU draws them, as
   since vividus.chip 1.31). flag: readEnvFlag's value. */
static void clutSetting(int flag, const char *from) {
    uint32 cpu = flag == 0;
    if (cpu != base->share.clutCpu) {
        base->share.clutCpu = cpu;
        LOG(1, "8-bit screens: %s (ENV:Vividus/GpuClut, read %s)\n", cpu ? "the AmigaOS CPU converts them" : "host GPU",
            from);
    }
}

/* The ENV:Vividus/ settings (needs DOS and a process: from a task they wait for the next
   OpenSession of a process, 1.28). */
static void readSettings(void) {
    if (!isProcess()) {
        base->settingsSkipped = 1;
        return;
    }
    base->settingsSkipped = 0;
    int d = readEnvFlag("Vividus/Debug");
    base->debug = d < 0 ? 0 : (uint32)d;
    base->pollMode = readEnvFlag("Vividus/Poll") == 1;
    base->pollWhy = base->pollMode ? VGPU_WHY_SETTING : VGPU_WHY_NONE;
    base->nudge = readEnvFlag("Vividus/Nudge") != 0;
    int32 nu = readEnvNum("Vividus/NudgeUs", 1000); /* 1.20: 100 us to 100 ms (0 made every wait a busy loop) */
    base->nudgeUs = nu < 100 ? 100 : nu > 100000 ? 100000 : (uint32)nu;
    base->syncPresent = readEnvFlag("Vividus/SyncPresent") == 1;
    base->noDirect = readEnvFlag("Vividus/Direct") == 0;
    readYieldSettings();
    clutSetting(readEnvFlag("Vividus/GpuClut"), "when DOS started"); /* 1.26 */
}

/* The settings that may change while running, read again for each new session (DOS needed). */
static void readSessionSettings(void) {
    if (IDOS && base->settingsSkipped) {
        readSettings(); /* 1.28: left by a task at boot (a no-op from a task again) */
    }
    if (IDOS && isProcess()) {
        int d = readEnvFlag("Vividus/Debug");
        base->debug = d < 0 ? 0 : (uint32)d;
        base->syncPresent = readEnvFlag("Vividus/SyncPresent") == 1;
        base->noDirect = readEnvFlag("Vividus/Direct") == 0;
        readYieldSettings(); /* 1.23 */
        base->nudge = readEnvFlag("Vividus/Nudge") != 0; /* 1.18: also when set after the boot */
        base->noDefer = readEnvFlag("Vividus/DeferNotify") == 0;
        base->noDeferDamage = readEnvFlag("Vividus/AsyncDamage") == 0;
        /* 1.22: ENV:Vividus/ComposeHz: the compositor copies a GL window into the screen at
           most this often (0: after every frame); not set: from the display (damageGap) */
        int32 hz = readEnvNum("Vividus/ComposeHz", -1);
        base->damageGapSet = hz >= 0;
        base->damageGapUs = hz <= 0 ? 0 : 1000000 / (uint32)(hz > 1000 ? 1000 : hz);
        int m = readEnvFlag("Vividus/DirectMode");
        base->directMode = m < 0 ? 0 : m;
        base->cacheOps = readEnvFlag("Vividus/CacheOps") == 1;
        base->ramOnly = readEnvFlag("Vividus/PresentRam") == 1;
        base->noOffscreen = readEnvFlag("Vividus/Offscreen") == 0;
        base->noReadback = readEnvFlag("Vividus/Readback") == 0;
        int gp = readEnvFlag("Vividus/GpuPresent");
        base->noGpuPresent = gp == 0; /* on by default (asynchronous where the driver waits) */
        base->noGpuDirect = readEnvFlag("Vividus/GpuDirect") != 1; /* 1.24: off unless 1 (presentDirect) */
        base->syncGpuPresent = gp == 2;
        clutSetting(readEnvFlag("Vividus/GpuClut"), "at OpenSession"); /* 1.26 */
    }
}

/* 1.26: the settings process. vividus.chip shows its screens long before a program opens a
   session (where the other settings are read again), and its tasks cannot read ENV: (GetVar is
   for processes only). So a process of the library's own, "vividus settings", reads
   ENV:Vividus/GpuClut for it: at its start, at each new scanout (settingsKick, from SetScanout:
   a screen opened, closed or brought to the front), and whenever the variable changes:
   dos.library's NotifyVar calls our hook in the process that changed it (SetEnv, UnSetEnv),
   which only signals ours. It is started at the first new scanout once dos.library is there
   (CreateNewProc may be called from a task, such as the driver's flush task), waits otherwise,
   and stays as long as the library (the driver keeps it open; lm_Expunge leaves the library
   while it runs). Requesters are off (NP_WindowPtr -1): early at boot ENV: may not be there yet;
   the next scanout reads it again. */
static uint32 setHookFunc(struct Hook *h, APTR userdata, CONST_STRPTR name) {
    struct Task *t = base->setProc;
    if (t) {
        IExec->Signal(t, base->setSig);
    }
    return 0;
}

static int32 settingsMain(STRPTR args, int32 len, struct ExecBase *sysBase) {
    struct DOSIFace *dos = base->setDOS;
    BYTE sig = IExec->AllocSignal(-1);
    uint32 mask = sig >= 0 ? 1UL << sig : SIGBREAKF_CTRL_F;
    IExec->Forbid();
    base->setSig = mask;
    base->setProc = IExec->FindTask(NULL);
    IExec->Permit();
    base->setHook.h_Entry = (HOOKFUNC)setHookFunc;
    int notify = dos->NotifyVar("Vividus/GpuClut", &base->setHook, NV_ADD_NOTIFY, NULL);
    LOG(1, "settings process started (ENV:Vividus/GpuClut %s)\n",
        notify ? "followed as it changes" : "read at each new scanout only: no NotifyVar");
    for (;;) {
        char buf[8];
        int flag = dos->GetVar("Vividus/GpuClut", buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0 ? buf[0] - '0' : -1;
        clutSetting(flag, "by the settings process");
        IExec->Wait(mask);
    }
    return 0;
}

/* SetScanout's: the settings process reads ENV:Vividus/GpuClut again (it is started the first
   time dos.library is there) */
static void settingsKick(void) {
    struct Task *t = base->setProc;
    if (t) {
        IExec->Signal(t, base->setSig);
        return;
    }
    IExec->Forbid();
    int tried = base->setTried;
    struct Library *db = NULL;
    if (!tried) {
        struct Node *n = IExec->FindName(&((struct ExecBase *)IExec->Data.LibBase)->LibList, "dos.library");
        if (n) {
            base->setTried = 1;
            db = (struct Library *)n;
        }
    }
    IExec->Permit();
    if (db == NULL || (db = IExec->OpenLibrary("dos.library", 53)) == NULL) {
        return;
    }
    struct DOSIFace *dos = (struct DOSIFace *)IExec->GetInterface(db, "main", 1, NULL);
    struct Process *p = NULL;
    if (dos) {
        base->setDOSBase = db;
        base->setDOS = dos;
        p = dos->CreateNewProcTags(NP_Entry, settingsMain, NP_Name, "vividus settings", NP_Priority, 1, NP_Child, FALSE,
                                   NP_StackSize, 16384, NP_Input, ZERO, NP_Output, ZERO, NP_CloseInput, FALSE,
                                   NP_CloseOutput, FALSE, NP_WindowPtr, (APTR)-1, TAG_DONE);
    }
    if (p == NULL) {
        IExec->DebugPrintF("[vividus.library] no settings process: ENV:Vividus/GpuClut is read at OpenSession only\n");
        if (dos) {
            IExec->DropInterface((struct Interface *)dos);
        }
        IExec->CloseLibrary(db);
        base->setDOS = NULL;
        base->setDOSBase = NULL;
    }
}

static void addResetCallback(void);

/* 1.20: undoes what a start that failed had set up. permanent: the device is missing or in a
   state this library cannot use (no new try until the library is loaded again); else (memory)
   the next OpenSession tries again. Mutex held. */
static void stopDevice(void);
static int startFailed(int rc, int permanent) {
    stopDevice();
    base->common = base->notify = base->isr = base->devcfg = NULL;
    base->broken = permanent;
    return rc;
}

/* Finds and starts the device (once; tasks that come meanwhile wait). Mutex held. */
static int startDeviceNow(void);
static int startDevice(void) {
    /* 1.20: startDeviceNow waits for the host with the mutex released (capsets, the takeover's
       scan): a session opened meanwhile could create resources the scan then removed, or find
       the capsets not read yet */
    while (base->starting) {
        IExec->MutexRelease(base->mutex);
        sleepTick();
        IExec->MutexObtain(base->mutex);
    }
    if (base->ready) {
        return VGPU_OK;
    }
    if (base->broken) {
        return VGPU_ERR_NODEVICE;
    }
    base->starting = 1;
    int rc = startDeviceNow();
    base->starting = 0;
    return rc;
}

static int startDeviceNow(void) {
    lateLibs();
    if (IDOS && isProcess()) {
        readSettings();
    } else {
        /* boot, before DOS: defaults; ENV: is read once DOS runs (lateLibs). 1.28: also when a
           plain task starts the device (the display driver's), the next process reads them */
        base->debug = 0;
        base->pollMode = 0;
        base->nudge = 1;
        base->nudgeUs = 1000;
        base->syncPresent = 0;
        base->yieldAfterUs = 20000; /* readYieldSettings' defaults */
        base->yieldUs = 1000;
        base->settingsSkipped = IDOS != NULL;
    }

    struct PCIDevice *dev =
        IPCI->FindDeviceTags(FDT_VendorID, VIRTIO_VENDOR, FDT_DeviceID, VIRTIO_GPU_ID, TAG_DONE);
    if (dev == NULL) {
        LOG(0, "no virtio-gpu (1af4:1050)\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    base->pci = dev;
    if (!dev->Lock(PCI_LOCK_EXCLUSIVE)) {
        LOG(0, "the device is locked by someone else\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    base->locked = 1;

    struct VCap caps[CAP_MAX];
    memset(caps, 0, sizeof(caps));
    uint8 ptr = dev->ReadConfigByte(PCI_CAPABILITY_LIST) & 0xFC;
    for (int i = 0; ptr != 0 && i < 48; i++) {
        uint8 id = dev->ReadConfigByte(ptr), next = dev->ReadConfigByte(ptr + 1) & 0xFC;
        if (id == PCI_CAPABILITYID_VENDOR) {
            uint8 type = dev->ReadConfigByte(ptr + 3);
            uint8 capId = dev->ReadConfigByte(ptr + 5);
            if (type < CAP_MAX && !caps[type].present && (type != CAP_SHM || capId == 1 /* host visible */)) {
                caps[type].present = 1;
                caps[type].bar = dev->ReadConfigByte(ptr + 4);
                caps[type].id = capId;
                caps[type].offset = dev->ReadConfigLong(ptr + 8);
                caps[type].length = dev->ReadConfigLong(ptr + 12);
                caps[type].notifyMult = type == CAP_NOTIFY ? dev->ReadConfigLong(ptr + 16) : 0;
            }
        }
        ptr = next;
    }
    if (!caps[CAP_COMMON].present || !caps[CAP_NOTIFY].present || !caps[CAP_ISR].present) {
        LOG(0, "no virtio 1.x capabilities\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    int bar = caps[CAP_COMMON].bar;
    /* AmigaOS leaves the upper half of the 64-bit BAR at 0xffffffff */
    uint32 lo = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * bar);
    uint16 cmd = dev->ReadConfigWord(PCI_COMMAND);
    if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64 &&
        dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1)) != 0) {
        dev->WriteConfigWord(PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
        dev->WriteConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1), 0);
    }
    /* 1.9: the host-visible memory BAR (QEMU hostmem=) is 64-bit too: same fix */
    if (caps[CAP_SHM].present && caps[CAP_SHM].bar != bar && caps[CAP_SHM].bar < 5) {
        uint32 hb = caps[CAP_SHM].bar;
        uint32 hlo = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * hb);
        if ((hlo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64 &&
            dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * (hb + 1)) != 0) {
            dev->WriteConfigWord(PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
            dev->WriteConfigLong(PCI_BASE_ADDRESS_0 + 4 * (hb + 1), 0);
        }
    }
    /* INTx stays off until our interrupt server is in and the device's pending interrupt is
       cleared (1.5): after a warm reboot the device may still hold its line from before, and
       the interrupt controller can still have the line unmasked from the earlier boot; with
       no server to read the ISR the interrupt would repeat forever (seen with the display
       driver at boot) */
    dev->WriteConfigWord(PCI_COMMAND, cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | 0x0400 /* INTx off */);
    uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * bar) & PCI_BASE_ADDRESS_MEM_MASK;
    struct PCIResourceRange *rr = dev->GetResourceRange(bar);
    uint32 virt = 0;
    if (rr != NULL) {
        if (rr->Physical == phys) {
            virt = rr->BaseAddress;
        }
        dev->FreeResourceRange(rr);
    }
    if (virt == 0) {
        LOG(0, "no CPU mapping for BAR%ld at 0x%08lx\n", (int32)bar, phys);
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    volatile uint8 *win = (volatile uint8 *)virt;
    base->common = win + caps[CAP_COMMON].offset;
    base->notify = win + caps[CAP_NOTIFY].offset;
    base->notifyMult = caps[CAP_NOTIFY].notifyMult;
    base->isr = win + caps[CAP_ISR].offset;
    base->devcfg = caps[CAP_DEVICE].present ? win + caps[CAP_DEVICE].offset : NULL;
    base->hostmem = NULL;
    base->hostmemSize = 0;
    if (caps[CAP_SHM].present) {
        uint32 hb = caps[CAP_SHM].bar;
        uint32 hphys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * hb) & PCI_BASE_ADDRESS_MEM_MASK;
        struct PCIResourceRange *hr = dev->GetResourceRange(hb);
        if (hr != NULL) {
            if (hr->Physical == hphys && hr->Size >= caps[CAP_SHM].offset + caps[CAP_SHM].length) {
                base->hostmem = (uint8 *)hr->BaseAddress + caps[CAP_SHM].offset;
                base->hostmemSize = caps[CAP_SHM].length;
            }
            dev->FreeResourceRange(hr);
        }
        LOG(1, "host-visible memory: BAR%ld, %lu MB at %p\n", (int32)hb, base->hostmemSize >> 20, base->hostmem);
    }
    volatile uint8 *cc = base->common;

    wr32le(cc + CC_DFSELECT, 0);
    uint32 dlo = rd32le(cc + CC_DF);
    wr32le(cc + CC_DFSELECT, 1);
    uint32 dhi = rd32le(cc + CC_DF);
    base->offeredLo = dlo;
    base->offeredHi = dhi;
    if (!(dlo & (1 << F_VIRGL)) || !(dhi & (1 << F_VERSION_1))) {
        LOG(0, "no virgl (3D) on this virtio-gpu\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }

    base->ring = allocDma(RING_BYTES, TRUE);
    uint32 rn = base->ring ? IExec->StartDMA(base->ring, RING_BYTES, 0) : 0;
    base->ringMapped = rn != 0;
    if (rn != 1) {
        return startFailed(VGPU_ERR_NOMEM, 0); /* tried again by the next OpenSession (1.20) */
    }
    struct DMAEntry e;
    IExec->GetDMAList(base->ring, RING_BYTES, 0, &e);
    base->ringPhys = (uint32)e.PhysicalAddress;
    base->desc = base->ring + RING_DESC;
    base->avail = base->ring + RING_AVAIL;
    base->used = base->ring + RING_USED;

    /* Interrupts first, so the first commands can already use them. */
    base->irqNum = dev->MapInterrupt();
    if (!base->pollMode) {
        base->irq.is_Node.ln_Type = NT_INTERRUPT;
        base->irq.is_Node.ln_Pri = 0;
        base->irq.is_Node.ln_Name = (STRPTR)LIBNAME;
        base->irq.is_Data = base;
        base->irq.is_Code = (VOID(*)())irqHandler;
        base->irqAdded = IExec->AddIntServer(base->irqNum, &base->irq);
        if (!base->irqAdded) {
            LOG(0, "no interrupt server on %lu: polling\n", base->irqNum);
            base->pollMode = 1;
            base->pollWhy = VGPU_WHY_NOINTSERVER;
        }
    }
    rd8(base->isr); /* clears what is pending from before */
    if (!base->pollMode) {
        dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) & ~0x0400 /* INTx on */);
    }

    uint8 st = rd8(cc + CC_STATUS);
    wr32le(cc + CC_GFSELECT, 1);
    uint32 ghi = rd32le(cc + CC_GF);
    if (st != 0 && (st & ST_DRIVER_OK) && !(st & (ST_NEEDS_RESET | ST_FAILED)) && (ghi & (1 << F_RING_RESET))) {
        /* Taken over from an earlier session (OS4's reboot does not reset the device): reset only
           the control queue. A device reset can deadlock QEMU (up to 11.2 at least). */
        wr16le(cc + CC_QSELECT, 0);
        wr16le(cc + CC_QRESET, 1);
        int ok = 0; /* the field reads 1 while the reset runs, 0 when it is done (QEMU: at once) */
        for (int i = 0; i < 100 && !ok; i++) {
            ok = rd16le(cc + CC_QRESET) == 0;
            if (!ok) {
                sleepTick();
            }
        }
        if (!ok || !setUpQueue()) {
            LOG(0, "queue reset failed\n");
            return startFailed(VGPU_ERR_NODEVICE, 1);
        }
        rd8(base->isr);
        wr32le(cc + CC_GFSELECT, 0); /* the features the earlier start negotiated */
        uint32 gf = rd32le(cc + CC_GF);
        base->edid = (gf >> F_EDID) & 1;
        base->blob = base->hostmem && ((gf >> F_RESOURCE_BLOB) & 1);
        base->ringReset = 1;
        base->started = 2;
        base->ready = 1; /* other tasks wait in startDevice until the takeover is done (1.20) */
        addResetCallback();
        LOG(1, "took over the live device (status 0x%02lx)\n", (uint32)st);
        removeLeftovers();
    } else {
        if (st != 0) {
            LOG(0, "device live without RING_RESET (status 0x%02lx): full reset, QEMU may hang\n", (uint32)st);
            if (!resetDevice(cc)) {
                return startFailed(VGPU_ERR_NODEVICE, 1);
            }
            base->started = 3;
        } else {
            base->started = 1;
        }
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE);
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER);
        wr32le(cc + CC_GFSELECT, 0);
        uint32 blobBit = base->hostmem ? (dlo & (1 << F_RESOURCE_BLOB)) : 0;
        wr32le(cc + CC_GF, (1 << F_VIRGL) | (dlo & (1 << F_EDID)) | blobBit);
        base->edid = (dlo >> F_EDID) & 1;
        base->blob = blobBit != 0;
        wr32le(cc + CC_GFSELECT, 1);
        wr32le(cc + CC_GF, (1 << F_VERSION_1) | (dhi & (1 << F_RING_RESET)));
        base->ringReset = (dhi >> F_RING_RESET) & 1;
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK);
        if (!(rd8(cc + CC_STATUS) & ST_FEATURES_OK) || !setUpQueue()) {
            LOG(0, "feature negotiation failed\n");
            wr8(cc + CC_STATUS, rd8(cc + CC_STATUS) | ST_FAILED); /* 1.20: the driver gives up */
            return startFailed(VGPU_ERR_NODEVICE, 1);
        }
        rd8(base->isr);
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK | ST_DRIVER_OK);
        base->ready = 1;
        addResetCallback();
        LOG(1, "device started (features 0x%08lx%08lx)\n", ghi, dlo);
    }

    /* Capability sets, kept for GetCaps. */
    uint32 ncap = base->devcfg ? rd32le(base->devcfg + 12) : 0;
    for (uint32 i = 0; i < ncap && base->numCaps < MAX_CAPSETS; i++) {
        uint8 req[HDR + 8], resp[HDR + 16];
        header(req, CMD_GET_CAPSET_INFO, 0);
        put32(req + HDR, i);
        put32(req + HDR + 4, 0);
        struct Req *r = newReq(HDR + 8, HDR + 16);
        if (r == NULL) {
            break;
        }
        memcpy(r->buf, req, HDR + 8);
        if (commandSync(r, resp, sizeof(resp)) != RESP_OK_CAPSET_INFO) {
            continue;
        }
        struct Capset *c = &base->caps[base->numCaps];
        c->id = get32(resp + HDR);
        c->version = get32(resp + HDR + 4);
        c->size = get32(resp + HDR + 8);
        if (c->size == 0 || c->size > 65536) {
            continue;
        }
        c->data = IExec->AllocVecTags(c->size + HDR, AVT_ClearWithValue, 0, TAG_DONE);
        r = newReq(HDR + 8, HDR + c->size);
        if (c->data == NULL || r == NULL) {
            if (c->data) {
                IExec->FreeVec(c->data); /* 1.20: was left allocated */
                c->data = NULL;
            }
            if (r) {
                discardReq(r);
            }
            break;
        }
        header(r->buf, CMD_GET_CAPSET, 0);
        put32(r->buf + HDR, c->id);
        put32(r->buf + HDR + 4, c->version);
        if (commandSync(r, c->data, HDR + c->size) == RESP_OK_CAPSET) {
            memcpy(c->data, c->data + HDR, c->size);
            base->numCaps++;
            LOG(1, "capset %lu version %lu, %lu bytes\n", c->id, c->version, c->size);
        } else {
            IExec->FreeVec(c->data);
            c->data = NULL;
        }
    }
    return VGPU_OK;
}

/* At expunge: leave the device live for a takeover, but make it forget our rings. */
/* A warm reboot (ColdReboot on QEMU's AmigaOne is a software reboot) leaves the device live,
   and commands still queued complete after it: its interrupt line would be held at the next
   boot, before any driver of the device runs, and the interrupt repeats forever (seen with
   the display driver). At the reboot: INTx off (PCI command bit 10) and the pending status
   cleared, after the device has answered all requests in flight. The next start switches
   INTx on once its interrupt server is in. (1.5) */
static uint32 resetCallback(APTR ctx, struct ExecBase *sysBase, APTR data) {
    /* first let the device answer everything it was given: answers arriving after the
       reboot would be written into our ring's memory, which then belongs to someone else
       (the display driver keeps commands in flight all the time) */
    if (base->used) {
        if (base->notifyPending && base->qnotify) {
            NOTIFY(NT_DEFER); /* 1.20: a held notify: else the device never sees that request */
        }
        for (uint32 i = 0; i < 20000000 && get16(base->used + 2) != base->availIdx; i++) {
        }
    }
    if (base->pci) {
        base->pci->WriteConfigWord(PCI_COMMAND, base->pci->ReadConfigWord(PCI_COMMAND) | 0x0400);
    }
    if (base->isr) {
        rd8(base->isr);
    }
    return 0;
}

static void addResetCallback(void) {
    if (!base->resetAdded) {
        base->resetCb.is_Node.ln_Type = NT_INTERRUPT;
        base->resetCb.is_Node.ln_Pri = 0;
        base->resetCb.is_Node.ln_Name = (STRPTR)LIBNAME;
        base->resetCb.is_Data = base;
        base->resetCb.is_Code = (VOID(*)())resetCallback;
        base->resetAdded = IExec->AddResetCallback(&base->resetCb);
    }
}

static void stopDevice(void) {
    if (base->resetAdded) {
        IExec->RemResetCallback(&base->resetCb);
        base->resetAdded = 0;
    }
    int ringFree = 1;
    if (base->ready && base->common) {
        wr32le(base->common + CC_GFSELECT, 1);
        if (rd32le(base->common + CC_GF) & (1 << F_RING_RESET)) {
            wr16le(base->common + CC_QSELECT, 0);
            wr16le(base->common + CC_QRESET, 1);
            for (int i = 0; i < 100 && rd16le(base->common + CC_QRESET) != 0; i++) {
                sleepTick();
            }
        } else if (base->used) {
            /* 1.20: no queue reset: the device keeps the ring, so let it answer what it was given
               first (its answers are written into the ring's memory); a ring it may still write
               is not freed */
            if (base->notifyPending && base->qnotify) {
                NOTIFY(NT_DEFER);
            }
            uint64 end = usNow() + 1000000;
            while (get16(base->used + 2) != base->availIdx && usNow() < end) {
                sleepTick();
            }
            ringFree = get16(base->used + 2) == base->availIdx;
        }
    }
    if (base->pci && base->irqAdded) {
        /* 1.20: INTx off before the server goes (the line may be shared and level-triggered: an
           interrupt nobody acknowledges would repeat); the next start switches it on again */
        base->pci->WriteConfigWord(PCI_COMMAND, base->pci->ReadConfigWord(PCI_COMMAND) | 0x0400);
        if (base->isr) {
            rd8(base->isr);
        }
    }
    if (base->irqAdded) {
        IExec->RemIntServer(base->irqNum, &base->irq);
        base->irqAdded = 0;
    }
    if (base->ring) {
        if (ringFree) {
            if (base->ringMapped) {
                IExec->EndDMA(base->ring, RING_BYTES, 0);
            }
            IExec->FreeVec(base->ring);
        } else {
            LOG(0, "expunge: the device still holds requests; its ring is left allocated\n");
        }
        base->ring = NULL;
        base->used = NULL;
        base->desc = base->avail = base->qnotify = NULL;
        base->ringMapped = 0;
    }
    for (uint32 i = 0; i < base->numCaps; i++) {
        IExec->FreeVec(base->caps[i].data);
        base->caps[i].data = NULL;
    }
    base->numCaps = 0;
    if (base->pci) {
        if (base->locked) {
            base->pci->Unlock();
            base->locked = 0;
        }
        IPCI->FreeDevice(base->pci);
        base->pci = NULL;
    }
    base->ready = 0;
}
