#!/bin/sh
# Builds each compile-time test switch of vividus.chip and vividus.library once, warnings as
# errors (build only: nothing is kept), so that none of them rots unseen (review 12-13, D L15).
# The nightly runs it; exit 1 when one fails. Needs sudo docker, like the builds.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
image=${OS4_IMAGE:-walkero/amigagccondocker:os4-gcc15-3.7.0}
# every #ifdef switch of the sources; VGC_TEST_NO32 is a test build make_lha.sh refuses
CHIP="VGC_TIMING VGC_FLUSHSTATS VGC_OPSTATS VGC_GPUDELAY VGC_DIRECTACCESS VGC_DISPDEBUG VGC_CLUTMAINCTX
VGC_SLOT50LOG VGC_GPUSCROLL VGC_TEST_NO32 VGC_SYNCFLUSH VGC_NO_MAPPEDBARRIER VGC_NO_EARLY_TICK VGC_NOUPLOAD
VGC_NOCLUTGPU VGC_COMPDEBUG"
LIB="VGPU_NOTIFY_TIMING"
sudo docker run --rm -u "$(id -u):$(id -g)" -v "$here:/src" -e CHIP="$CHIP" -e LIB="$LIB" "$image" sh -c '
    export PATH=/opt/ppc-amigaos/bin:$PATH
    out=$(mktemp -d)
    fail=0
    one() { # dir switch
        if make -s -C /src/$1 variant EXTRA="-D$2 -Werror" OUT=$out/x > $out/log 2>&1; then
            echo "ok    $1 $2"
        else
            echo "FAIL  $1 $2"; sed -n 1,12p $out/log; fail=1
        fi
    }
    for d in $CHIP; do one chip $d; done
    for d in $LIB; do one library $d; done
    rm -rf $out
    exit $fail' < /dev/null
