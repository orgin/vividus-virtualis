#!/bin/sh
# builds scaleprobe (newlib) in walkero's os4-gcc15 Docker image
cd "$(dirname "$0")" && sudo docker run --rm -u $(id -u):$(id -g) -v "$PWD":/src -w /src \
    walkero/amigagccondocker:os4-gcc15-3.7.0 sh -c 'PATH=/opt/ppc-amigaos/bin:$PATH
    ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o scaleprobe scaleprobe.c -lauto' < /dev/null
