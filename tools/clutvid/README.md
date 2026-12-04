# clutvid

Measures and checks 8-bit (CLUT) screens on vividus.chip (work-list item 11; vividus.chip 1.31
draws them on the host GPU). A Shell command for the guest:

    clutvid W H FPS SECS     8-bit frames (WriteChunkyPixels, 1 byte a pixel) into a W x H window
                             on the Workbench, FPS a second (0: as fast as it can): a stand-in for a
                             video player on an 8-bit Workbench
    clutvid cycle FPS SECS   its own 8-bit screen; all 256 colours rotated FPS a second (LoadRGB32)
    clutvid still SECS       its own 8-bit screen in an 8-bit mode of the Workbench's size: a known
                             picture (x * 7 + y * 13) through palette 1 for SECS seconds, then
                             palette 2 for SECS seconds

The first two print the frames, the time each write took and the CPU they used: a task at
priority -100 counts first without the test (4 s), then during it. `[clutvid]` markers go to the
debug output, so the driver's statistics (`-DVGC_FLUSHSTATS`: updates per 5 s) can be cut
between them.

`still` is for checking what the host shows: read the picture during each phase with
`rfbshot.py` (QEMU's VNC server; with `-display egl-headless` QEMU's screendump has no surface)
and compare it with `stillcheck.py IMAGE 1` (or `2`), which prints the pixels that differ (the
mouse pointer's, if it is over the screen).

Build: `tools/clutvid/build.sh` (newlib, walkero's os4-gcc15 Docker image).
