/* toftest [N] [PRI] [WINDOW]: N graphics.library WaitTOF() calls (default 600) at task priority
   PRI (default 5), timed with the CPU's time base: the intervals between tops of frame (mean,
   min, max and a histogram in ms), i.e. the rate a program that waits for each frame gets.
   WINDOW (any third argument): with a small window open on the Workbench screen meanwhile. */
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/timer.h>
#include <proto/intuition.h>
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

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 600;
    int pri = argc > 2 ? atoi(argv[2]) : 5;
    if (n < 2) n = 2;
    uint64 speed = 0;
    IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, TAG_DONE);
    if (speed == 0) {
        printf("no time base speed\n");
        return 20;
    }
    struct Window *win = NULL;
    if (argc > 3) {
        win = IIntuition->OpenWindowTags(NULL, WA_Left, 20, WA_Top, 40, WA_Width, 200, WA_Height, 60, WA_Title,
                                         (ULONG) "toftest", WA_DragBar, TRUE, WA_Activate, FALSE, TAG_DONE);
        printf("window %s\n", win ? "open" : "NOT open");
    }
    int old = IExec->SetTaskPri(IExec->FindTask(NULL), pri);
    unsigned int hist[12] = {0};
    double sum = 0, mn = 1e9, mx = 0;
    IGraphics->WaitTOF();
    unsigned long long t0 = tb(), prev = t0;
    for (int i = 0; i < n; i++) {
        IGraphics->WaitTOF();
        unsigned long long t = tb();
        double ms = (double)(t - prev) * 1000.0 / (double)speed;
        prev = t;
        sum += ms;
        mn = ms < mn ? ms : mn;
        mx = ms > mx ? ms : mx;
        int b = ms < 10 ? 0 : ms < 15 ? 1 : ms < 16 ? 2 : ms < 17 ? 3 : ms < 18 ? 4 : ms < 19 ? 5 : ms < 20 ? 6
              : ms < 22 ? 7 : ms < 25 ? 8 : ms < 30 ? 9 : ms < 40 ? 10 : 11;
        hist[b]++;
    }
    IExec->SetTaskPri(IExec->FindTask(NULL), old);
    if (win) {
        IIntuition->CloseWindow(win);
    }
    double total = (double)(prev - t0) * 1000.0 / (double)speed;
    printf("toftest: %d tops of frame in %.0f ms: %.2f Hz, interval mean %.2f ms, min %.2f, max %.2f\n", n, total,
           n * 1000.0 / total, sum / n, mn, mx);
    static const char *lab[12] = {"<10", "10-15", "15-16", "16-17", "17-18", "18-19", "19-20", "20-22", "22-25",
                                  "25-30", "30-40", ">=40"};
    printf("intervals (ms):");
    for (int i = 0; i < 12; i++) {
        if (hist[i]) printf(" %s: %u", lab[i], hist[i]);
    }
    printf("\n");
    return 0;
}
