# vividus.chip

AmigaOS 4 graphics card driver (a Picasso96 board driver) for QEMU's virtio-gpu: the virtio-gpu
becomes AmigaOS's graphics card, board "Vividus", with the monitor `DEVS:Monitors/Vividus`. It is
a Kickstart module and talks to the device through vividus.library, which must be in the
Kickstart too. The version is in `src/vgc.h` (`VGC_VERSTRING`). The top-level `README.md`
describes how to build and install it.

## What it does

- **Screens:** 8-bit (CLUT), 16-bit (RGB16PC) and 32-bit (ARGB32), in the sizes listed by the
  monitor's `MODE` tool types (640x480 to 3840x2160). Each is shown at the refresh rate the host
  display reports (EDID; 60 Hz when QEMU passes none), with vertical blank for `WaitTOF` and
  `WaitVerticalSync`.
- **Screen updates:** graphics.library draws into the screen bitmap in board memory. A flush task
  sends the host what changed, at most once per refresh, as rectangles. Updates get at most half
  of the host's time. One that has to wait goes as soon as it may (1.41), and in front of a
  full-screen program a refresh that finds nothing new waits for the program's next frame.
- **Board memory:**
  - with `-device virtio-gpu-gl-pci,blob=true,hostmem=...`, in memory shared with the host;
  - otherwise in AmigaOS's RAM: 128 MB, or 64 MB when the machine has less than about 700 MB. A
    composited Workbench keeps three bitmaps of the screen's size in it and a full-screen program
    one more. A program's screen that no longer fits is not shown (the display goes blank).
- **2D drawing (fills, copies, lines, templates):**
  - on the AmigaOS CPU by default;
  - large operations on the host's graphics card when board memory is shared;
  - on the host CPU on Celeritas, a QEMU build with an accelerator device for this.

  Every one of them draws exactly what graphics.library's own code draws (`tests/gfxtest`).
- **Window compositing:** the Workbench's window effects (translucency, fades, moves) are blended
  by the board, with the same results as graphics.library's software (`tests/comptest`). The CPU
  does it, or the host's graphics card when board memory is shared.
- **8-bit screens:** the host's graphics card converts them through the palette. A self-test at
  start-up checks that path; if it fails, the CPU converts them. `SetEnv SAVE Vividus/GpuClut 0`
  has the CPU convert them anyway. On some hosts that is cheaper.
- **GL windows:** vividus.library writes GL frames straight into their window's bitmap on the
  board, and tells the flush task what changed.

`vividusprobe` (in `tools/`) shows which of these paths a system uses and why.

## Files

- `src/vgc.h`: the driver's internals and its version.
- `src/lib.c`: the library: its resident and its interface.
- `src/board.c`: gets vividus.chip loaded for the virtio-gpu (`pcigraphics.card` only knows its
  own table).
- `src/init.c`: `HardwareInit`: the vividus.library session, the host display, board memory, the
  BoardInfo and the screen modes.
- `src/display.c`: display state: mode, the bitmap shown, palette, display on and off.
- `src/flush.c`: the flush task and the vertical blank.
- `src/blit.c`: board memory and the 2D functions on the CPU.
- `src/gpu.c`: 2D on the host's graphics card.
- `src/host2d.c`: 2D on the host CPU (Celeritas).
- `src/compose.c`, `src/composite.c`: what the compositor writes, and `CompositeTags` on the
  board.
- `src/clut.c`: 8-bit screens on the host's graphics card.
- `include/vgcboard.h`: the parts of AmigaOS 4's Picasso96 board interface the driver uses. The
  OS4 SDK does not publish them; the structure offsets the driver relies on are checked at
  compile time.
- `include/celeritas_accel.h`: Celeritas's accelerator interface.
- `monitor/Vividus.info`: the monitor's icon, with its tool types.

## Building

`make` builds `build/vividus.chip` in walkero's os4-gcc15 Docker image (needs `sudo docker`).
`make variant EXTRA=-D... OUT=...`, run inside the image, makes a test build. The switches are
listed in `tools/build_variants.sh`, which builds each of them once.

## Logs

The driver logs to the debug buffer (`DumpDebugBuffer`, or QEMU's serial output). Every line
starts with `[vividus.chip]`: the board memory, the 2D and compositing paths it took, and the
results of its self-tests.
