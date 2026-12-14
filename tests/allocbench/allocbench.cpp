/* allocbench: cost of small allocations on AmigaOS 4 with clib4.
 *
 *   allocbench [rounds]
 *
 * Compares clib4 malloc/free, C++ new/delete, exec AllocVecTags/FreeVec, AllocPooled/
 * FreePooled (unlocked and semaphore-protected pools) and an exec item pool (fixed size),
 * for sizes 16-96 bytes in two patterns:
 *   pairs  - allocate and free at once (temporaries)
 *   batch  - allocate 1000, then free them in a shuffled order (object graphs)
 * Prints nanoseconds per allocate+free.
 */
#include <proto/exec.h>
#include <exec/exectags.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <new>

static double now_us()
{
   struct timeval tv;
   gettimeofday(&tv, NULL);
   return tv.tv_sec * 1e6 + tv.tv_usec;
}

#define BATCH 1000
static void *ptrs[BATCH];
static unsigned sizes[BATCH], order[BATCH];
static APTR pool_plain, pool_locked, items;

struct Allocator {
   const char *name;
   void *(*alloc)(unsigned);
   void (*free)(void *, unsigned);
};

static void *a_malloc(unsigned n) { return malloc(n); }
static void f_malloc(void *p, unsigned) { free(p); }
static void *a_new(unsigned n) { return ::operator new(n); }
static void f_new(void *p, unsigned) { ::operator delete(p); }
static void *a_vec(unsigned n) { return IExec->AllocVecTags(n, AVT_Type, MEMF_PRIVATE, TAG_DONE); }
static void f_vec(void *p, unsigned) { IExec->FreeVec(p); }
static void *a_pool(unsigned n) { return IExec->AllocPooled(pool_plain, n); }
static void f_pool(void *p, unsigned n) { IExec->FreePooled(pool_plain, p, n); }
static void *a_lpool(unsigned n) { return IExec->AllocPooled(pool_locked, n); }
static void f_lpool(void *p, unsigned n) { IExec->FreePooled(pool_locked, p, n); }
static void *a_item(unsigned) { return IExec->ItemPoolAlloc(items); }
static void f_item(void *p, unsigned) { IExec->ItemPoolFree(items, p); }

/* size classes of 16 bytes, free lists in user space, refilled from a locked pool:
 * roughly what a small custom allocator in front of exec pools would cost */
static void *freelist[7];
static void *a_fl(unsigned n)
{
   unsigned cls = (n + 15) >> 4;
   void *mem = freelist[cls];
   if (mem) {
      freelist[cls] = *(void **)mem;
      return mem;
   }
   return a_lpool(cls << 4);
}
static void f_fl(void *mem, unsigned n)
{
   unsigned cls = (n + 15) >> 4;
   *(void **)mem = freelist[cls];
   freelist[cls] = mem;
}

static Allocator all[] = {
   { "clib4 malloc/free", a_malloc, f_malloc },
   { "C++ new/delete", a_new, f_new },
   { "AllocVecTags/FreeVec", a_vec, f_vec },
   { "AllocPooled (no lock)", a_pool, f_pool },
   { "AllocPooled (locked)", a_lpool, f_lpool },
   { "ItemPool 96 B (locked)", a_item, f_item },
   { "size-class free lists", a_fl, f_fl },
   { "clib4 malloc/free again", a_malloc, f_malloc },
};

int main(int argc, char **argv)
{
   int rounds = argc > 1 ? atoi(argv[1]) : 200;
   struct TagItem tp[] = { { ASOPOOL_MFlags, MEMF_PRIVATE }, { ASOPOOL_Puddle, 32768 },
                           { ASOPOOL_Threshold, 8192 }, { TAG_DONE, 0 } };
   struct TagItem tl[] = { { ASOPOOL_MFlags, MEMF_PRIVATE }, { ASOPOOL_Puddle, 32768 },
                           { ASOPOOL_Threshold, 8192 }, { ASOPOOL_Protected, TRUE },
                           { TAG_DONE, 0 } };
   struct TagItem ti[] = { { ASOITEM_MFlags, MEMF_PRIVATE }, { ASOITEM_ItemSize, 96 },
                           { ASOITEM_BatchItems, 256 }, { ASOITEM_Protected, TRUE },
                           { TAG_DONE, 0 } };
   pool_plain = IExec->AllocSysObject(ASOT_MEMPOOL, tp);
   pool_locked = IExec->AllocSysObject(ASOT_MEMPOOL, tl);
   items = IExec->AllocSysObject(ASOT_ITEMPOOL, ti);
   if (!pool_plain || !pool_locked || !items) {
      printf("could not create: %s%s%s\n", pool_plain ? "" : "plain pool ",
             pool_locked ? "" : "locked pool ", items ? "" : "item pool");
      return 20;
   }
   unsigned seed = 12345;
   for (int i = 0; i < BATCH; i++) {
      seed = seed * 1103515245 + 12345;
      sizes[i] = 16 + ((seed >> 16) % 6) * 16;        /* 16..96 */
      order[i] = i;
   }
   for (int i = BATCH - 1; i > 0; i--) {                /* shuffled free order */
      seed = seed * 1103515245 + 12345;
      unsigned j = (seed >> 16) % (i + 1), t = order[i];
      order[i] = order[j];
      order[j] = t;
   }
   printf("%-24s %12s %12s   (ns per allocate+free, %d x %d)\n", "", "pairs", "batch",
          rounds, BATCH);
   for (auto &a : all) {
      double t0 = now_us();
      for (int r = 0; r < rounds; r++)
         for (int i = 0; i < BATCH; i++) {
            void *p = a.alloc(sizes[i]);
            *(volatile char *)p = 1;
            a.free(p, sizes[i]);
         }
      double pairs = (now_us() - t0) * 1000.0 / (rounds * (double)BATCH);
      t0 = now_us();
      for (int r = 0; r < rounds; r++) {
         for (int i = 0; i < BATCH; i++) {
            ptrs[i] = a.alloc(sizes[i]);
            *(volatile char *)ptrs[i] = 1;
         }
         for (int i = 0; i < BATCH; i++)
            a.free(ptrs[order[i]], sizes[order[i]]);
      }
      double batch = (now_us() - t0) * 1000.0 / (rounds * (double)BATCH);
      printf("%-24s %12.0f %12.0f\n", a.name, pairs, batch);
   }
   IExec->FreeSysObject(ASOT_ITEMPOOL, items);
   IExec->FreeSysObject(ASOT_MEMPOOL, pool_locked);
   IExec->FreeSysObject(ASOT_MEMPOOL, pool_plain);
   return 0;
}
