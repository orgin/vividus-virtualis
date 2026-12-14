#!/bin/sh
# Builds vividus.library and vividustest (library/build/), vividus.chip (chip/build/),
# vividusprobe and libflush (in their folders under tools/) for AmigaOS 4, in walkero's
# os4-gcc15 Docker image (needs sudo docker; OS4_IMAGE picks another image). The test
# programs: tests/build.sh.
set -e
cd "$(dirname "$0")"
image=${OS4_IMAGE:-walkero/amigagccondocker:os4-gcc15-3.7.0}
make -C library DOCKER_IMAGE="$image"
make -C chip DOCKER_IMAGE="$image"
tools/vividusprobe/build.sh
tools/libflush/build.sh
