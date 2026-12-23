# vividusprobe

A Shell command that lists what Vividus uses on this system, one line per part, with the
reason where something is off. Made for test reports.

    vividusprobe

The lines: the versions of vividus.library, vividus.chip and mesa.library (or that one is
missing); whether the virtio-gpu is there and has 3D; the host's GPU (from the virgl
capabilities); interrupts, host memory (blob), EDID and the warm-reboot restart (RING_RESET);
the Workbench screen's card, size, depth and compositing; vividus.chip's board memory, 2D
copies and fills, window effects, screen updates and 8-bit screens; the GL frames since start-up by the way
they went; host errors; and the `ENV:Vividus/` variables that are set.

It works with any mix of installed parts. Each library is looked for before use, and a
method is only called when the library's version has it (`GetFeatures` needs vividus.library
1.16, the display driver's lines vividus.chip 1.12). On Celeritas with its accelerator device,
vividus.chip 1.19 has the host CPU draw its 2D (host 2D); with vividus.library 1.21 the 2D and
window-effect lines then say "Via host CPU (Celeritas host 2D)", with the requests done and
refused since start-up. 1.3: with vividus.library 1.24, the GL frames into the screen that the
host GPU wrote (`ENV:Vividus/GpuDirect` 1) are counted apart ("into the screen via host GPU").
1.4: an "8-bit screens" line: drawn by the host GPU from their bytes and palette (vividus.chip
1.31, reported by vividus.library 1.25) or converted by the AmigaOS CPU, with the reason.
1.5: "Via CPU (ENV:Vividus/GpuClut is 0)" when that setting has the CPU convert them (vividus.chip
1.34 with vividus.library 1.26), and which part is too old when the variable is set but ignored.
1.6: "the host memory reads far slower than RAM" as the reason why the board's memory is in RAM
(vividus.chip 1.37 with vividus.library 1.29).
mesa.library is never opened: its version
comes from the library list or from its file. With vividus.library it opens one session (which
starts the virtio-gpu if nothing has yet) to read the host's GPU name, and closes it again.

Build (newlib, in walkero's os4-gcc15 Docker image; needs `sudo docker`):

    tools/vividusprobe/build.sh
