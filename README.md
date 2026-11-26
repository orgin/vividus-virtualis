# Vividus virtualis

A virtio-gpu driver and a graphics card driver for AmigaOS 4 in QEMU, on QEMU's virtio-gpu with
virgl (3D on the host's GPU). The parts:

- `library/`: **vividus.library**, the virtio-gpu driver (sessions, contexts, resources, fenced
  submits, transfers, presents, blobs). Header `interfaces/vividus.h` (`VividusIFace`).
- `chip/`: **vividus.chip**, the graphics card driver (Kickstart module, board "Vividus",
  monitor `DEVS:Monitors/Vividus`): the virtio-gpu as AmigaOS's only graphics card.
- `probe/`: the first probe of the device, `tools/`: test programs and helpers (`mkkick.py`
  adds vividus.chip to a Kickstart).

vividus.chip and vividus.library work without any mesa.library: the Workbench and 2D on the
virtio-gpu. vividus.library is also what a virgl driver in Mesa needs for OpenGL on the host's
GPU, but no released mesa.library uses it: kas1e's `mesa.library` has no virgl driver and is not
compatible with Vividus.

Named 2026-11-26. Before that: virtiogpu.library, virtualgpu.chip, the VirtualGPU board/monitor,
ENV:VirtioGPU, vgputest; the history below keeps the names of its time.

## Stages of the probe (`probe/probe.c`)

1. Find and map the device: find PCI 1af4:1050, fix the 64-bit BAR whose upper half
   AmigaOS leaves at `0xffffffff`, read the virtio registers. Pass: VIRGL + VERSION_1.
2. One command round trip: control queue, GET_DISPLAY_INFO, GET_CAPSET_INFO.
3. A real 3D frame: context, render target, hand-written virgl clear, readback.
4. Readback into sm501 video memory, blitted into a window.
5. A triangle drawn with shaders, state objects and a vertex buffer (the big-endian test).

## Results

- Stage 1 PASSED (2026-11-20, QEMU 10.2.1 amigaone, AmigaOS 4.1 FE Update 3): device at
  0:11.0, INTx line 7 (MapInterrupt 23), no MSI-X. BAR4 low half 0x84244000 (AmigaOS's range
  record agrees, mapped 1:1), upper half 0xffffffff until the probe wrote 0; QEMU then maps
  it at 0x84244000. Virtio areas in BAR4: common 0x0000, isr 0x1000, device 0x2000,
  notify 0x3000 (multiplier 4). Features: VIRGL EDID CONTEXT_INIT RING_INDIRECT_DESC
  RING_EVENT_IDX VERSION_1 RING_RESET. Queues: control 256, cursor 16. 1 scanout, 2 capsets.
- Stage 2 PASSED (2026-11-20, `probe cmd`): reset, features VIRGL + VERSION_1 accepted
  (status 0x0b, then 0x0f with DRIVER_OK), control queue with 64 entries in one contiguous
  locked DMA block (AllocVecTags + StartDMA/GetDMAList), polled with
  VIRTQ_AVAIL_F_NO_INTERRUPT. Every command answered within one 20 ms poll tick.
  GET_DISPLAY_INFO: scanout 0 1280x800 enabled. Capsets: 1 VIRGL (version 1, 308 bytes) and
  2 VIRGL2 (version 2, 1408 bytes); both report GLSL 420 (this VM's GL 4.2), 8 render
  targets, 16 samples, 2048 texture array layers. QEMU printed nothing; the guest stayed up.
- Stage 3 PASSED (2026-11-20, `probe draw`): CTX_CREATE, RESOURCE_CREATE_3D (64x64 2D
  texture, B8G8R8A8, render target + sampler view), RESOURCE_ATTACH_BACKING (one entry in the
  DMA block), CTX_ATTACH_RESOURCE, SUBMIT_3D with a 23-word hand-written virgl stream
  (CREATE_SUB_CTX 1, SET_SUB_CTX 1, surface object, SET_FRAMEBUFFER_STATE, CLEAR colour 0 to
  1.0/0.4/0.2/1.0), TRANSFER_FROM_HOST_3D: all 4096 pixels read back as 33 66 ff ff
  (B G R A), none left at the 0xAA fill. Clean-up commands all answered OK_NODATA. Every word
  of the stream and the float colour were written little-endian (byte-swapped stores).
- Stage 4 PASSED (2026-11-20, `probe show`): Workbench is 1920x1080, 16-bit R5G6B5PC (little-endian
  RGB565) on board 0 "SiliconMotion 502" (65016 KB video memory). A 320x200 friend bitmap,
  locked with `LockBitMapToBoardTags` (meant for 3D drivers: keeps it in video memory without
  locking the card), sat at 0x8120aaa0 (offset 0x120aaa0 into the sm501's BAR0, 640 bytes per
  row). That address was the resource's backing (the BAR is mapped 1:1, so CPU address = physical),
  the resource used the matching virgl format B5G6R5_UNORM (7), and TRANSFER_FROM_HOST_3D wrote
  straight into video memory with stride 640: all 64000 pixels read 26 fb (0xFB26 = R 31, G 25,
  B 6). After the device reset, `BltBitMapRastPort` copied the bitmap into a window; a QEMU
  screendump shows exactly 64000 pixels of (248,100,48) at 205,181 to 524,380, the window's inner
  area. No guest CPU copy of the pixels.
- Stage 5 PASSED (2026-11-20, `probe tri`): one SUBMIT_3D of 213 words (protocol from
  virglrenderer 1.2.0, the installed version): blend (colour mask RGBA, no blending),
  depth/stencil/alpha (all off), rasterizer (depth clip, half-pixel centres), vertex elements (two
  R32G32B32A32_FLOAT attributes, stride 32), a vertex and a fragment shader as TGSI text (125 and
  129 bytes, tgsi_dump format: pass-through position + GENERIC[0] colour), viewport with a
  negative y scale (gallium y = 0 at the top, as Mesa does for windows), the 96 bytes of vertices
  as RESOURCE_INLINE_WRITE into a vertex buffer resource (PIPE_BUFFER, R8_UNORM, bind
  VERTEX_BUFFER), a clear to the background, DRAW_VBO of 3 vertices. Readback into the video
  memory bitmap (R5G6B5PC): background in all four corners, the three vertex colours near their
  vertices, the centre blend 65 64 123 (want 64 64 128), exactly 20480 covered pixels (32 % of
  64000), upright (NDC y = +1 at memory row 0). QEMU logged nothing.
  Big-endian rules confirmed: every stream word, float and vertex value stored byte-swapped
  (little-endian); text (the shaders) packed four bytes per word in memory order, so each word is
  built little-endian and then byte-swapped like any other.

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

## Driver plan and status

The real driver (`vividus.library`) was built in milestones D1 to D6.

- `library/`: `vividus.library` 1.1 + `vividustest`. D1 to D6 PASSED 2026-11-20; 1.1 (2026-11-21)
  presents 4x faster (160-190 frames per second, no fence wait, batched commands). Details and
  results in `library/README.md`).

## Running

- Guest: QEMU's AmigaOne (`qemu-system-ppc -machine amigaone`) with `-device virtio-gpu-gl-pci`
  (and `blob=true,hostmem=256M` for the shared board memory) and a display with OpenGL, for
  example `-display sdl,gl=on`. QEMU must be built with virgl: `qemu-system-ppc -device help`
  lists `virtio-gpu-gl-pci`.
- Build: `./build.sh` (needs `sudo docker`), then copy `probe/probe` to the guest and run
  `probe`, `probe fix`, `probe read`, `probe cmd`, `probe draw`, `probe show [seconds]` or
  `probe up` (sets the device up and leaves it running, for the reboot test) or
  `probe tri [seconds]`.
- Screendump while `probe show` holds its window: QMP `screendump`.
