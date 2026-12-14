/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/* libflush: unload libraries nobody has open.
 *
 *   libflush                 ask Exec to free memory (what Avail FLUSH should do) and list
 *                            the libraries still loaded with nobody using them
 *   libflush NAME [NAME...]  expunge these libraries (RemLibrary) if nobody has them open
 *
 * Test tool for the virtio-gpu work: loading a new build of mesa.library or
 * vividus.library needs the old one out of memory.
 */
#include <proto/exec.h>
#include <exec/execbase.h>
#include <stdio.h>
#include <string.h>

static void list_unused(void)
{
   struct ExecBase *eb = (struct ExecBase *)IExec->Data.LibBase;
   IExec->Forbid();
   for (struct Node *n = eb->LibList.lh_Head; n->ln_Succ; n = n->ln_Succ) {
      struct Library *l = (struct Library *)n;
      if (l->lib_OpenCnt == 0)
         printf("  %-28s %d.%d  flags 0x%02x\n", n->ln_Name, l->lib_Version, l->lib_Revision,
                l->lib_Flags);
   }
   IExec->Permit();
}

static int expunge(const char *name)
{
   struct ExecBase *eb = (struct ExecBase *)IExec->Data.LibBase;
   IExec->Forbid();
   struct Library *l = (struct Library *)IExec->FindName(&eb->LibList, name);
   if (!l) {
      IExec->Permit();
      printf("%s: not loaded\n", name);
      return 0;
   }
   if (l->lib_OpenCnt != 0) {
      unsigned cnt = l->lib_OpenCnt;
      IExec->Permit();
      printf("%s: still open %u times\n", name, cnt);
      return 5;
   }
   APTR seg = (APTR)IExec->RemLibrary(l);
   IExec->Permit();
   /* RemLibrary returns the segment list the expunge gave back; ramlib unloads it only in
    * its own flush, so look again whether the library left the list */
   IExec->Forbid();
   bool still = IExec->FindName(&eb->LibList, name) != NULL;
   IExec->Permit();
   printf("%s: expunge returned %p, %s\n", name, seg, still ? "STILL LOADED" : "removed");
   return still ? 5 : 0;
}

int main(int argc, char **argv)
{
   if (argc > 1) {
      int rc = 0;
      for (int i = 1; i < argc; i++) {
         int r = expunge(argv[i]);
         if (r > rc)
            rc = r;
      }
      return rc;
   }
   /* a request just above the free memory: Exec cannot meet it and runs its low-memory
    * handlers (ramlib expunges unused libraries). Avail FLUSH asks for 2 GB, which Exec
    * turns down at once on this machine without running them. */
   uint32 free = IExec->AvailMem(MEMF_ANY);
   APTR p = IExec->AllocVecTags(free + 65536, AVT_Type, MEMF_ANY, TAG_DONE);
   printf("allocation of %lu bytes (free %lu) %s\n", (unsigned long)(free + 65536),
          (unsigned long)free, p ? "succeeded" : "failed");
   if (p)
      IExec->FreeVec(p);
   printf("libraries nobody has open:\n");
   list_unused();
   return 0;
}
