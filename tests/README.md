# Tests

Programs that check vividus.chip and vividus.library against AmigaOS's own code, and programs
that measure. They run in the AmigaOS guest, as Shell commands, unless noted. vividus.library's
own test program, vividustest, is in `library/tests/`.

`tests/build.sh` builds them all into their folders (for example `tests/gfxtest/gfxtest`);
`tests/build.sh gfxtest comptest` builds only the named ones. Like the drivers, they are built in
walkero's os4-gcc15 Docker image.

## Checks

| Program | What it checks |
|---|---|
| `gfxtest` | A board's 2D drawing against graphics.library's own: `gfxtest record FILE` draws a fixed set of tests with a board that leaves drawing to graphics.library (vividus.chip built with `-DVGC_DIRECTACCESS`) and saves what each shows; `gfxtest compare FILE` draws them with a board that draws itself (templates, patterns, lines, planar and minterm blits) and counts the pixels that differ. |
| `comptest` | A board's `CompositeTags` against graphics.library's software (`comptest16`: the same on 16-bit screens). |
| `scaleprobe` | Which source pixel graphics.library's software `CompositeTags` samples for each destination pixel of a scaled composite, and its alpha factors: what the board's compositing has to match. |
| `clutvid` | 8-bit screens: what video-like frames into a window and colour cycling on its own screen cost the CPU, and (`clutvid still`, with `stillcheck.py` on the host) whether the host shows a known picture exactly. `README.md` has the details. |
| `readpix` | Reads the centre pixel of a window three ways, through the window, through the screen, and from the bitmap's memory, to find where graphics.library reads from. |
| `scrdump` | Writes the frontmost screen's bitmap as the host reads it, to compare with the host's picture. |
| `lockbm` | Locks and unlocks the Workbench screen's bitmap many times, to count what a lock costs the board driver. |
| `nocomp` | Opens a Workbench-like public screen without compositing and makes it the default public screen, so programs open there. |
| `listmodes` | Lists every display mode: ID, size, depth and name. |

## Measurements

| Program | What it measures |
|---|---|
| `gfx2d` | 2D speed through graphics.library in a 640x400 window: fills, blits, scrolls, text, lines. |
| `copybench` | Copy speeds of the emulated CPU in RAM and in board memory (`copybench2`: the board's own 2D loops against faster variants, AltiVec where the CPU has it). |
| `allocbench` | The cost of small allocations with clib4, exec's allocators and memory pools. |
| `tbcheck` | The CPU's time base against timer.device, and which CPU family exec reports. |
| `timertest` | How late timer.device's replies come, per unit (microhz, vblank, waituntil). |
| `toftest` | The intervals between `WaitTOF` calls: the frame rate a program that waits for each frame gets. |
| `gapcheck` | Gaps in a busy task's run: time it did not run, or the whole emulated CPU stopped. |
| `guestprof` | A sampling profiler for the guest: which AmigaOS code the emulated CPU runs. It runs on the host, over QEMU's monitor; `pcname` runs in the guest. `README.md` has the details. |

## Debugging aids

| Program | What it is for |
|---|---|
| `lockdump` | Lists who holds and who waits for the layer locks of every screen: for a frozen display. |
| `titlespam` | Sets a window's title many times a second. With a Shell window resized meanwhile, AmigaOS 4.1 freezes (an AmigaOS bug, without any Vividus part). |
