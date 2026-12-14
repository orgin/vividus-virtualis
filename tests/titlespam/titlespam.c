/* titlespam [MS]: opens a window and calls SetWindowTitles() on it every MS milliseconds (default
   20) until its close gadget or Ctrl-C. No GL, no Vividus. With a Shell (console) window resized
   meanwhile, AmigaOS 4.1 FE freezes (2026-12-02, SM501 only, 16-bit composited Workbench): the
   console's "WinFrame" process holds the screen's Layer_Info lock and waits for an Intuition lock
   that SetWindowTitles holds while it waits for Layer_Info. A GL demo showing its frame rate in
   its title (Seascape) hit it; this program shows it is AmigaOS's own. */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int ms = argc > 1 ? atoi(argv[1]) : 20;
    struct Window *w = IIntuition->OpenWindowTags(NULL, WA_Left, 600, WA_Top, 300, WA_Width, 600, WA_Height, 300,
                                                  WA_Title, "titlespam", WA_CloseGadget, TRUE, WA_DragBar, TRUE,
                                                  WA_DepthGadget, TRUE, WA_IDCMP, IDCMP_CLOSEWINDOW, TAG_DONE);
    if (!w) {
        printf("no window\n");
        return 20;
    }
    static char title[2][64];
    unsigned long n = 0;
    for (;;) {
        snprintf(title[n & 1], sizeof(title[0]), "titlespam - %lu", n);
        IIntuition->SetWindowTitles(w, title[n & 1], (CONST_STRPTR)~0);
        n++;
        struct IntuiMessage *m;
        int quit = 0;
        while ((m = (struct IntuiMessage *)IExec->GetMsg(w->UserPort))) {
            quit |= m->Class == IDCMP_CLOSEWINDOW;
            IExec->ReplyMsg((struct Message *)m);
        }
        if (quit || (IExec->SetSignal(0, 0) & SIGBREAKF_CTRL_C)) {
            break;
        }
        IDOS->Delay(ms / 20 > 0 ? ms / 20 : 1);
    }
    IIntuition->CloseWindow(w);
    return 0;
}
