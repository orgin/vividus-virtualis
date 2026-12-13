#!/bin/sh
# Builds the first probe (docs/attic/probe, kept for reference) for AmigaOS 4 (newlib) in walkero's os4-gcc15 Docker image.
set -e
here=$(cd "$(dirname "$0")" && pwd)
image=${OS4_IMAGE:-walkero/amigagccondocker:os4-gcc15-3.7.0}
sudo docker run --rm -u "$(id -u):$(id -g)" -v "$here:/src" "$image" sh -c '
    export PATH=/opt/ppc-amigaos/bin:$PATH
    cd /src/docs/attic/probe && ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -Wextra -o probe probe.c' < /dev/null
ls -la "$here/docs/attic/probe/probe"
