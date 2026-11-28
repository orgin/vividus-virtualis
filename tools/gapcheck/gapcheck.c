/* gapcheck [SECONDS] [PRI] [DISABLE]: spins SECONDS (default 5) at task priority PRI (default 20)
   reading the CPU's time base and records every gap between two reads over 0.5 ms: time the task
   did not run (interrupts, higher-priority tasks, a Forbid/Disable elsewhere, or the whole
   emulated CPU stopped: QEMU's big lock, the host). DISABLE (any third argument): spins with
   interrupts off (Disable), so only a stopped CPU can make a gap. Prints count, total, max and
   the largest gaps with their times. */
#include <proto/exec.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned long long tb(void) {
    unsigned int hi, lo, hi2;
    do {
        __asm__ volatile("mftbu %0" : "=r"(hi));
        __asm__ volatile("mftb %0" : "=r"(lo));
        __asm__ volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return ((unsigned long long)hi << 32) | lo;
}

#define TOP 12
int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 5;
    int pri = argc > 2 ? atoi(argv[2]) : 20;
    int dis = argc > 3;
    uint64 speed = 0;
    IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, TAG_DONE);
    if (speed == 0) {
        printf("no time base speed\n");
        return 20;
    }
    unsigned long long th = speed / 2000; /* 0.5 ms */
    unsigned long long tops[TOP] = {0}, topAt[TOP] = {0};
    unsigned int hist[6] = {0}; /* 0.5-1, 1-2, 2-5, 5-10, 10-20, >=20 ms */
    unsigned long long n = 0, total = 0;
    int old = IExec->SetTaskPri(IExec->FindTask(NULL), pri);
    if (dis) IExec->Disable();
    unsigned long long t0 = tb(), end = t0 + (unsigned long long)(secs * speed), prev = t0, t;
    while ((t = tb()) < end) {
        unsigned long long d = t - prev;
        prev = t;
        if (d < th) continue;
        n++;
        total += d;
        double ms = d * 1000.0 / speed;
        hist[ms < 1 ? 0 : ms < 2 ? 1 : ms < 5 ? 2 : ms < 10 ? 3 : ms < 20 ? 4 : 5]++;
        int m = 0;
        for (int i = 1; i < TOP; i++) if (tops[i] < tops[m]) m = i;
        if (d > tops[m]) { tops[m] = d; topAt[m] = t - d - t0; }
    }
    if (dis) IExec->Enable();
    IExec->SetTaskPri(IExec->FindTask(NULL), old);
    double sp = (double)speed;
    printf("gapcheck %.1f s at pri %d%s: %llu gaps over 0.5 ms, %.1f ms in all (%.1f%%)\n", secs, pri,
           dis ? " (interrupts off)" : "", n, total * 1000.0 / sp, total * 100.0 / (secs * sp));
    printf("  0.5-1 ms %u, 1-2 %u, 2-5 %u, 5-10 %u, 10-20 %u, >=20 %u\n", hist[0], hist[1], hist[2], hist[3],
           hist[4], hist[5]);
    printf("  largest (ms at s):");
    for (int i = 0; i < TOP; i++) if (tops[i]) printf(" %.1f@%.2f", tops[i] * 1000.0 / sp, topAt[i] / sp);
    printf("\n");
    return 0;
}
