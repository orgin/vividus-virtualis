#!/bin/sh
# Builds tbcheck (newlib) in walkero's os4-gcc15 Docker image (needs sudo docker).
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
image=${OS4_IMAGE:-walkero/amigagccondocker:os4-gcc15-3.7.0}
sudo docker run --rm -u "$(id -u):$(id -g)" -v "$root:/src" "$image" sh -c '
    export PATH=/opt/ppc-amigaos/bin:$PATH
    cd /src/tools/tbcheck &&
    ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -Wextra -Wno-unused-parameter \
        -o tbcheck tbcheck.c &&
    ppc-amigaos-strip --strip-all -R .comment tbcheck' < /dev/null
ls -la "$here/tbcheck"
