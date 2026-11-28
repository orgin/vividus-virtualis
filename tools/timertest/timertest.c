/* timertest [N] [US] [PRI] [UNIT]: N timer.device TR_ADDREQUESTs of US microseconds (default 600 x
   16667) at task priority PRI (default 20) on UNIT (microhz, vblank, waituntil; default microhz), timed with the CPU's time base: how late each reply comes (mean, max, a histogram).
   waituntil asks for fixed deadlines (now + k * US) instead of a delay each time.
   Each reply more than 10 ms late is listed afterwards with its due time in timer.device's uptime
   ("late due S.US by MS"), to line it up with samples taken outside the guest. */
#include <proto/exec.h>
#include <proto/timer.h>
#include <devices/timer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long long tb(void) {
    unsigned int hi, lo, hi2;
    do {
        __asm__ volatile("mftbu %0" : "=r"(hi));
        __asm__ volatile("mftb %0" : "=r"(lo));
        __asm__ volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return ((unsigned long long)hi << 32) | lo;
}

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 600;
    unsigned int us = argc > 2 ? (unsigned)atoi(argv[2]) : 16667;
    int pri = argc > 3 ? atoi(argv[3]) : 20;
    const char *un = argc > 4 ? argv[4] : "microhz";
    int unit = !strcmp(un, "vblank") ? UNIT_VBLANK : !strcmp(un, "waituntil") ? UNIT_WAITUNTIL : UNIT_MICROHZ;
    uint64 speed = 0;
    IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, TAG_DONE);
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                       ASOIOR_ReplyPort, port, TAG_DONE);
    if (!port || !tr || IExec->OpenDevice("timer.device", unit, (struct IORequest *)tr, 0) != 0) {
        printf("timer.device unit %s did not open\n", un);
        return 20;
    }
    struct TimerIFace *ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr->Request.io_Device,
                                                                         "main", 1, NULL);
    struct TimeVal upv;
    ITimer->GetUpTime(&upv);
    unsigned long long tb0 = tb(), up0 = (unsigned long long)upv.Seconds * 1000000ULL + upv.Microseconds;
    static unsigned long long lateDue[256];
    static unsigned int lateUs[256];
    int nLate = 0;
    int old = IExec->SetTaskPri(IExec->FindTask(NULL), pri);
    unsigned int hist[8] = {0}; /* <0.5, 0.5-1, 1-2, 2-5, 5-10, 10-20, 20-50, >=50 ms late */
    double sum = 0, mx = 0;
    struct TimeVal next;
    ITimer->GetSysTime(&next);
    unsigned long long period = speed * us / 1000000ULL, due = tb() + period;
    for (int i = 0; i < n; i++) {
        tr->Request.io_Command = TR_ADDREQUEST;
        if (unit == UNIT_WAITUNTIL) {
            next.Microseconds += us;
            next.Seconds += next.Microseconds / 1000000;
            next.Microseconds %= 1000000;
            tr->Time = next;
        } else {
            unsigned long long now = tb();
            unsigned long long wait = due > now ? (due - now) * 1000000ULL / speed : 0;
            tr->Time.Seconds = wait / 1000000;
            tr->Time.Microseconds = wait % 1000000;
        }
        IExec->DoIO((struct IORequest *)tr);
        unsigned long long now = tb();
        double late = now > due ? (double)(now - due) * 1000.0 / speed : 0;
        sum += late;
        mx = late > mx ? late : mx;
        hist[late < 0.5 ? 0 : late < 1 ? 1 : late < 2 ? 2 : late < 5 ? 3 : late < 10 ? 4 : late < 20 ? 5 : late < 50 ? 6 : 7]++;
        if (late > 10 && nLate < 256) {
            lateDue[nLate] = up0 + (due - tb0) * 1000000ULL / speed;
            lateUs[nLate++] = (unsigned int)(late * 1000);
        }
        due += period;
        if (due < now) {
            due = now + period; /* more than a period behind: from now */
        }
    }
    IExec->SetTaskPri(IExec->FindTask(NULL), old);
    printf("timertest %s %d x %u us at pri %d: late mean %.2f ms, max %.1f ms\n", un, n, us, pri, sum / n, mx);
    printf("  late <0.5 ms %u, 0.5-1 %u, 1-2 %u, 2-5 %u, 5-10 %u, 10-20 %u, 20-50 %u, >=50 %u\n", hist[0], hist[1],
           hist[2], hist[3], hist[4], hist[5], hist[6], hist[7]);
    for (int i = 0; i < nLate; i++) {
        printf("late due %llu.%06llu by %.1f ms\n", lateDue[i] / 1000000ULL, lateDue[i] % 1000000ULL, lateUs[i] / 1000.0);
    }
    IExec->DropInterface((struct Interface *)ITimer);
    IExec->CloseDevice((struct IORequest *)tr);
    IExec->FreeSysObject(ASOT_IOREQUEST, tr);
    IExec->FreeSysObject(ASOT_PORT, port);
    return 0;
}
