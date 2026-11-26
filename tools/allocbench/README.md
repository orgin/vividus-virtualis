# allocbench

Cost of small allocations on AmigaOS 4 with clib4: clib4 `malloc`/`free`, C++ `new`/`delete`,
exec `AllocVecTags`/`FreeVec`, `AllocPooled`/`FreePooled` (unlocked and
`ASOPOOL_Protected`), an exec item pool, and size-class free lists refilled from a pool.
Sizes 16-96 bytes, freed at once (`pairs`) or in batches of 1000 in shuffled order (`batch`).

    ppc-amigaos-g++ -mcrt=clib4 -athread=native -O2 -o allocbench allocbench.cpp -lpthread
    allocbench [rounds]

Results on the QEMU AmigaOne guest (G3 under TCG, 4 runs at host load 10-20, ns per
allocate+free): clib4 malloc 2100-10600, new/delete 3500-11300, AllocVecTags 11500-30400,
AllocPooled 2500-9700, item pool 930-5700, free lists 65-280.
