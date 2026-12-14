/* nocomp: opens a Workbench-like public screen "NOCOMP" without compositing (SA_Compositing
   FALSE) and makes it the default public screen, so programs that open on the default screen
   (Seascape, for example) open there. Prints the screen's layer flags. Ctrl-C
   makes Workbench the default again and closes the screen (once its windows are gone). */
#include <stdio.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <intuition/screens.h>

int main(void)
{
    struct Screen *scr = IIntuition->OpenScreenTags(NULL, SA_LikeWorkbench, TRUE, SA_PubName, "NOCOMP",
                                                    SA_Title, "NOCOMP (no compositing)", SA_Compositing, FALSE,
                                                    SA_ShowTitle, TRUE, TAG_DONE);
    if (scr == NULL) {
        printf("cannot open the screen\n");
        return 20;
    }
    IIntuition->PubScreenStatus(scr, 0);
    IIntuition->SetDefaultPubScreen("NOCOMP");
    printf("NOCOMP open: %ldx%ld, depth %ld, LayerInfo flags 0x%lx; Ctrl-C closes it\n", (long)scr->Width,
           (long)scr->Height, (long)IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH),
           (unsigned long)scr->LayerInfo.Flags);
    IExec->Wait(SIGBREAKF_CTRL_C);
    IIntuition->SetDefaultPubScreen(NULL);
    while (!IIntuition->CloseScreen(scr)) {
        IDOS->Delay(50);
    }
    printf("NOCOMP closed\n");
    return 0;
}
