#!/bin/sh
# Builds libflush (newlib) in walkero's os4-gcc15 Docker image (needs sudo docker).
set -e
here=$(cd "$(dirname "$0")" && pwd)
image=${OS4_IMAGE:-walkero/amigagccondocker:os4-gcc15-3.7.0}
sudo docker run --rm -u "$(id -u):$(id -g)" -v "$here:/src" -w /src "$image" sh -c '
    export PATH=/opt/ppc-amigaos/bin:$PATH
    ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o libflush libflush.c' < /dev/null
ls -la "$here/libflush"
