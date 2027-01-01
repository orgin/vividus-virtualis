/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_queue.c -- part of vividus.library, included by vgpu.c (see there): memory, the used ring (interrupts) and requests: descriptor chains, waits, batches. */

/* ---- memory ------------------------------------------------------------------------------ */

static void *allocDma(uint32 size, int contiguous) {
    return IExec->AllocVecTags(size, AVT_Type, MEMF_SHARED, AVT_Lock, TRUE, AVT_Contiguous, contiguous,
                               AVT_Alignment, 64, AVT_ClearWithValue, 0, TAG_DONE);
}

/* ---- the used ring (interrupt or task with interrupts off) ------------------------------- */

static void processUsed(void) {
    if (base->used == NULL) {
        return;
    }
    for (uint16 idx = get16(base->used + 2); base->lastUsed != idx; idx = get16(base->used + 2)) {
        /* 1.29: the entries are read only after the index (virtio asks for a read barrier here;
           on an ARM64 host the device's writes could otherwise be seen out of order; review
           12-13, C L5) */
        __asm__ volatile("sync" ::: "memory");
        while (base->lastUsed != idx) {
            uint32 id = get32(base->used + 4 + 8 * (base->lastUsed % QSIZE));
            base->lastUsed++;
            struct Req *r = id < QSIZE ? base->slot[id] : NULL;
            if (r == NULL) {
                continue;
            }
            base->slot[id] = NULL;
            if (r->fence > base->doneFence) {
                base->doneFence = r->fence; /* QEMU retires fences in order */
            }
            if (r->scan) {
                r->scan = 0;
                base->scanFlight--;
            }
            r->done = 1;
            if (r->waiter) {
                IExec->Signal(r->waiter, r->sigmask);
            }
        }
    }
    for (int i = 0; i < MAX_WAITERS; i++) {
        if (base->waitTask[i]) {
            IExec->Signal(base->waitTask[i], base->waitMask[i]);
        }
    }
}

static uint32 irqHandler(APTR ctx, struct ExecBase *sysBase, APTR data) {
    if (base->isr == NULL) {
        return 0;
    }
#ifdef VGPU_NOTIFY_TIMING
    uint64 t0 = base->tbSpeed ? readTB() : 0;
#endif
    uint8 isr = rd8(base->isr); /* reading clears it */
#ifdef VGPU_NOTIFY_TIMING
    if (base->tbSpeed) {
        uint64 dt = readTB() - t0;
        base->isrReads++;
        base->isrTb += dt;
        base->isrSlow += dt > base->tbSpeed / 20000; /* over 50 us */
    }
#endif
    if (isr & 3) {
        base->irqCount++;
        processUsed();
    }
    return 0; /* the line may be shared: let the other servers run too */
}

/* The device's used index moved past what processUsed has taken (read without Disable: a
   stale answer only means one more look) */
static int usedChanged(void) {
    return base->used != NULL && base->lastUsed != get16(base->used + 2);
}

/* 1.17: only when the device has answered something new. Otherwise processUsed finds nothing,
   and Disable and Enable are two system calls, slow under emulation (reap() polls before
   every request and after every wait). A stale "nothing new" only means the interrupt, or the
   next look, takes the answer. */
static void poll(void) {
    if (!usedChanged()) {
        return;
    }
    IExec->Disable();
    processUsed();
    IExec->Enable();
}

/* Libraries that are not there yet when the library starts at boot from the Kickstart (1.5:
   the display driver opens it during graphics.library's own start-up, before DOS): each is
   opened on first use, and only once it is in the system's list, so nothing tries to load
   from disk before DOS runs. */
static struct Library *openIfThere(CONST_STRPTR name, uint32 version) {
    struct ExecBase *eb = (struct ExecBase *)IExec->Data.LibBase;
    IExec->Forbid();
    struct Node *n = IExec->FindName(&eb->LibList, name);
    IExec->Permit();
    return n ? IExec->OpenLibrary(name, version) : NULL;
}

static void readSettings(void);

static void lateLibs(void) {
    if (ITimer == NULL) {
        /* timer.device is resident and never expunged: its interface for GetUpTime, without
           an I/O request */
        IExec->Forbid();
        struct Library *tb = (struct Library *)IExec->FindName(
            &((struct ExecBase *)IExec->Data.LibBase)->DeviceList, "timer.device");
        ITimer = tb ? (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL) : NULL;
        if (ITimer && ITimer->GetUpTime == NULL) {
            /* at boot timer.device can be in the list before its interface is filled in
               (a warm reboot showed it: a call through the NULL vector); try again later */
            IExec->DropInterface((struct Interface *)ITimer);
            ITimer = NULL;
        }
        IExec->Permit();
    }
    if (IDOS == NULL && (DOSBase = openIfThere("dos.library", 53)) != NULL) {
        IDOS = (struct DOSIFace *)IExec->GetInterface(DOSBase, "main", 1, NULL);
        /* the device started before DOS: settings now (1.28: from a task, readSettings leaves
           them for the next OpenSession of a process) */
        if (IDOS && base->ready) {
            readSettings();
        }
    }
    if (IGraphics == NULL && (GfxBase = openIfThere("graphics.library", 54)) != NULL) {
        IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL);
    }
    if (IIntuition == NULL && (IntuitionBase = openIfThere("intuition.library", 50)) != NULL) {
        IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL);
    }
    if (ILayers == NULL && (LayersBase = openIfThere("layers.library", 50)) != NULL) {
        ILayers = (struct LayersIFace *)IExec->GetInterface(LayersBase, "main", 1, NULL);
    }
    if (IUtility == NULL && (UtilityBase = openIfThere("utility.library", 50)) != NULL) {
        IUtility = (struct UtilityIFace *)IExec->GetInterface(UtilityBase, "main", 1, NULL);
    }
}

static uint64 upTime(void) {
    struct TimeVal tv;
    ITimer->GetUpTime(&tv);
    return (uint64)tv.Seconds * 1000000 + tv.Microseconds;
}

/* The CPU's time base (user mode may read it); the upper word twice, for a carry between */
static uint64 readTB(void) {
    uint32 hi, lo, hi2;
    do {
        __asm__ volatile("mftbu %0" : "=r"(hi));
        __asm__ volatile("mftb %0" : "=r"(lo));
        __asm__ volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64)hi << 32) | lo;
}

static uint64 tbToUs(uint64 tb) {
    return tb / base->tbSpeed * 1000000 + tb % base->tbSpeed * 1000000 / base->tbSpeed;
}

/* Tells the device that the control queue has new requests. Under TCG the write takes QEMU's
   big lock, which its main thread holds while it runs the commands before (virgl, the display):
   the whole guest CPU waits here then. -DVGPU_NOTIFY_TIMING (test builds) times it. */
#ifdef VGPU_NOTIFY_TIMING
static uint32 ntCount, ntN[NT_SITES], ntSlow[NT_SITES];
static uint64 ntTb[NT_SITES];
static void notifyDev(int site) {
    uint64 t0 = base->tbSpeed ? readTB() : 0;
    base->notifyPending = 0; /* a notify covers every request in the ring */
    wr16le(base->qnotify, 0);
    if (base->tbSpeed) {
        uint64 dt = readTB() - t0;
        ntN[site]++;
        ntTb[site] += dt;
        ntSlow[site] += tbToUs(dt) > 50;
        if (site == NT_QUEUE || site == NT_BATCH) {
            uint32 k = base->ntKind < 6 ? base->ntKind : 5;
            base->kN[k]++;
            base->kTb[k] += dt;
            base->kSlow[k] += tbToUs(dt) > 50;
        }
        static uint32 nextPrint = 500;
        if (++ntCount >= nextPrint && site != NT_DEFER) { /* NT_DEFER: maybe in the interrupt */
            nextPrint = ntCount + 500;
            IExec->DebugPrintF("[vividus.library] notify kinds (count us slow): flush %lu %lu %lu scanxfer %lu %lu %lu "
                               "xfer %lu %lu %lu glsubmit %lu %lu %lu present %lu %lu %lu other %lu %lu %lu dmg %lu %lu %lu tb %lu\n",
                               base->kN[0], (uint32)tbToUs(base->kTb[0]), base->kSlow[0], base->kN[1],
                               (uint32)tbToUs(base->kTb[1]), base->kSlow[1], base->kN[2], (uint32)tbToUs(base->kTb[2]),
                               base->kSlow[2], base->kN[3], (uint32)tbToUs(base->kTb[3]), base->kSlow[3], base->kN[4],
                               (uint32)tbToUs(base->kTb[4]), base->kSlow[4], base->kN[5], (uint32)tbToUs(base->kTb[5]),
                               base->kSlow[5], base->damagesDeferred, base->damagesDropped, base->damagesMerged,
                               (uint32)(readTB() / (base->tbSpeed / 1000)));
            IExec->DebugPrintF("[vividus.library] notify sites (count us slow): queue %lu %lu %lu full %lu %lu %lu "
                               "nudge %lu %lu %lu batch %lu %lu %lu defer %lu %lu %lu held %lu forflush %lu isr %lu %lu %lu irqs %lu "
                               "tb %lu\n",
                               ntN[0], (uint32)tbToUs(ntTb[0]), ntSlow[0], ntN[1], (uint32)tbToUs(ntTb[1]), ntSlow[1],
                               ntN[2], (uint32)tbToUs(ntTb[2]), ntSlow[2], ntN[3], (uint32)tbToUs(ntTb[3]), ntSlow[3],
                               ntN[4], (uint32)tbToUs(ntTb[4]), ntSlow[4], 0UL, base->heldForFlush,
                               base->isrReads, (uint32)tbToUs(base->isrTb), base->isrSlow, base->irqCount,
                               (uint32)(readTB() / (base->tbSpeed / 1000)));
        }
    }
}
#else
static void notifyDev(void) {
    base->notifyPending = 0; /* a notify covers every request in the ring */
    wr16le(base->qnotify, 0);
}
#endif

/* 1.18: under TCG every guest access to a device register takes QEMU's big lock, which QEMU's
   main thread holds while it runs the device's commands: a notify meanwhile stops the whole
   guest CPU until they are done. The board's screen update is a transfer into the scanout
   (about 1 ms of the main thread for a 960x624 window) and then a flush: the flush's notify
   waited for the transfer, 1.5-1.7 ms each, 7% of the guest's time with a 3D game. So the
   transfer's notify is held (notifyPending) and the flush's notify sends both; if no flush
   follows, the next request or a wait sends it. ENV:Vividus/DeferNotify=0 turns it off.
   Mutex held. */
static void kick(int site) {
    if (base->holdForFlush) {
        base->notifyPending = 1;
        base->heldForFlush++;
        return;
    }
    NOTIFY(site);
}

/* Microseconds since boot (timer.device's GetUpTime clock).
   1.17: from the CPU's time base instead of a GetUpTime call each time: GetUpTime is a system
   call, slow under emulation, and every wait reads the clock in each round of its spin. Set up
   once against GetUpTime (the same clock, so the values do not jump) and checked against it
   once a second later; an unknown speed or a time base more than 1% off keeps GetUpTime.
   1.19: only on CPU families with the classic mftb/mftbu instructions (603/604, 750, 74xx, e300,
   PA6T: QEMU's AmigaOne and Pegasos II). Book E cores (the Sam460ex's 460EX, e500, e5500) read
   the time base differently; there GetUpTime is kept, as before 1.17. */
static uint64 usNow(void) {
    if (ITimer == NULL) {
        lateLibs();
    }
    if (ITimer == NULL) {
        /* boot, before timer.device: a stand-in clock that only moves forward */
        static uint64 fake;
        return fake += 50;
    }
    if (base->tbState > 0) {
        uint64 us = base->up0 + tbToUs(readTB() - base->tb0);
        if (base->tbState == 1 && us - base->up0 >= 1000000) {
            uint64 up = upTime(), a = us - base->up0, b = up - base->up0;
            if ((a > b ? a - b : b - a) > b / 100) {
                base->tbState = -1;
                LOG(1, "time base (%lu Hz) does not match GetUpTime: %lu against %lu us; GetUpTime kept\n",
                    (uint32)base->tbSpeed, (uint32)a, (uint32)b);
                return up;
            }
            base->tbState = 2;
            LOG(2, "time base %lu Hz: %lu us against GetUpTime's %lu\n", (uint32)base->tbSpeed, (uint32)a, (uint32)b);
        }
        return us;
    }
    if (base->tbState == 0) {
        uint64 speed = 0;
        IExec->Forbid();
        if (base->tbState == 0) {
            uint32 family = CPUFAMILY_UNKNOWN;
            IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, GCIT_Family, &family, TAG_DONE);
            int classic = family == CPUFAMILY_60X || family == CPUFAMILY_7X0 || family == CPUFAMILY_74XX ||
                          family == CPUFAMILY_E300 || family == CPUFAMILY_PA6T;
            base->cpuFamily = family;
            if (classic && speed >= 1000000 && speed <= 10000000000ULL) {
                base->tbSpeed = speed;
                base->up0 = upTime();
                base->tb0 = readTB();
                base->tbState = 1;
            } else {
                base->tbState = -1;
                LOG(1, "CPU family %lu, time base %lu Hz: the clock stays GetUpTime\n", family, (uint32)speed);
            }
        }
        IExec->Permit();
        if (base->tbState > 0) {
            return usNow();
        }
    }
    return upTime();
}

/* About one tick (20 ms): Delay() once DOS runs; before that (boot) a busy wait. */
static void sleepTick(void) {
    if (IDOS) {
        IDOS->Delay(1);
        return;
    }
    if (ITimer) {
        const uint64 end = usNow() + 20000;
        while (usNow() < end) {
        }
        return;
    }
    for (volatile uint32 i = 0; i < 2000000; i++) {
    }
}

/* 1.20: the timer requests of waitUntil, opened once and reused (each wait allocated a port and
   a request and opened and closed timer.device: slow calls under emulation, on every fence and
   present wait). A slot's port signals the task that holds the slot, with a signal of its own. */
static struct TimerSlot *timerGet(void) {
    int n = sizeof(base->timers) / sizeof(base->timers[0]);
    IExec->Forbid();
    for (int i = 0; i < n; i++) {
        struct TimerSlot *t = &base->timers[i];
        if (t->tr && !t->used) {
            t->used = 1;
            IExec->Permit();
            return t;
        }
    }
    int freeSlot = -1;
    for (int i = 0; i < n && freeSlot < 0; i++) {
        if (base->timers[i].tr == NULL && !base->timers[i].used) {
            freeSlot = i;
            base->timers[i].used = 1; /* reserved while it is opened */
        }
    }
    IExec->Permit();
    if (freeSlot < 0) {
        return NULL; /* all in use: the caller opens one for itself */
    }
    struct TimerSlot *t = &base->timers[freeSlot];
    t->port = IExec->AllocSysObjectTags(ASOT_PORT, ASOPORT_AllocSig, FALSE, ASOPORT_Action, PA_IGNORE, TAG_DONE);
    t->tr = t->port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                ASOIOR_ReplyPort, t->port, TAG_DONE)
                    : NULL;
    if (t->tr == NULL || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)t->tr, 0) != 0) {
        if (t->tr) {
            IExec->FreeSysObject(ASOT_IOREQUEST, t->tr);
        }
        if (t->port) {
            IExec->FreeSysObject(ASOT_PORT, t->port);
        }
        t->tr = NULL;
        t->port = NULL;
        IExec->Forbid();
        t->used = 0;
        IExec->Permit();
        return NULL;
    }
    return t;
}

static void timerPut(struct TimerSlot *t) {
    IExec->Forbid();
    t->used = 0;
    IExec->Permit();
}

static void timersFree(void) {
    for (uint32 i = 0; i < sizeof(base->timers) / sizeof(base->timers[0]); i++) {
        struct TimerSlot *t = &base->timers[i];
        if (t->tr) {
            IExec->CloseDevice((struct IORequest *)t->tr);
            IExec->FreeSysObject(ASOT_IOREQUEST, t->tr);
            IExec->FreeSysObject(ASOT_PORT, t->port);
        }
        t->tr = NULL;
        t->port = NULL;
        t->used = 0;
    }
}

/* The fence the device has finished (written by the interrupt: a 64-bit value is two loads on
   this CPU, so read until two reads agree) */
static uint64 doneNow(void) {
    uint64 a, b;
    do {
        a = base->doneFence;
        b = base->doneFence;
    } while (a != b);
    return a;
}

/* Waits (task context, mutex NOT held) until cond() is true, or timeoutMs has passed (< 0: no
   limit). First polls a few times (the host often answers within microseconds), then sleeps on
   sig (the interrupt) and a timer.device request.
   Nudge: QEMU before 11.0 signals fences only when it polls virglrenderer, which it does after
   every queue notify and otherwise every 10 ms. While waiting, a notify every millisecond makes
   it poll (cuts a fence wait from ~22 ms to about a millisecond). QEMU 11 signals fences at
   once and just ignores the empty notify. ENV:Vividus/Nudge = 0 turns it off.
   1.20: the first nudge only after one timer step without an answer: under TCG each notify
   takes QEMU's big lock, and with QEMU 11 nearly every wait ends within that step. */
/* 1.23: sleeps once for base->yieldUs (timer.device), so that lower priorities run */
static void yieldOnce(void) {
    struct TimerSlot *ts = timerGet();
    if (ts == NULL) {
        return;
    }
    BYTE bit = IExec->AllocSignal(-1);
    if (bit < 0) {
        timerPut(ts);
        return;
    }
    struct TimeRequest *tr = ts->tr;
    struct MsgPort *port = ts->port;
    port->mp_SigTask = IExec->FindTask(NULL);
    port->mp_SigBit = bit;
    port->mp_Flags = PA_SIGNAL;
    tr->Request.io_Command = TR_ADDREQUEST;
    tr->Time.Seconds = base->yieldUs / 1000000;
    tr->Time.Microseconds = base->yieldUs % 1000000;
    IExec->DoIO((struct IORequest *)tr);
    port->mp_Flags = PA_IGNORE;
    port->mp_SigTask = NULL;
    IExec->SetSignal(0, 1UL << bit);
    IExec->FreeSignal(bit);
    timerPut(ts);
}

/* 1.23: a wait that got its answer without sleeping. A wait that nevertheless took longer than
   the spin means the vCPU was stalled in it: under TCG, stock QEMU takes its big lock for every
   exception entry and return of the guest CPU (AmigaOS's system calls are exceptions) and for
   the queue notify, and while QEMU's main thread holds that lock (rendering, a fullscreen GL
   program's scanout: ~90% of its time) each such step waits for it. The host has answered by
   the time the CPU runs again, so a GL program that presents back to back never sleeps, and
   no task below its priority got any CPU (fullscreen Seascape: Echo at priority -1 or -2 no
   answer in 60 s, a screen-mode change by IPrefs hung). Such stalled time, counted since the
   task last slept here, makes it sleep once briefly when it reaches base->yieldAfterUs and
   another task is ready to run. Waits that sleep (normal: the host takes longer than the
   spin) start the count again. */
/* the task's slot in the table (a few waiting tasks at once: a GL program, the display
   driver's tasks); an unknown task takes the slot with the least time. No lock: a race only
   puts two tasks' times together or starts one again. */
static uint32 unsleptSlot(struct Task *me) {
    uint32 k = 0;
    for (uint32 i = 0; i < 4; i++) {
        if (base->unsleptTask[i] == me) {
            return i;
        }
        if (base->unsleptUs[i] < base->unsleptUs[k]) {
            k = i;
        }
    }
    base->unsleptTask[k] = me;
    base->unsleptUs[k] = 0;
    return k;
}

static void noteUnslept(uint64 t0) {
    if (base->yieldAfterUs == 0) {
        return;
    }
    uint64 d = usNow() - t0;
    if (d <= SPIN_US) {
        return;
    }
    uint32 k = unsleptSlot(IExec->FindTask(NULL));
    base->unsleptUs[k] += d;
    if (base->unsleptUs[k] >= base->yieldAfterUs) {
        base->unsleptUs[k] = 0;
        /* only when another task than idle.task (-128, always ready) is ready to run: the
           list is sorted by priority (read without Forbid: a stale answer only skips or makes
           one short sleep). A fullscreen program alone loses nothing. */
        struct Node *top = ((struct ExecBase *)IExec->Data.LibBase)->TaskReady.lh_Head;
        if (top->ln_Succ == NULL || top->ln_Pri <= -128) {
            return;
        }
        if (base->yields++ == 0) {
            LOG(1, "waits answered only after stalls: a short sleep after each %lu us of them\n", base->yieldAfterUs);
        }
        yieldOnce();
    }
}

static int waitUntil(int (*cond)(void *), void *arg, uint32 sigmask, int32 timeoutMs) {
    const uint64 t0 = usNow();
    /* spin briefly (the host often answers within microseconds); under emulation each round is
       slow, so the limit is time, not rounds (1.2 spun 50 rounds: up to 14 ms of busy CPU) */
    const uint64 spinEnd = usNow() + SPIN_US;
    for (int spin = 0; spin < 20000; spin++) {
        if (cond(arg)) {
            if (timeoutMs != 0) {
                noteUnslept(t0);
            }
            return 1;
        }
        /* 1.13: poll() only when the device has answered something new: Disable and Enable
           are system calls, slow under emulation, and the interrupt does the work anyway.
           Rounds are cheap now, so the spin is limited by time (up to 1.12 the 50 rounds,
           each with a poll, took about SPIN_US; 50 cheap ones end within microseconds and
           every short wait went to the timer) */
        if (spin == 0 || usedChanged()) {
            poll();
        }
        if (cond(arg)) {
            if (timeoutMs != 0) {
                noteUnslept(t0);
            }
            return 1;
        }
        if (timeoutMs == 0) {
            return 0;
        }
        if (usNow() >= spinEnd) {
            break;
        }
    }
    struct TimerSlot *ts = timerGet(), own = {NULL, NULL, 0};
    BYTE tbit = IExec->AllocSignal(-1);
    if (ts == NULL && tbit >= 0) {
        /* every pooled request in use: one for this wait */
        own.port = IExec->AllocSysObjectTags(ASOT_PORT, ASOPORT_AllocSig, FALSE, ASOPORT_Action, PA_IGNORE, TAG_DONE);
        own.tr = own.port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                      ASOIOR_ReplyPort, own.port, TAG_DONE)
                          : NULL;
        if (own.tr && IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)own.tr, 0) == 0) {
            ts = &own;
        } else {
            if (own.tr) {
                IExec->FreeSysObject(ASOT_IOREQUEST, own.tr);
            }
            if (own.port) {
                IExec->FreeSysObject(ASOT_PORT, own.port);
            }
        }
    }
    if (ts == NULL || tbit < 0) {
        if (ts && ts != &own) {
            timerPut(ts);
        }
        if (tbit >= 0) {
            IExec->FreeSignal(tbit);
        }
        /* no timer: tick-sized steps */
        for (int32 ticks = timeoutMs < 0 ? -1 : (timeoutMs + 19) / 20;; ) {
            if (cond(arg)) {
                return 1;
            }
            poll();
            if (cond(arg)) {
                return 1;
            }
            if (ticks == 0) {
                return 0;
            }
            sleepTick();
            if (ticks > 0) {
                ticks--;
            }
        }
    }
    struct TimeRequest *tr = ts->tr;
    struct MsgPort *port = ts->port;
    port->mp_SigTask = IExec->FindTask(NULL);
    port->mp_SigBit = tbit;
    port->mp_Flags = PA_SIGNAL;
    const int irqs = !base->pollMode && base->irqCount != 0 && sigmask != 0;
    const uint32 step = base->nudge ? base->nudgeUs : !irqs ? 1000 : 20000; /* with interrupts: only a safety net */
    const uint64 end = timeoutMs < 0 ? 0 : usNow() + (uint64)timeoutMs * 1000;
    const uint32 tsig = 1UL << tbit;
    int ok = 0;
    for (int round = 0;; round++) {
        if (cond(arg)) {
            ok = 1;
            break;
        }
        poll();
        if (cond(arg)) {
            ok = 1;
            break;
        }
        if (end && usNow() >= end) {
            break;
        }
        if (base->notifyPending) {
            NOTIFY(NT_DEFER); /* 1.18: a held notify without its flush (see kick) */
        } else if (base->nudge && base->qnotify && round > 0) {
            NOTIFY(NT_NUDGE);
        }
        /* 1.30: never past the deadline (a 2 ms wait slept a whole 20 ms step) */
        uint32 st = step;
        if (end) {
            uint64 now = usNow();
            st = end > now && end - now < st ? (uint32)(end - now) : st;
        }
        tr->Request.io_Command = TR_ADDREQUEST;
        tr->Time.Seconds = st / 1000000;
        tr->Time.Microseconds = st % 1000000;
        IExec->SendIO((struct IORequest *)tr);
        IExec->Wait((irqs ? sigmask : 0) | tsig);
        if (!IExec->CheckIO((struct IORequest *)tr)) {
            IExec->AbortIO((struct IORequest *)tr);
        }
        IExec->WaitIO((struct IORequest *)tr);
    }
    for (uint32 i = 0; i < 4; i++) {
        if (base->unsleptTask[i] == port->mp_SigTask) {
            base->unsleptUs[i] = 0; /* 1.23: it slept */
        }
    }
    port->mp_Flags = PA_IGNORE;
    port->mp_SigTask = NULL;
    IExec->SetSignal(0, tsig);
    IExec->FreeSignal(tbit);
    if (ts == &own) {
        IExec->CloseDevice((struct IORequest *)own.tr);
        IExec->FreeSysObject(ASOT_IOREQUEST, own.tr);
        IExec->FreeSysObject(ASOT_PORT, own.port);
    } else {
        timerPut(ts);
    }
    return ok;
}

/* ---- requests ---------------------------------------------------------------------------- */

static int poolPut(struct Req *r) {
    if (r->poolClass == 0) {
        return 0;
    }
    uint32 c = r->poolClass, keep = c == 1 ? POOL_KEEP_SMALL : POOL_KEEP_LARGE;
    if (base->poolCount[c] >= keep) {
        IExec->FreeVec(r->poolBuf);
        IExec->FreeVec(r->poolResp);
        IExec->FreeVec(r);
        return 1;
    }
    r->poolNext = base->poolFree[c];
    base->poolFree[c] = r;
    base->poolCount[c]++;
    return 1;
}

static void freeReq(struct Req *r) {
    if (poolPut(r)) {
        return;
    }
    if (r->buf) {
        IExec->EndDMA(r->buf, r->len, DMAF_ReadFromRAM);
        IExec->FreeVec(r->buf);
    }
    if (r->resp) {
        IExec->EndDMA(r->resp, r->respLen, 0);
        IExec->FreeVec(r->resp);
    }
    IExec->FreeVec(r);
}

/* Frees a request that was never queued. */
static void discardReq(struct Req *r) {
    if (poolPut(r)) {
        return;
    }
    IExec->FreeVec(r->buf);
    IExec->FreeVec(r->resp);
    IExec->FreeVec(r);
}

/* Returns the descriptors of finished requests and frees finished async ones. Mutex held. */
static void reap(void) {
    poll();
    struct Req **pp = &base->inFlight;
    while (*pp) {
        struct Req *r = *pp;
        if (!r->done) {
            pp = &r->next;
            continue;
        }
        *pp = r->next;
        uint16 d = r->head;
        for (int i = 0; i < r->ndesc; i++) {
            uint16 nx = base->nextDesc[d];
            base->nextDesc[d] = base->freeHead;
            base->freeHead = d;
            base->numFree++;
            d = nx;
        }
        r->ndesc = 0;
        if (r->async) {
            uint32 type = get32(r->resp);
            if (type >= RESP_ERR_FIRST) {
                base->hostErrors++;
                base->lastHostError = type;
                LOG(1, "fenced command failed: 0x%04lx\n", type);
            }
            freeReq(r);
        }
    }
}

/* Physical address of a block in one piece (0 when StartDMA fails or gives more than one piece):
   for locked blocks that never move, and (1.32) to look up where a window bitmap's rows are now.
   1.33: a block in more than one piece gets its EndDMA too (every StartDMA that answers must
   have one; 1.32 returned without it and left the block under DMA). */
static uint32 physOf(void *p, uint32 len, uint32 flags) {
    struct DMAEntry e[1];
    uint32 n = IExec->StartDMA(p, len, flags);
    if (n != 1) {
        if (n) {
            IExec->EndDMA(p, len, flags);
        }
        return 0;
    }
    IExec->GetDMAList(p, len, flags, e);
    IExec->EndDMA(p, len, flags);
    return (uint32)e[0].PhysicalAddress;
}

/* A pooled request of class c (mutex held). */
static struct Req *poolGet(uint32 c) {
    struct Req *r = base->poolFree[c];
    if (r) {
        base->poolFree[c] = r->poolNext;
        base->poolCount[c]--;
    } else {
        uint32 cap = c == 1 ? POOL_SMALL : POOL_LARGE;
        r = IExec->AllocVecTags(sizeof(struct Req), AVT_ClearWithValue, 0, TAG_DONE);
        uint8 *b = allocDma(cap, TRUE), *rs = allocDma(POOL_RESP, TRUE);
        uint32 pb = b ? physOf(b, cap, DMAF_ReadFromRAM) : 0, pr = rs ? physOf(rs, POOL_RESP, 0) : 0;
        if (r == NULL || pb == 0 || pr == 0) {
            IExec->FreeVec(b);
            IExec->FreeVec(rs);
            IExec->FreeVec(r);
            return NULL;
        }
        r->poolBuf = b;
        r->poolResp = rs;
        r->poolClass = c;
        r->bufPhys = pb;
        r->respPhys = pr;
    }
    uint8 *b = r->poolBuf, *rs = r->poolResp;
    uint32 cl = r->poolClass, pb = r->bufPhys, pr = r->respPhys;
    memset(r, 0, sizeof(*r));
    r->poolBuf = r->buf = b;
    r->poolResp = r->resp = rs;
    r->poolClass = cl;
    r->bufPhys = pb;
    r->respPhys = pr;
    return r;
}

static void poolFreeAll(void) {
    for (int c = 1; c <= 2; c++) {
        struct Req *r;
        while ((r = base->poolFree[c]) != NULL) {
            base->poolFree[c] = r->poolNext;
            IExec->FreeVec(r->poolBuf);
            IExec->FreeVec(r->poolResp);
            IExec->FreeVec(r);
        }
        base->poolCount[c] = 0;
    }
}

/* A request of len bytes and a response of respLen bytes. */
static struct Req *newReq(uint32 len, uint32 respLen) {
    if (respLen <= POOL_RESP && len <= POOL_LARGE) {
        struct Req *p = poolGet(len <= POOL_SMALL ? 1 : 2);
        if (p) {
            p->len = len;
            p->respLen = respLen;
            return p;
        }
    }
    struct Req *r = IExec->AllocVecTags(sizeof(struct Req), AVT_ClearWithValue, 0, TAG_DONE);
    if (r == NULL) {
        return NULL;
    }
    r->len = len;
    r->respLen = respLen;
    r->buf = allocDma(len, len <= 65536);
    r->resp = allocDma(respLen, TRUE);
    if (r->buf == NULL || r->resp == NULL) {
        if (r->buf) {
            IExec->FreeVec(r->buf);
        }
        if (r->resp) {
            IExec->FreeVec(r->resp);
        }
        IExec->FreeVec(r);
        return NULL;
    }
    return r;
}

static int notDone(void *a) { return ((struct Req *)a)->done; }

static void waitProgress(uint16 seen);

/* Queues the request (mutex held). The request buffer may be scattered; the response must be
   one piece. */
/* Puts a request on the ring: n buffer pieces (bufs/lens) then the one-piece response. Mutex held. */
static int queueDescs(struct Req *r, uint32 n, const uint32 *bufs, const uint32 *lens, uint32 respPhys) {
    uint32 need = n + 1;
    for (uint16 seen = base->used ? get16(base->used + 2) : 0; reap(), base->numFree < need;
         seen = base->used ? get16(base->used + 2) : 0) {
        NOTIFY(NT_FULL); /* a batch may still hold its notify */
        IExec->MutexRelease(base->mutex);
        waitProgress(seen); /* 1.30: until the device uses something (was a whole tick; review 12-13, D L8) */
        IExec->MutexObtain(base->mutex);
    }
    /* 1.30: a fence is numbered only now that the descriptors are this request's: the wait above
       releases the mutex, and a later-numbered request queued meanwhile went first, so the
       device's in-order answer for it marked the earlier, unqueued fence done too */
    if (r->wantFence) {
        r->fence = ++base->nextFence;
        put32(r->buf + 4, FLAG_FENCE);
        put64(r->buf + 8, r->fence);
        if (base->cacheOps) {
            IExec->CacheClearE(r->buf, HDR, CACRF_ClearD);
        }
    }
    uint16 head = base->freeHead, d = head, last = head;
    for (uint32 i = 0; i < need; i++) {
        volatile uint8 *e = base->desc + 16 * d;
        last = d;
        if (i < n) {
            put64(e, (uint32)bufs[i]);
            put32(e + 8, lens[i]);
            put16(e + 12, DESC_F_NEXT);
        } else {
            put64(e, respPhys);
            put32(e + 8, r->respLen);
            put16(e + 12, DESC_F_WRITE);
        }
        d = base->nextDesc[d];
        if (i + 1 < need) {
            put16(e + 14, d);
        } else {
            put16(e + 14, 0);
        }
    }
    (void)last;
    base->freeHead = d;
    base->numFree -= need;
    /* keep nextDesc linking the chain, for reap() */
    r->head = head;
    r->ndesc = need;
    r->done = 0;
    r->next = base->inFlight;
    base->inFlight = r;
    base->slot[head] = r;
    put16(base->avail + 4 + 2 * (base->availIdx % QSIZE), head);
    barrier();
    base->availIdx++;
    put16(base->avail + 2, base->availIdx);
    barrier();
#ifdef VGPU_NOTIFY_TIMING
    {
        uint32 t = get32(r->buf), c = get32(r->buf + 16);
        base->ntKind = t == CMD_RESOURCE_FLUSH                                     ? 0
                       : base->xferScan                                           ? 1
                       : t == CMD_TRANSFER_TO_HOST_3D || t == CMD_TRANSFER_FROM_HOST_3D ? 2
                       : t == CMD_SUBMIT_3D && c != base->pctx                    ? 3
                       : t == CMD_SUBMIT_3D                                       ? 4
                                                                                   : 5;
    }
#endif
    if (!base->holdNotify) {
        kick(NT_QUEUE);
    }
    base->commands++;
    return 1;
}

/* A pooled request: its buffers are contiguous and their addresses known. */
static int queuePooled(struct Req *r) {
    if (base->cacheOps) { /* 1.17: as for resource data (see cacheOps) */
        IExec->CacheClearE(r->buf, r->len, CACRF_ClearD);
        IExec->CacheClearE(r->resp, r->respLen, CACRF_ClearD); /* 1.28: the 0 type reaches memory */
    }
    uint32 b = r->bufPhys, l = r->len;
    return queueDescs(r, 1, &b, &l, r->respPhys);
}

static int queueReq(struct Req *r) {
    /* 1.28: the answer's type 0 until the device writes it. QEMU's virtio-gpu has no queue_reset
       handler: requests it still held at a takeover are completed into the new ring with their
       old descriptor ids, and one that matched a new request's head completed it early, with a
       pooled answer buffer's previous type read as success; now that reads as no answer (0,
       VGPU_ERR_NODEVICE; review 12-13, B L5). Left: such a request is still freed and its
       descriptors reused, so the host's real answer can land in a reused buffer later; without a
       queue_reset handler in QEMU the guest cannot tell the two answers apart. */
    put32(r->resp, 0);
    if (r->poolClass) {
        return queuePooled(r);
    }
    uint32 n = IExec->StartDMA(r->buf, r->len, DMAF_ReadFromRAM);
    uint32 m = IExec->StartDMA(r->resp, r->respLen, 0);
    if (n == 0 || m != 1 || n + 1 > QSIZE / 2) {
        if (n) {
            IExec->EndDMA(r->buf, r->len, DMAF_ReadFromRAM);
        }
        if (m) {
            IExec->EndDMA(r->resp, r->respLen, 0);
        }
        return 0;
    }
    struct DMAEntry rl[1];
    struct DMAEntry *list = IExec->AllocSysObjectTags(ASOT_DMAENTRY, ASODMAE_NumEntries, n, TAG_DONE);
    if (list == NULL) {
        IExec->EndDMA(r->buf, r->len, DMAF_ReadFromRAM);
        IExec->EndDMA(r->resp, r->respLen, 0);
        return 0;
    }
    IExec->GetDMAList(r->buf, r->len, DMAF_ReadFromRAM, list);
    IExec->GetDMAList(r->resp, r->respLen, 0, rl);
    uint32 bufs[QSIZE / 2], lens[QSIZE / 2];
    for (uint32 i = 0; i < n; i++) {
        bufs[i] = (uint32)list[i].PhysicalAddress;
        lens[i] = list[i].BlockLength;
    }
    IExec->FreeSysObject(ASOT_DMAENTRY, list);
    return queueDescs(r, n, bufs, lens, (uint32)rl[0].PhysicalAddress);
}

static void header(uint8 *req, uint32 type, uint32 ctx) {
    memset(req, 0, HDR);
    put32(req, type);
    put32(req + 16, ctx);
}

/* 1.20: a request the host has not answered in time. The device may still write its answer,
   so it stays queued: nobody is signalled for it any more and reap() frees it if the answer
   comes. Mutex held. */
static void abandonReq(struct Req *r) {
    IExec->Disable();
    r->waiter = NULL;
    r->sigmask = 0;
    r->async = 1;
    IExec->Enable();
    base->timeouts++;
    if (base->timeouts <= 4) {
        uint32 st = base->common ? rd8(base->common + CC_STATUS) : 0;
        LOG(0, "command 0x%04lx not answered after %lu ms (device status 0x%02lx%s)\n", get32(r->buf),
            (uint32)CMD_TIMEOUT_MS, st, (st & ST_NEEDS_RESET) ? ": the device needs a reset" : "");
    }
}

/* Sends and waits. Mutex held on entry and exit (released while waiting). Returns the response
   type (0: not sent or not answered in time); the response is copied to out (outLen bytes) if
   given. */
static uint32 commandSync(struct Req *r, void *out, uint32 outLen) {
    BYTE sig = IExec->AllocSignal(-1);
    r->waiter = sig >= 0 ? IExec->FindTask(NULL) : NULL;
    r->sigmask = sig >= 0 ? 1UL << sig : 0;
    if (sig >= 0) {
        IExec->SetSignal(0, r->sigmask);
    }
    uint32 type = 0;
    if (queueReq(r)) {
        IExec->MutexRelease(base->mutex);
        int answered = waitUntil(notDone, r, r->sigmask, CMD_TIMEOUT_MS);
        IExec->MutexObtain(base->mutex);
        reap(); /* returns its descriptors (not freed: not async) */
        if (!answered && !r->done) {
            abandonReq(r); /* type 0: no device */
        } else {
            if (base->cacheOps || !r->poolClass) {
                IExec->CacheClearE(r->resp, r->respLen, CACRF_InvalidateD);
            }
            type = get32(r->resp);
            if (out) {
                memcpy(out, r->resp, outLen < r->respLen ? outLen : r->respLen);
            }
            if (type >= RESP_ERR_FIRST) {
                base->hostErrors++;
                base->lastHostError = type;
                LOG(1, "command 0x%04lx failed: 0x%04lx\n", get32(r->buf), type);
            }
            freeReq(r);
        }
    } else {
        LOG(1, "could not queue a request of %lu bytes\n", r->len);
        discardReq(r);
    }
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    return type;
}

/* A simple command: request of len bytes (filled by fill), answer OK_NODATA. */
static int simpleCmd(uint8 *reqData, uint32 len) {
    struct Req *r = newReq(len, HDR);
    if (r == NULL) {
        return VGPU_ERR_NOMEM;
    }
    memcpy(r->buf, reqData, len);
    uint32 t = commandSync(r, NULL, 0);
    return t == RESP_OK_NODATA ? VGPU_OK : t == 0 ? VGPU_ERR_NODEVICE : VGPU_ERR_HOST;
}

/* Queues n unfenced commands back to back with one notify; the last one signals waiter/mask
   when answered. Returns the index of the last request queued (-1: none); *rc gets
   VGPU_ERR_NOMEM if a request is missing or could not be queued. Mutex held. */
static int batchQueue(struct Req **q, int n, struct Task *waiter, uint32 mask, int *rc) {
    int last = -1;
    *rc = VGPU_OK;
    for (int i = 0; i < n; i++) {
        if (q[i] == NULL) {
            *rc = VGPU_ERR_NOMEM;
        }
    }
    base->holdNotify = 1;
    for (int i = 0; *rc == VGPU_OK && i < n; i++) {
        if (i == n - 1 && mask) {
            q[i]->waiter = waiter;
            q[i]->sigmask = mask;
        }
        if (queueReq(q[i])) {
            last = i;
        } else {
            *rc = VGPU_ERR_NOMEM;
        }
    }
    base->holdNotify = 0;
    if (last >= 0) {
        kick(NT_BATCH);
    }
    return last;
}

/* Waits until the queued ones (0..last) are answered (normally all are once the last one is:
   the host handles the control queue in order), checks the answers and uses up every request.
   Mutex held on entry and exit (released while waiting). */
static int batchFinish(struct Req **q, int n, int last, int rc) {
    if (last >= 0) {
        IExec->MutexRelease(base->mutex);
        /* 1.20: the last one first, on its signal: the earlier ones are answered by then (the
           host takes the queue in order), where waiting for each in turn polled the timer */
        int ok = waitUntil(notDone, q[last], q[last]->sigmask, CMD_TIMEOUT_MS);
        for (int i = 0; ok && i < last; i++) {
            ok = waitUntil(notDone, q[i], 0, 1000);
        }
        IExec->MutexObtain(base->mutex);
        reap();
    }
    for (int i = 0; i < n; i++) {
        if (q[i] == NULL) {
            continue;
        }
        if (i <= last && !q[i]->done) {
            abandonReq(q[i]);
            rc = VGPU_ERR_TIMEOUT;
        } else if (i <= last) {
            if (base->cacheOps || !q[i]->poolClass) {
                IExec->CacheClearE(q[i]->resp, q[i]->respLen, CACRF_InvalidateD);
            }
            uint32 t = get32(q[i]->resp);
            if (t != RESP_OK_NODATA) {
                rc = VGPU_ERR_HOST;
                base->hostErrors++;
                base->lastHostError = t;
                LOG(1, "command 0x%04lx failed: 0x%04lx\n", get32(q[i]->buf), t);
            }
            freeReq(q[i]);
        } else {
            discardReq(q[i]);
        }
    }
    return rc;
}

/* Sends n unfenced commands back to back and waits only for the last answer. Mutex held on
   entry and exit. Every request is used up. OK when all answered OK_NODATA; a NULL request =
   out of memory. */
static int commandBatch(struct Req **q, int n) {
    BYTE sig = IExec->AllocSignal(-1);
    uint32 mask = sig >= 0 ? 1UL << sig : 0;
    if (mask) {
        IExec->SetSignal(0, mask);
    }
    int rc;
    uint64 tq = usNow();
    int last = batchQueue(q, n, IExec->FindTask(NULL), mask, &rc);
    rc = batchFinish(q, n, last, rc);
    LOG(3, "batch: %lu us\n", (uint32)(usNow() - tq));
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    return rc;
}

/* A fenced command that is not waited for. */
static int fencedCmd(uint8 *reqData, uint32 len, uint64 *fence) {
    struct Req *r = newReq(len, HDR);
    if (r == NULL) {
        return VGPU_ERR_NOMEM;
    }
    memcpy(r->buf, reqData, len);
    r->wantFence = 1; /* 1.30: numbered when queued (queueDescs) */
    r->async = 1;
    if (!queueReq(r)) {
        discardReq(r);
        return VGPU_ERR_NOMEM;
    }
    *fence = r->fence;
    return VGPU_OK;
}
