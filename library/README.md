# vividus.library

AmigaOS 4 driver for QEMU's virtio-gpu with virgl (3D): the host GPU through
`-device virtio-gpu-gl-pci`. Version 1.3 (`$VER: vividus.library 1.3 (24.11.2026)`).
Interface `main` version 1. Made for a virgl winsys in Mesa: the interface follows the Linux
virtio-gpu DRM interface that Mesa's Linux winsys uses.

## Files

- `include/libraries/vividus.h`: constants, error codes, structures.
- `include/interfaces/vividus.h`, `include/proto/vividus.h`: the interface.
- `src/vgpu.c`: the library (no C library, built with `-nostdlib`).
- `tests/vividustest.c`: the test program.
- `make`: builds `build/vividus.library` and `build/vividustest` in walkero's os4-gcc15 Docker
  image (needs `sudo docker`).

## Methods

All return 0 (`VGPU_OK`) or a `VGPU_ERR_*` code unless noted. Contexts and resources belong to
the session that created them.

| Method | Linux equivalent | Notes |
|---|---|---|
| `OpenSession(&s)` | open the DRM device | Starts the device on first use (see "Start-up"). `VGPU_ERR_NODEVICE` without a virtio-gpu with 3D. |
| `CloseSession(s)` | close | Destroys the session's resources (after they are idle) and contexts. |
| `GetParam(s, param, &value)` | GETPARAM | 3D_FEATURES 1, CAPSET_QUERY_FIX 1, SUPPORTED_CAPSET_IDS (bit mask), blob/host-visible/cross-device/context-init 0. |
| `GetCaps(s, capset, version, buf, size, &actual)` | GET_CAPS | Raw little-endian capability set as the host sent it (cached at start-up). |
| `CreateContext(s, name, &ctx)` / `DestroyContext(s, ctx)` | CONTEXT_INIT (implicit on Linux) | Up to 64 contexts in the system. |
| `CreateResource(s, ctx, params, &handle)` | RESOURCE_CREATE | Host resource, backing of `params->size` bytes (scatter-gather, any size), attached to `ctx` if not 0. The handle is the host's resource id. |
| `DestroyResource(s, handle)` | GEM close | Waits until idle. |
| `MapResource(s, handle)` | MAP + mmap | CPU address of the backing; always mapped. |
| `ResourceInfo(s, handle, &info)` | RESOURCE_INFO | Handle, size, backing. |
| `Submit(s, ctx, words, n, handles, nh, &fence)` | EXECBUFFER | Copies the virgl stream (little-endian words), sends it fenced, does not wait. The resources in `handles` stay busy until the fence. |
| `TransferToHost / TransferFromHost(s, ctx, handle, box, level, stride, layerStride, offset)` | TRANSFER_TO/FROM_HOST | Fenced, does not wait. Stride 0: the host derives it. |
| `Wait(s, handle, timeoutMs)` | WAIT | Until the resource's last fence; 0 = only check (`VGPU_ERR_BUSY`), < 0 = no limit. After a transfer from the host the cache is invalidated so the CPU sees the data. Since 1.2 a resource whose last fence is known to be done (and has no read-back pending) returns at once, without polling the device: Mesa asks once per draw. |
| `WaitFence(s, fence, timeoutMs)` | sync_wait on a fence fd | Same timeouts. |
| `PresentToRastPort(s, ctx, handle, box, rp, dx, dy)` | (AmigaOS only) | Reads `box` of a 2D resource straight into an off-screen bitmap in video memory and blits it to `rp` at `dx, dy`. The resource must be in the format of `rp`'s bitmap (`VGPU_ERR_FORMAT` otherwise). Does not wait for fences: the host handles commands in order and the readback makes it finish the drawing. Its commands go out together with one notify; only the last answer is waited for. |
| `GetStatus(&status)` | (debug) | Device state, interrupts, sessions, objects, fences, host errors. |
| `PresentToRastPortAsync(s, ctx, handle, box, rp, dx, dy)` | (AmigaOS only, 1.3) | `PresentToRastPort` that returns once the commands are queued (about 1 ms instead of waiting for the host). The library's helper task ("vividus present", priority 1, started on first use, stopped when the last session closes) blits the picture when the host has copied it. Before blitting it checks, with the screen's `Layer_Info` locked, that the window's layer still exists; a picture whose window has closed is dropped. A present still in flight in the same session is waited for first. A RastPort without a window layer falls back to the synchronous present. `ENV:Vividus/SyncPresent` = 1 makes it synchronous (for comparisons). |
| `PresentFinish(s)` | (AmigaOS only, 1.3) | Waits until the session's last asynchronous present has been shown (or dropped). `CloseSession` and the synchronous present do this too. |

Methods added in 1.3 are at the end of the interface: check the library's version (1.3 or newer)
before calling them. Programs written for 1.2 run unchanged.

## Start-up

1. Finds PCI 1af4:1050, locks it exclusively, writes 0 to the upper half of the 64-bit BAR
   (AmigaOS leaves it at 0xffffffff), enables memory, bus mastering and INTx.
2. Status 0 (QEMU just started): normal virtio 1.x start, features VIRGL, VERSION_1 and
   RING_RESET.
3. Status DRIVER_OK with RING_RESET negotiated (an earlier session: OS4's reboot does not
   reset the device): **takeover** without a device reset, because a guest-side device reset can
   deadlock QEMU (all versions up to 11.2-rc1). Only the control queue is reset, then the
   earlier session's contexts and resources are destroyed by id (resource ids are kept dense
   for this; the scan stops after 256 unknown ids).
4. Anything else: device reset (logged as a warning), then 2.

Interrupts: an interrupt server on the device's INTx line (`MapInterrupt`), returning 0 so a
shared line keeps working. `ENV:Vividus/Poll` = 1 polls instead. `ENV:Vividus/Debug` = 1
or 2 logs to the debug buffer (`DumpDebugBuffer`); 2 also logs a timing summary every 100
asynchronous presents (queueing, the host's answer, the blit, and how long the caller waited);
3 also logs Present's timings.

Waiting: quick polls for at most 100 microseconds (1.3; 1.2 polled 50 rounds, which under
emulation kept the CPU busy for up to 14 ms), then the interrupt signal plus a timer.device
request (no 20 ms `Delay` ticks).

Requests (1.3): request and response buffers up to 64 KB come from a pool of locked, contiguous
blocks whose physical addresses are known, so a command costs no allocation and no DMA mapping
(1.2: three allocations, `StartDMA`/`GetDMAList`/`EndDMA` and three frees per command). Up to
32 small (4 KB) and 8 large (64 KB) entries are kept; larger requests use the old path. **Nudge:** QEMU before 11.0 signals fences only when it polls virglrenderer,
after each queue notify or every 10 ms. While a task waits, the library notifies the queue every
`ENV:Vividus/NudgeUs` microseconds (default 1000), which roughly halves fence waits on QEMU
10.2 here (~17 ms to 7-11 ms). `ENV:Vividus/Nudge` = 0 turns it off. QEMU 11
signals fences from its own thread and ignores the empty notify.

## Tests (vividustest)

| Command | Result 2026-11-20 (QEMU 10.2.1, virglrenderer 1.2.0, host GL 4.2) |
|---|---|
| `caps`, `reopen 100` | both capsets, GLSL 420; 100 open/session/context/close rounds, 0 bytes lost |
| `clear`, `tri` | 4096 of 4096 pixels; triangle exact (corners, vertex colours, centre, 20480 pixels) |
| `stress 1000` | 1000 fenced submits in 0.44 s, all signalled, last result right, interrupts on |
| `tex 1024` | 1024x1024 texture (4 MB scatter-gather backing), indexed textured quad, 1048576 of 1048576 texels exact |
| `leak` + parallel runs | closing a session frees its objects; `stress 20000` and `tex 1024` at the same time both pass |
| `present 300` | 300 frames 320x240 into a window: 160-190 frames per second (1.0: 41) |
| `presentprof [n [w h]]` | time of each step, in microseconds (2026-11-21, 1.1): fenced command + WaitFence 7600 (1.0: 22400), Present 4600 (typically 1200; about one in six takes 7-17 ms while QEMU refreshes its display), whole frame 5200 (1.0: 22200), blit 47 |
| `hold`, warm reboot, `status`, `tri`, `tex` | 10 of 10 warm reboots taken over without a device reset, leftovers removed, `tri` and `tex` pass after each |
| `expunge` | unloads the library (development) |
| `presentasync [frames]` | 1.3: as `present`, with `PresentToRastPortAsync`; the last picture is checked in the window after `PresentFinish` |
| `asyncclose [n]` | 1.3: n windows, each closed right after an asynchronous present (the picture may still be in flight), then `PresentFinish`: no blit into a closed window, no hang |

Results with 1.3 (2026-11-24, QEMU 11.0.1): every command above passes. `stress 1000` 8 ticks
(1.2: 35), `tex 1024` 3 ticks (7), `present 300` 220 frames per second (160-190),
`presentasync 300` 227, `asyncclose 60` passes (with `Debug` 2 the log shows a picture dropped
for a closed window), `presentprof 60 640 480`: present with own backing 3.8 ms (7.5), whole
frame 5.9 ms (11.9). The helper task is gone after the last session closes.

Known limits: no blob resources (no host-visible memory), no sharing between processes, one
virtio-gpu.

Fence times measured here are not typical: this test machine is itself a VM whose OpenGL is
virgl on the outer host's GPU, so every GL fence goes
through a second virtio-gpu. A fence takes 7-11 ms on QEMU 10.2.1 and on 11.0.1 alike (11.0.1:
all tests pass, `present 300` 163-181 frames per second, fence + WaitFence 9600-10200 us). On a
host with a real GPU, QEMU 11's async fences should be far faster. Presentation does not wait for
fences, so it is not affected.
