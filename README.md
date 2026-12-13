# Vividus virtualis

A virtio-gpu driver and a graphics card driver for AmigaOS 4 in QEMU, on QEMU's virtio-gpu with
virgl (3D on the host's GPU). The parts:

- `library/`: **vividus.library**, the virtio-gpu driver (sessions, contexts, resources, fenced
  submits, transfers, presents, blobs). Header `interfaces/vividus.h` (`VividusIFace`);
  `library/README.md` has the methods, the start-up and the tests.
- `chip/`: **vividus.chip**, the graphics card driver (Kickstart module, board "Vividus",
  monitor `DEVS:Monitors/Vividus`): the virtio-gpu as AmigaOS's only graphics card.
- `tools/vividusprobe/`: **vividusprobe**, a Shell command that lists what the drivers use on a
  system and why where something is off (for test reports).
- `tools/`: test programs and helpers (`mkkick.py` adds vividus.chip to a Kickstart).
- `docs/attic/`: code kept for reference only, among it `probe/`, the first probe of the device.

vividus.chip and vividus.library work without any mesa.library: the Workbench and 2D on the
virtio-gpu. vividus.library is also what a virgl driver in Mesa needs for OpenGL on the host's
GPU, but no released mesa.library uses it: kas1e's `mesa.library` has no virgl driver and is not
compatible with Vividus.

## The probe (`docs/attic/probe/probe.c`)

The first test of the device, in five stages (kept for reference: the drivers grew out of it,
and it is no longer tested):

1. Find and map the device: find PCI 1af4:1050, fix the 64-bit BAR whose upper half
   AmigaOS leaves at `0xffffffff`, read the virtio registers. Pass: VIRGL + VERSION_1.
2. One command round trip: control queue, GET_DISPLAY_INFO, GET_CAPSET_INFO.
3. A real 3D frame: context, render target, hand-written virgl clear, readback.
4. Readback into sm501 video memory, blitted into a window.
5. A triangle drawn with shaders, state objects and a vertex buffer (the big-endian test).

What the driver takes from it:

- AmigaOS leaves the upper half of the device's 64-bit BAR at `0xffffffff`. Once it is 0, QEMU
  maps the BAR where AmigaOS's range record says, 1:1 (CPU address = physical address).
- virgl is little-endian: every stream word, float and vertex value is stored byte-swapped on the
  big-endian PowerPC. Text (the TGSI shaders) is packed four bytes per word in memory order, so
  each word is built little-endian and then byte-swapped like any other.
- A resource's backing can be a bitmap in a graphics card's video memory (locked with
  `LockBitMapToBoardTags`): a transfer from the host then lands straight in video memory,
  with no copy of the pixels by the AmigaOS CPU.
- Drawing for a window uses a viewport with a negative y scale, as Mesa does for windows
  (gallium's y = 0 is the top row).

## QEMU 10.2 deadlock on device reset

The first `probe show` run hung QEMU for good (all threads asleep, monitor and QMP dead; only
`kill -9` helped). Backtraces: the vCPU thread was in `virtio_gpu_reset` (the guest's write of 0
to the status register), waiting for the main thread to run the reset bottom half; the main
thread was refreshing the sm501 display (`graphic_hw_update` -> `memory_region_snapshot_and_clear_dirty`
-> `do_run_on_cpu`), waiting for the vCPU. It struck when the reset came right after the window
closed, with the display busy. Known upstream: Akihiko Odaki's "virtio-gpu: Do not wait for the
main thread during reset" (v2, April 2026) removes the wait.

Not fixed in any QEMU (checked 2026-11-20): 10.2.1, 11.0.5, 11.1.3, 11.2.0-rc1 and master
(11.1.91) all still wait in `virtio_gpu_reset`. The v2 series has one Reviewed-by (patch 1); in
May 2026 Alex Bennée still saw a hang with it applied (about 1 in 100 runs of the upstream test,
cause not found), and the thread stops there. A newer QEMU download does not help.

A guest reboot does not reset the device either: `probe up` left it at status 0x0f, OS4's
ColdReboot (a software reboot on QEMU's amigaone: no new boot loader output, uptime counter kept
running) restarted AmigaOS, and `probe read` afterwards still found status 0x0f with queue 0 at
64 entries (only the BAR5 fix was lost). So a driver that starts after a warm reboot finds the
device live, with bus mastering on and rings pointing into the old session's memory, and has to
reset it: the deadlock risk comes at every warm reboot, not just during development. Only a QEMU
start (or `system_reset` from the monitor) gives status 0.

Rules that follow, for the probe and the driver:
- skip the reset when the status already reads 0 (after a QEMU start);
- never reset while the screen is changing (the probe resets before it opens its window);
- a driver that finds the device live needs either a QEMU with the fix or a way to take the device
  over without a full reset (RING_RESET is offered: per-queue reset; host objects of the old
  session would need cleaning up by id);
- for real use, the fix has to reach upstream QEMU.

## Running

- Guest: QEMU's AmigaOne (`qemu-system-ppc -machine amigaone`) with `-device virtio-gpu-gl-pci`
  (and `blob=true,hostmem=256M` for the shared board memory) and a display with OpenGL, for
  example `-display sdl,gl=on`. QEMU must be built with virgl: `qemu-system-ppc -device help`
  lists `virtio-gpu-gl-pci`.
- The probe: `./build.sh` (needs `sudo docker`) builds it; copy `docs/attic/probe/probe` to the guest and run
  `probe`, `probe fix`, `probe read`, `probe cmd`, `probe draw`, `probe show [seconds]` or
  `probe up` (sets the device up and leaves it running, for the reboot test) or
  `probe tri [seconds]`.
- Screendump while `probe show` holds its window: QMP `screendump`.

## Licence

vividus.library and its SDK headers (`library/src/`, `library/include/`) are MIT: see
`library/LICENSE`. The rest of the repository has no licence yet.
