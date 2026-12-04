#!/bin/sh
# builds copybench2 (item 10, 2026-12-04): cb_chip.c with vividus.chip's flags, cb_vec.c with AltiVec, newlib main
cd "$(dirname "$0")" && sudo docker run --rm -u $(id -u):$(id -g) -v "$PWD":/src -w /src \
    walkero/amigagccondocker:os4-gcc15-3.7.0 sh -c 'PATH=/opt/ppc-amigaos/bin:$PATH
    ppc-amigaos-gcc -O2 -Wall -fno-builtin -c -o cb_chip.o cb_chip.c &&
    ppc-amigaos-gcc -O2 -Wall -maltivec -mabi=altivec -c -o cb_vec.o cb_vec.c &&
    ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o copybench2 copybench2.c cb_chip.o cb_vec.o -lauto &&
    rm -f cb_chip.o cb_vec.o' < /dev/null
