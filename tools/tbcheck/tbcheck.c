/* tbcheck: the CPU's time base against timer.device's GetUpTime over two seconds, with the speed
 * exec gives for it (GCIT_TimeBaseSpeed): what vividus.library 1.17's clock relies on.
 * Built with newlib (build.sh). Shell only. */
#include <exec/types.h>
#include <exec/exectags.h>
#include <devices/timer.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>
#include <stdio.h>

static const char ver[] __attribute__((used)) = "$VER: tbcheck 1.0 (28.11.2026)";

static uint64 readTB(void) {
    uint32 hi, lo, hi2;
    do {
        __asm__ volatile("mftbu %0" : "=r"(hi));
        __asm__ volatile("mftb %0" : "=r"(lo));
        __asm__ volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64)hi << 32) | lo;
}

int main(void) {
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *tr = port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                              ASOIOR_ReplyPort, port, TAG_DONE) : NULL;
    if (tr == NULL || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) != 0) {
        printf("no timer.device\n");
        return 20;
    }
    struct TimerIFace *it = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr->Request.io_Device, "main", 1, NULL);
    uint64 speed = 0;
    IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, TAG_DONE);
    struct TimeVal a, b;
    it->GetUpTime(&a);
    uint64 t0 = readTB();
    IDOS->Delay(100);
    it->GetUpTime(&b);
    uint64 t1 = readTB();
    uint64 up = ((uint64)b.Seconds * 1000000 + b.Microseconds) - ((uint64)a.Seconds * 1000000 + a.Microseconds);
    uint64 tb = t1 - t0;
    printf("time base speed (GCIT_TimeBaseSpeed): %llu Hz\n", speed);
    printf("GetUpTime: %llu us; time base: %llu ticks", up, tb);
    if (speed) {
        uint64 us = tb / speed * 1000000 + tb % speed * 1000000 / speed;
        printf(" = %llu us (%+.3f%%)", us, up ? 100.0 * ((double)us - (double)up) / (double)up : 0.0);
    }
    printf("\nticks per us measured: %.3f\n", up ? (double)tb / (double)up : 0.0);
    IExec->DropInterface((struct Interface *)it);
    IExec->CloseDevice((struct IORequest *)tr);
    IExec->FreeSysObject(ASOT_IOREQUEST, tr);
    IExec->FreeSysObject(ASOT_PORT, port);
    return 0;
}
