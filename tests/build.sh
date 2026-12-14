#!/bin/sh
# tests/build.sh [NAME...]: builds the test programs (all of them, or the named ones) for
# AmigaOS 4 in walkero's os4-gcc15 Docker image (needs sudo docker; OS4_IMAGE picks another
# image). Each program is built into its own folder, e.g. tests/gfxtest/gfxtest. Stops at the
# first program that does not build.
set -e
here=$(cd "$(dirname "$0")" && pwd)
image=${OS4_IMAGE:-walkero/amigagccondocker:os4-gcc15-3.7.0}
all=$(cd "$here" && for d in */; do echo "${d%/}"; done)
[ $# -gt 0 ] || set -- $all
names=
for t in "$@"; do
    t=${t%/}
    case " $(echo $all) " in *" $t "*) ;; *) echo "tests/build.sh: no test program \"$t\"" >&2; exit 1 ;; esac
    names="$names $t"
done
sudo docker run --rm -u "$(id -u):$(id -g)" -v "$here:/tests" -w /tests "$image" sh -c '
export PATH=/opt/ppc-amigaos/bin:$PATH
set -e
cc() { ppc-amigaos-gcc -mcrt=newlib -O2 -Wall "$@"; }
for t in "$@"; do
    echo "$t"
    cd "/tests/$t"
    case $t in
    allocbench)
        ppc-amigaos-g++ -mcrt=clib4 -athread=native -O2 -o allocbench allocbench.cpp -lpthread ;;
    comptest)
        cc -o comptest comptest.c -lauto
        cc -o comptest16 comptest16.c -lauto ;;
    copybench)
        cc -o copybench copybench.c -lauto
        rc=0
        ppc-amigaos-gcc -O2 -Wall -fno-builtin -c -o cb_chip.o cb_chip.c &&
            ppc-amigaos-gcc -O2 -Wall -maltivec -mabi=altivec -c -o cb_vec.o cb_vec.c &&
            cc -o copybench2 copybench2.c cb_chip.o cb_vec.o -lauto || rc=1
        rm -f cb_chip.o cb_vec.o
        [ $rc = 0 ] ;;
    guestprof)
        cc -o pcname pcname.c -lauto ;;
    scrdump)
        cc -Wextra -Wno-unused-parameter -o scrdump scrdump.c -lauto ;;
    tbcheck)
        cc -Wextra -Wno-unused-parameter -o tbcheck tbcheck.c
        ppc-amigaos-strip --strip-all -R .comment tbcheck ;;
    *)
        cc -o "$t" "$t.c" -lauto ;;
    esac
done' sh $names < /dev/null
