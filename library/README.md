# vividus.library

AmigaOS 4 driver for QEMU's virtio-gpu with virgl (3D): the host GPU through
`-device virtio-gpu-gl-pci`. Its version is in `src/vividus_rev.h`.
Interface `main` version 1. Made for a virgl winsys in Mesa: the interface follows the Linux
virtio-gpu DRM interface that Mesa's Linux winsys uses.

## Files

- `include/libraries/vividus.h`: constants, error codes, structures.
- `include/interfaces/vividus.h`, `include/proto/vividus.h`: the interface.
- `src/vgpu.c`: the library (no C library, built with `-nostdlib`); 1.31: its topics in
  `src/vgpu_*.c`, included by `vgpu.c` in order (one translation unit: everything stays static;
  `vgpu.c`'s head comment lists them).
- `include/private/virgl_stream.h`: the virgl command stream as Vividus's own code builds it
  (the library's GPU present, vividus.chip, vividustest); not part of the interface.
- `tests/vividustest.c`: the test program.
- `make`: builds `build/vividus.library` and `build/vividustest` in walkero's os4-gcc15 Docker
  image (needs `sudo docker`). `make variant EXTRA=-D... OUT=...` (inside the image) is a test
  build; `tools/build_variants.sh` builds every test switch of the library and the chip.
- `LICENSE`: the library and its SDK headers are MIT.

## Methods

All return 0 (`VGPU_OK`) or a `VGPU_ERR_*` code unless noted. Contexts and resources belong to
the session that created them.

| Method | Linux equivalent | Notes |
|---|---|---|
| `OpenSession(&s)` | open the DRM device | Starts the device on first use (see "Start-up"). `VGPU_ERR_NODEVICE` without a virtio-gpu with 3D. |
| `CloseSession(s)` | close | Destroys the session's resources (after they are idle) and contexts. |
| `GetParam(s, param, &value)` | GETPARAM | 3D_FEATURES 1, CAPSET_QUERY_FIX 1, SUPPORTED_CAPSET_IDS (bit mask); RESOURCE_BLOB 1 and HOST_VISIBLE (the size of the shared memory) when QEMU has `blob=true,hostmem=`, otherwise 0; CROSS_DEVICE and CONTEXT_INIT 0. |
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
| `PresentToRastPort(s, ctx, handle, box, rp, dx, dy)` | (AmigaOS only) | Reads `box` of a 2D resource straight into an off-screen bitmap in video memory and blits it to `rp` at `dx, dy`. The resource must be in the format of `rp`'s bitmap (`VGPU_ERR_FORMAT` otherwise; 1.36: for a window on an 8-bit screen any 32- or 16-bit one). Does not wait for fences: the host handles commands in order and the readback makes it finish the drawing. Its commands go out together with one notify; only the last answer is waited for. 1.24: for a window on vividus.chip's screen without compositing (the present straight into the screen; fullscreen programs on their own screen), `ENV:Vividus/GpuDirect` = 1 has the host GPU write the frame into the screen bitmap when it lies in the board's shared memory (blob), instead of the host's copy. Off by default: the GPU's work is known only through a fence, which comes later than the answer to the host's copy. |
| `GetStatus(&status)` | (debug) | Device state, interrupts, sessions, objects, fences, host errors. |
| `PresentToRastPortAsync(s, ctx, handle, box, rp, dx, dy)` | (AmigaOS only, 1.3) | `PresentToRastPort` that returns once the commands are queued, without waiting for the host. The library's helper task ("vividus present", priority 1, started on first use, stopped when the last session closes) blits the picture when the host has copied it. Before blitting it checks, with the screen's `Layer_Info` locked, that the window's layer still exists; a picture whose window has closed is dropped. A present still in flight in the same session is waited for first (1.20: at most 2 seconds; if it is still pending then, as when a program presents again while it holds the screen's `Layer_Info`, the new frame is dropped with `VGPU_ERR_BUSY`, also for `PresentToRastPort`). A RastPort without a window layer falls back to the synchronous present. `ENV:Vividus/SyncPresent` = 1 makes it synchronous (for comparisons). 1.18: when the host GPU writes the frame into a composited window's off-screen bitmap (the board's shared memory), the compositor's damage call (it copies the window into the screen) is also made by the helper, once the host GPU is done, so the caller does not wait for the host. 1.18-1.21 did this only for programs that present at most about once a display frame; 1.22 does it for all: a call the helper has not made yet is updated to the newer frame, and the helper makes at most one per window every three quarters of the time the display driver takes per picture it sends to the host (vividus.chip 1.20 says it in the display share; 60 Hz otherwise: at most 80 a second). `ENV:Vividus/ComposeHz` overrides it (0: one per frame). So a program that presents faster than the display shows (glmark2, Seascape) no longer waits for the host GPU in every swap, and its window is copied into the screen about as often as the host is shown it instead of for every frame. The program's next present waits for this one's GPU work (it reads the frame's snapshot) before it locks the layer. Under the screen's `Layer_Info` lock and the layer's lock, and only while the window and its off-screen bitmap are still the ones the frame went to. `ENV:Vividus/AsyncDamage` = 0 makes the call in the caller again. |
| `PresentFinish(s)` | (AmigaOS only, 1.3) | Waits until the session's last asynchronous present has been shown (or dropped), 1.18 also its damage call; 1.20: at most 10 seconds. `CloseSession` (without a limit) and the synchronous present do this too. |
| `GetFeatures(&features)` | (AmigaOS only, 1.16) | What this system uses and, where something is off, why (`VGPU_WHY_*`): EDID, blob, RING_RESET, interrupts, the present paths and their settings, the GL presents since start-up by the way they went, and the display driver's decisions (vividus.chip 1.12 or newer: board memory, GPU 2D, GPU compositing, screen updates; 1.21 with vividus.chip 1.19: `host2D` and its requests done and refused when the host CPU draws the board's 2D, on Celeritas with its accelerator device). 1.24: `presentsDirectGpu`, the presents into the screen the host GPU wrote. 1.25: `clutGpu`/`clutGpuWhy`, whether vividus.chip (1.31) draws 8-bit screens on the host GPU or converts them with the CPU. Changes nothing. Callers built for 1.16-1.24 (the smaller `structSize`) still work. `VGPU_ERR_NODEVICE` (`device` 0) without a running virtio-gpu. `tools/vividusprobe` prints it. |

`include/interfaces/vividus.h` also documents the methods that are not in this table:
- for the display driver: `CreateResourceOn`, `SetScanout`, `FlushResource`, `GetDisplay` (1.5),
  `GetDisplayShare` (1.6), `FlushResourceAsync` (1.13);
- shared memory: `CreateBlobBuffer`, `MapBlob`, `UnmapBlob` (1.9);
- for a library that keeps one session for many programs: `SetSessionOwner` (1.29).

Methods added in 1.3 and later are at the end of the interface: check the library's version
(the one the method came with, e.g. 1.16 for `GetFeatures`) before calling them. Programs written for 1.2 run unchanged.

## Start-up

1. Finds PCI 1af4:1050, locks it exclusively, writes 0 to the upper half of the 64-bit BAR
   (AmigaOS leaves it at 0xffffffff), enables memory, bus mastering and INTx.
2. Status 0 (QEMU just started): normal virtio 1.x start, features VIRGL, VERSION_1 and
   RING_RESET.
3. Status DRIVER_OK with RING_RESET negotiated (an earlier session: OS4's reboot does not
   reset the device): **takeover** without a device reset, because a guest-side device reset can
   deadlock QEMU (seen up to 11.2-rc1; the code in 11.2.0 is the same). Only the control queue is
   reset, then the earlier session's contexts and resources are destroyed by id (resource ids are
   kept dense for this; the scan stops after 256 unknown ids).
4. Anything else: device reset (logged as a warning), then 2.

Interrupts: an interrupt server on the device's INTx line (`MapInterrupt`), returning 0 so a
shared line keeps working. `ENV:Vividus/Poll` = 1 polls instead. `ENV:Vividus/Debug` = 1
or 2 logs to the debug buffer (`DumpDebugBuffer`); 2 also logs a timing summary every 100
asynchronous presents (queueing, the host's answer, the blit, and how long the caller waited);
3 also logs Present's timings.

Waiting: quick polls for at most 100 microseconds, then the interrupt signal plus a timer.device
request (no 20 ms `Delay` ticks).

Clock: the CPU's time base (1.17) on CPU families with the classic `mftb` instructions (603/604,
750, 74xx, e300, PA6T: QEMU's AmigaOne and Pegasos II); on others (Book E: the Sam460ex's 460EX,
e500, e5500) timer.device's GetUpTime (1.19). `tests/tbcheck` shows the CPU family and compares
the two clocks.

Requests: request and response buffers up to 64 KB come from a pool of locked, contiguous
blocks whose physical addresses are known, so a command costs no allocation and no DMA mapping.
Up to 32 small (4 KB) and 8 large (64 KB) entries are kept; larger requests are allocated and
mapped for DMA one by one.

**Nudge:** QEMU signals fences only when it polls virglrenderer, after each queue notify or every
10 ms, unless virglrenderer reports them itself: QEMU 11 with virglrenderer 1.1.2 or later, and only
with an EGL display (egl-headless, or SDL/GTK on EGL). Windows and macOS hosts
usually poll. While a task waits, the library notifies the queue every
`ENV:Vividus/NudgeUs` microseconds (default 1000, 1.20: 100 to 100000), so fences are noticed sooner.
1.20: the first notify only after one such step without an answer (each notify stops the guest
CPU while QEMU runs the commands before it; with QEMU 11 nearly every wait ends within the step).
`ENV:Vividus/Nudge` = 0 turns it off (1.18: also when set after the boot, for the next session). Where
QEMU signals fences from its own thread it ignores the empty notify, which costs little, so the
nudge stays on for the hosts that poll.

**Notifies (1.18):** under TCG each guest access to a device register takes QEMU's big lock,
which QEMU's main thread holds while it runs the device's commands, so a queue notify made
meanwhile stops the whole guest CPU until they are done. The display driver's screen update is a
transfer into the scanout and then a flush: the transfer's notify is held back and the flush's
notify sends both (if no flush follows, the next request or a wait sends it), so the flush no
longer waits for the transfer to be done. 1.25: the same for every transfer to the host and
every command stream from the driver's update task (`share.driverTask`): vividus.chip 1.31 draws
8-bit screens on the host (the screen's bytes and palette into textures, a draw, the flush), one
notify per update instead of three. `ENV:Vividus/DeferNotify` = 0 turns it off.

**Robustness (1.20):**
- A command the host has not answered after 10 seconds is given up: the call returns an error
  (`VGPU_ERR_NODEVICE`, a batch `VGPU_ERR_TIMEOUT`) and the request stays queued until the host
  answers, instead of every client waiting forever. The first few are logged with the device's
  status.
- Resource, blob and context ids are taken before their create command is sent (the command
  waits with the library's lock released: two tasks took the same id).
- A device start that fails gives back what it had taken; after a memory shortage the next
  `OpenSession` tries again. Sessions opened while a takeover runs wait until it is done.
- The present bitmap is allocated and freed without the library's lock held (it reaches the
  display driver, which may wait for that lock), and is made again when the pixel format changes.
- `VGPUDisplayShare.presenters` lists every presenting task (two GL programs presenting at once
  overwrote each other's mark in `presenting`).
- `WaitFence` never waits for the library's lock (the display driver calls it from inside
  graphics.library).
- Waits reuse a few timer requests instead of opening `timer.device` each time; memory copies
  move whole words.

**Settings process (1.26):** `ENV:Vividus/GpuClut` = 0 has the display driver (vividus.chip 1.34)
convert 8-bit screens on the AmigaOS CPU instead of drawing them on the host GPU; not set (or
any other value) keeps the host GPU. The driver starts before `ENV:` exists and its tasks cannot
call `GetVar` (processes only), so the library reads the variable and passes it in
`VGPUDisplayShare.clutCpu`. It does so in a process of its own, "vividus settings" (priority 1),
started from `SetScanout` at the driver's first new scanout once dos.library is in the system:
at its start, again at each new scanout, and whenever the variable changes (dos.library's
`NotifyVar` calls a hook in the process that changed it, `SetEnv` or `UnSetEnv`, which only
signals the settings process). `OpenSession` reads it too, as the other settings. The process
waits otherwise and stays as long as the library (`Expunge` leaves the library while it runs).
`GetFeatures` reports `clutGpu` 0 with `VGPU_WHY_SETTING` when the setting is the reason.

**Checks on what goes to the host (1.27):** `SetScanout` takes only a box
inside its resource and at most 8192 pixels a side (QEMU's virgl `SET_SCANOUT` resizes its screen
to the box unchecked); `FlushResource` and `FlushResourceAsync` cut the box to the resource (the
answer still comes for an empty one). A transfer is refused when the start of its last row (of
blocks, for compressed formats) in its last layer lies past the backing, summed in 64 bits as the
host sums it in 32 (virglrenderer 1.2.0's `check_iov_bounds` wraps: a stride of 0x80000000 passed);
a layer stride of 0 counts as the host's own. `Submit` takes at most 4 Mi words, `CreateBlobBuffer`
at most the host-visible size. These catch mistakes, not attacks: a program can always reach the
device itself, and command streams (`RESOURCE_INLINE_WRITE`, `COPY_TRANSFER3D`) reach the host's
check unchanged; the real fix belongs in virglrenderer.

**AmigaOS-side fixes (1.28):** resources whose backing lies in the host-visible
memory take ids from a window of 64 below the blobs, which a warm reboot's takeover always scans
in full (one left above a gap kept its blob referenced, and QEMU's renderer then waited forever).
Deferred damage calls are kept per window (four per session), so two GL windows of one session no
longer drop each other's frames. A present slot older than 2.5 s is dropped (its task died in it),
and `VGPUDisplayShare.presentingSerial` changes at every present's begin and end so the display
driver can tell a dead present from a live one. Settings are read only from a process (a task
that starts the device gets the defaults; the next process's `OpenSession` reads them). The
present helper's start no longer holds the library's lock, and its Layer_Info lock is attempted
under IBase (no window between the screen check and the lock).

**A crash in 1.28-1.31, fixed in 1.32:** 1.28 also checks, at each present into a window's
off-screen bitmap, that the bitmap's rows still lie on the pages its kept DMA list names (a window
closed and opened again can reuse the addresses with other pages). 1.28-1.31 asked exec's MMU
interface (`GetPhysicalAddress`), which needs supervisor mode; the GL program's task runs in user
mode, so from its second present on it died with a privilege violation while it held the layer
lock and the library's mutex, and Intuition then hung. Without blob this hit every windowed GL
program. 1.32 takes the address from `StartDMA`/`GetDMAList` on the rows' first byte, which
works in user mode; an address it can't find keeps the mapping.

**1.33:** the look-up of a block's physical address (pooled request buffers, the present bitmap, a
window bitmap's rows) ends its `StartDMA` with `EndDMA` also when the block lies in more than one
piece; 1.32 left such a block under DMA.

**The mouse pointer on full-screen programs (1.34):** a present straight into the screen takes the
soft pointer off it until its end (locking the screen's bitmap does that). The display driver's
updates are asynchronous: the host reads the screen when it gets to them, so on slower machines it
could read it just then, and showed pictures without the pointer. Such a present now waits, before
the lock, until an update that is being made (`VGPUDisplayShare.updating`, written by vividus.chip
1.40) or on its way (`FlushResourceAsync`) has been shown: at most 100 ms for each, so a stalled
host does not stop the program. Windows on a composited Workbench are not affected. Either half
works with an older other half.

**More of a full-screen program's frames shown (1.35):** a present straight into the screen hands the
rectangles it changed to the display driver before it ends, not after. vividus.chip 1.41 can hold a
screen update for that end when a refresh found nothing new, and then shows the new frame at once.
Either half works with an older other half.

**OpenGL windows on 8-bit screens (1.36):** a present to an 8-bit (CLUT) window used to be refused
(`VGPU_ERR_FORMAT`), and WritePixelArray, the caller's own way, draws no true-colour pixels into such
a bitmap: the window stayed grey. Now one draw on the host turns the frame into the screen's pens (a
cube of 6 x 6 x 6 colours, ordered dither), one byte a pixel, and they go to the window like other
presents; the AmigaOS CPU only makes the table of pens (`src/vgpu_clut.c`). On the Workbench and
other public screens the library holds pens for the cube as long as the session lives; on a
program's private screen it uses the nearest colours there are and changes none. Each session's first
such present is checked with a small picture of known pens; if the host draws it wrong, 8-bit presents
are refused as before (a line in the serial log says so). Any frame format the host can sample works,
with or without `VIRGL_RESOURCE_Y_0_TOP`; a resource that holds pens already (R8_UNORM) is presented as
it is. Needed: a RastPort with a window, and a 2D frame without multisampling. A session that presents
to windows on two public 8-bit screens in turn changes its pens each time, which is slow.
`ENV:Vividus/PresentRam` = 1 (tests) sends these and the other 1.5 presents through RAM, as on boards
that cannot lock a bitmap.

**Checks on the host's work (1.29):** the GPU present is checked on the first frame for each board
blob and session (a small texture of known bytes presented and compared; wrong: GPU presents off
for the boot, `VGPU_WHY_TESTWRONG` in `GetFeatures`; not finished in 2 s: checked again at the next
session). `SetSessionOwner` (new): `OpenSession` makes the caller's process the owner; when the
host's 64 contexts run out, `CreateContext` closes the sessions whose owner process has ended (a
program that crashed or quit without `CloseSession`). Never closed: sessions marked as a library's
(`SetSessionOwner(s, NULL)`: vividus.chip's and mesa.library's), the display driver's, sessions used
from another task than their owner, and plain tasks' (no process id). Left open: a crashed GL
program's contexts inside mesa.library's shared session stay until reboot.

## Tests (vividustest)

`vividustest` needs only vividus.library (no mesa.library): it writes its own virgl command
streams and shaders and checks what the host gives back. Each command prints PASS or FAIL;
`vividustest` on its own is `status`.

| Command | What it checks |
|---|---|
| `status` | the device's features and status, sessions, contexts, resources, fences sent and done, host errors |
| `caps` | the capsets the host offers (virgl versions, GLSL level, limits) |
| `reopen [n]` | opens and closes the library, a session and a context n times; no memory may be lost |
| `clear`, `tri` | a clear, and a triangle drawn with shaders, on the host's GPU; read back and checked pixel by pixel |
| `bad` | (1.27) values the host must never see: scanout boxes outside their resource or over 8192 a side, transfers whose rows or layers reach past the backing (huge strides, layer strides, 1D arrays, offsets), Submit length wraps, an oversized blob; each must be refused with no command sent, flush boxes cut; a triangle still draws afterwards. Never run it against an older library |
| `stress [n]` | n fenced submits: every fence signals and the last result is right |
| `tex [size]` | a size x size texture with scatter-gather backing, drawn on an indexed quad, read back and checked texel by texel |
| `leak` | closing a session frees everything it held (run other tests at the same time to check that sessions stay apart) |
| `present [frames]` | frames presented into a window; prints the frame rate |
| `directcheck [16\|32]` | a known picture presented straight into a screen without compositing, in several pieces around a covering window, read back and checked pixel by pixel; nothing beside it may change. With a depth it opens its own screen; without one it uses the Workbench (when that is composited, only the way the frame went is reported) |
| `offcheck [16\|32]` | (1.29) a known picture written by the host GPU into a composited window's own bitmap and checked there; needs shared board memory (QEMU `blob=true,hostmem=`). Run it alone |
| `clutcheck` | (1.36) a known picture presented to 8-bit screens and read back, every pen compared: an own screen with a program's palette (also changed, and under another window), public screens whose pens are free, mostly taken, shared by two sessions or recoloured, or that are closed while the session still holds pens, and the Workbench when it has 8 bits. Nothing beside the picture may change, a program's palette must stay, and all pens must be free again at the end |
| `presentprof [n [w h]]` | the time of each step of a present, in microseconds |
| `presentasync [frames]` | as `present`, with `PresentToRastPortAsync`; the last picture is checked in the window after `PresentFinish` |
| `asyncclose [n]` | n windows, each closed right after an asynchronous present (the picture may still be in flight): no blit into a closed window, no hang |
| `hold` | leaves a session open on purpose; after a warm reboot, `status` shows that the old session was taken over without a device reset and its leftovers removed |
| `blob [MB]` | a buffer in the host's GPU-visible memory mapped into the guest (QEMU `blob=true,hostmem=`): CPU writes seen by the GPU, GPU writes seen by the CPU, CPU speed on it |
| `gpucopy [n]` | the GPU copy kernel that vividus.chip uses on the shared board memory, against the same copies done by the CPU |
| `gpupresent` | a frame written into a bitmap in shared memory by a compute shader, compared with a readback |
| `gpubind [MB]`, `gpuswitch` | the cost of one small dispatch with a large buffer bound, and of switching between two contexts |
| `expunge` | unloads the library (development) |

Known limits: no sharing between processes, one virtio-gpu.
