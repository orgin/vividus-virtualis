# allocbench

Cost of small allocations on AmigaOS 4 with clib4: clib4 `malloc`/`free`, C++ `new`/`delete`,
exec `AllocVecTags`/`FreeVec`, `AllocPooled`/`FreePooled` (unlocked and
`ASOPOOL_Protected`), an exec item pool, and size-class free lists refilled from a pool.
Sizes 16-96 bytes, freed at once (`pairs`) or in batches of 1000 in shuffled order (`batch`).

    ppc-amigaos-g++ -mcrt=clib4 -athread=native -O2 -o allocbench allocbench.cpp -lpthread
    allocbench [rounds]

(`tests/build.sh allocbench` runs the build in the Docker image.)
