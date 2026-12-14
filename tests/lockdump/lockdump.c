/* lockdump: who holds and who waits for the layer locks of every screen (each screen's Layer_Info
   lock, each layer's lock), read under Forbid without taking any lock, so it also runs on a
   guest that is frozen in a lock cycle (through MCPd). For deadlock hunts (2026-12-02: a freeze
   resizing a Shell window while a GL window presented).
     lockdump        the owners and waiters
     lockdump name   also renames each task waiting for a screen's Layer_Info to "liwaitN", so that a
                     debugger can snapshot it by name (several tasks are called "Background CLI") */
#include <proto/exec.h>
#include <proto/intuition.h>
#include <intuition/intuitionbase.h>
#include <intuition/screens.h>
#include <graphics/layers.h>
#include <graphics/clip.h>
#include <stdio.h>
#include <string.h>

static void name(char *out, size_t n, struct Task *t) {
    snprintf(out, n, "%s", t ? (t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "?") : "-");
}

static void sem(char *out, size_t n, struct SignalSemaphore *s) {
    char o[64];
    name(o, sizeof(o), s->ss_Owner);
    int k = snprintf(out, n, "owner %s nest %d waiting %d", o, (int)s->ss_NestCount, (int)s->ss_QueueCount + 1);
    struct MinNode *m = s->ss_WaitQueue.mlh_Head;
    for (int i = 0; m && m->mln_Succ && i < 8 && k < (int)n - 40; i++, m = m->mln_Succ) {
        struct SemaphoreRequest *r = (struct SemaphoreRequest *)m;
        char w[64];
        name(w, sizeof(w), r->sr_Waiter);
        k += snprintf(out + k, n - k, "%s%s", i ? ", " : " [", w);
        if (!m->mln_Succ->mln_Succ || i == 7) {
            k += snprintf(out + k, n - k, "]");
        }
    }
}

int main(int argc, char **argv) {
    static char lines[64][256];
    char *names[8] = {0};
    int nl = 0, rename = argc > 1 && !strcmp(argv[1], "name"), nn = 0;
    if (rename) { /* the names must outlive this program: shared memory, never freed (debug only) */
        for (int i = 0; i < 8; i++) {
            names[i] = IExec->AllocVecTags(16, AVT_Type, MEMF_SHARED, TAG_DONE);
        }
    }
    IExec->Forbid();
    for (struct Screen *s = ((struct IntuitionBase *)IntuitionBase)->FirstScreen; s && nl < 60; s = s->NextScreen) {
        char b[200];
        sem(b, sizeof(b), &s->LayerInfo.Lock);
        snprintf(lines[nl++], 256, "screen \"%.40s\" Layer_Info: %s", s->Title ? (char *)s->Title : "", b);
        if (rename) {
            for (struct MinNode *m = s->LayerInfo.Lock.ss_WaitQueue.mlh_Head; m && m->mln_Succ && nn < 8; m = m->mln_Succ) {
                struct Task *t = ((struct SemaphoreRequest *)m)->sr_Waiter;
                if (t && names[nn]) {
                    snprintf(names[nn], 16, "liwait%d", nn);
                    snprintf(lines[nl++], 256, "  renamed waiter %s -> %s", t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "?", names[nn]);
                    t->tc_Node.ln_Name = names[nn];
                    nn++;
                }
            }
        }
        for (struct Layer *l = s->LayerInfo.top_layer; l && nl < 60; l = l->back) {
            struct Window *w = (struct Window *)l->Window;
            sem(b, sizeof(b), &l->Lock);
            snprintf(lines[nl++], 256, "  layer %p %-24.24s: %s", (void *)l,
                     w ? (w->Title ? (char *)w->Title : "(window)") : "(no window)", b);
        }
    }
    IExec->Permit();
    for (int i = 0; i < nl; i++) {
        printf("%s\n", lines[i]);
    }
    return 0;
}
