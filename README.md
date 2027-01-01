# Vividus virtualis

Graphics drivers for AmigaOS 4 running in QEMU, on QEMU's virtio-gpu with virgl: the virtual
graphics card whose drawing is done by the host computer's graphics card.

- **vividus.chip** makes the virtio-gpu AmigaOS's graphics card (a Picasso96 board driver,
  board "Vividus"). One QEMU window, screens in 8, 16 and 32 bits from 640x480 up to 3840x2160,
  and the Workbench's window compositing.
  - 8-bit screens are converted to the screen's colours by the host's graphics card.
  - With QEMU's shared-memory option (`blob=true`: Linux hosts, and some QEMU builds for
    Windows), the board's memory is shared with the host, and the host's graphics card also does
    the large fills, copies and scrolls, and blends the Workbench's window effects. Without it,
    the AmigaOS CPU does that work.
  - `chip/README.md` has the details.
- **vividus.library** is the virtio-gpu driver underneath: sessions, contexts, resources,
  fenced command submits, transfers, presents and shared memory (blobs). Its interface follows
  the Linux virtio-gpu DRM interface, so Mesa's virgl driver can run on it.
  - OpenGL needs a `mesa.library` with such a virgl driver. **Vividus-Mesa** has one:
    `Vividus-Mesa.lha` on its [releases page](https://github.com/orgin/vividus-mesa/releases). It is
    a test build that runs GL programs built for kas1e's `mesa.library` unchanged.
  - No other released `mesa.library` has a virgl driver: kas1e's is not compatible with Vividus.
  - Without Vividus-Mesa, vividus.chip and vividus.library give you the Workbench and 2D on the
    virtio-gpu.
  - The [vividus-mesa](https://github.com/orgin/vividus-mesa) repository has the source of the Mesa
    side: the virgl winsys for AmigaOS, and fixes for Mesa's virgl driver on big-endian CPUs.
  - `library/README.md` documents the interface.

The `main` branch holds the newest release and takes only fixes and documentation; work for the next
version goes to `develop`. The newest release is tested on QEMU 11.2, with its AmigaOne machine
(`-machine amigaone`). AmigaOS 4.1 also runs on QEMU's Pegasos II and Sam460ex; Vividus has not
been tried there.

## What you need

- AmigaOS 4.1 Final Edition, with the latest updates from Hyperion installed, in QEMU.
- A QEMU built with virgl (virglrenderer) and OpenGL. `qemu-system-ppc -device help` must list
  `virtio-gpu-gl-pci`. QEMU 11 with virglrenderer 1.1.2 or newer is recommended: with an EGL
  display (egl-headless, or SDL on EGL) it reports the host's finished work at once. Otherwise
  QEMU notices it only when it polls, about every 10 ms, and vividus.library nudges it sooner.
- A QEMU display with OpenGL: `-display sdl,gl=on`, or `-display egl-headless` and a VNC
  viewer (`-vnc 127.0.0.1:10`).

No special QEMU build is needed: any one with these features will do. Celeritas (below) is one such
build, with some additions; it is not required.

- **Linux** hosts are the best tested.
- **Windows** works with a QEMU build that has a working `virtio-gpu-gl-pci`; many Windows builds have
  none. MSYS2's package `mingw-w64-ucrt-x86_64-qemu` (QEMU 11.2.0) has it. AmigaOS and an OpenGL test
  ran with it under Wine; it has not been tried on a Windows PC yet. Install
  `mingw-w64-ucrt-x86_64-ncurses` with it: QEMU needs it, and the package does not bring it along.
- **macOS** is little tested, and vividus.chip has not been tried there.

`Vividus.guide` in the release has more on each.

## Building

`./build.sh` builds everything you install:
- `library/build/vividus.library`;
- `chip/build/vividus.chip`;
- `tools/vividusprobe/vividusprobe`;
- `tools/libflush/libflush`;
- `library/build/vividustest`, the library's test program.

`tests/build.sh` builds the test programs. Both scripts build in walkero's os4-gcc15 Docker
image (`walkero/amigagccondocker:os4-gcc15-3.7.0`, pulled on first use) and run Docker
through `sudo`.

## Installing

The newest release is `Vividus.lha` on the
[releases page](https://github.com/orgin/vividus-virtualis/releases): the built drivers, the Shell
tools, an installer and the manual, `Vividus.guide` (settings, screen modes, known limits,
troubleshooting and removal).

1. **In AmigaOS.** Unpack `Vividus.lha`, open its **Vividus** drawer and double-click **Install**.
   It copies vividus.library to `LIBS:` and vividusprobe, vividustest and libflush to `C:`, and
   asks whether to install the Vividus monitor. Say yes: vividus.chip needs it.
2. **The Kickstart.** QEMU boots AmigaOS from the Kickstart.zip given to `-initrd`. Add both
   drivers to a copy of it, on the host (this needs Python 3). Unpack `Vividus.lha` there too and,
   in its `Vividus` folder, with your Kickstart.zip copied into it:

       python3 Host/mkkick.py Kickstart.zip Kickstart-vividus.zip \
           vividus.library=Kickstart/vividus.library \
           vividus.chip=Kickstart/vividus.chip

   `mkkick.py` stores the files as `Kickstart/<name>` and adds a `MODULE Kickstart/<name>` line for
   each after the `pcigraphics.card` line of the Kicklayout. Your Kickstart.zip stays as it is.
3. **QEMU.** Remove `-device sm501`, add the virtio-gpu and boot the new Kickstart:

       qemu-system-ppc -machine amigaone -cpu g3 -m 2048 -vga none \
           -device virtio-gpu-gl-pci -display sdl,gl=on \
           -kernel bboot -initrd Kickstart-vividus.zip \
           -drive media=disk,format=raw,file=amiga_system.img ...

   On a Linux host, `-device virtio-gpu-gl-pci,blob=true,hostmem=256M` shares the board's
   memory with the host (QEMU's documentation asks for Linux 6.13 or newer).
4. **Screen mode.** In Prefs/ScreenMode, choose a Vividus mode. RGB16PC (16-bit) is the fastest
   for GL, and ARGB32 (32-bit) gives the best colours.
5. **Compositing.** For window shadows and see-through windows, turn on compositing in
   Prefs/GUI: see [Turning on compositing](#turning-on-compositing).

`vividusprobe` lists what the drivers use on your system and, where something is off, why.

### Installing your own build

After `./build.sh`, `release/make_lha.sh` packs the same archive as `dist/Vividus.lha`. It needs an
`lha` that can create archives (lhasa only unpacks them); `LHA=` names another one.

By hand, without the archive:
- Give `tools/mkkick.py` the files `library/build/vividus.library` and `chip/build/vividus.chip` in
  step 2.
- In AmigaOS, copy one of your monitor drivers (they are all the same program, for example
  `DEVS:Monitors/SiliconMotion 502`) to `DEVS:Monitors/Vividus`. Give it
  `chip/monitor/Vividus.info` as its icon: the tool types `BOARDTYPE=Vividus`, the sync ranges
  and the screen modes.
- Copy `tools/vividusprobe/vividusprobe` to `C:`. vividus.library needs no copy in `LIBS:` here: the
  Kickstart's copy is in memory from the boot on. `LIBS:` is for a system without it, for example
  one that keeps the sm501 as its display.

## Turning on compositing

vividus.chip supports the Workbench's window compositing: soft shadows under windows, and
see-through inactive and dragged windows. AmigaOS only uses it when compositing is turned on in
its GUI preferences. Without it, `vividusprobe` says
`Window effects: None (this screen is not composited)`. To turn it on:

1. Make sure the Workbench uses a 16- or 32-bit Vividus screen mode (step 4 above): 8-bit screens
   have no window effects.
2. Open the **System** disk, then its **Prefs** drawer, and double-click **GUI** (or type
   `SYS:Prefs/GUI` in a Shell). The **GUI preferences** window opens.
3. In the **Subsystem** list on the left, click **Effects**.
4. At the top of the page, under **Compositing effects**, tick **Enable**.
5. Click **Save**. (**Use** turns it on only until the next reboot; **Save** keeps it.)

| On the Effects page | What to do |
|---|---|
| Enable | Tick it. Everything else on the page is greyed out until it is ticked. |
| Optimize for, Synchronize with vertical refresh | Leave them as they are. |
| Window transparency, Window drop shadows, Screen title bar drop shadow | Leave them as they are; change them later if you like. |

It works at once: no reboot or Workbench restart is needed. Windows get soft drop shadows, and
inactive and dragged windows become see-through as far as the **Window transparency** sliders
say. `vividusprobe` then ends its `Workbench card:` line with `composited`, and its
`Window effects:` line says what blends the effects (the host's graphics card, the host CPU on
Celeritas, or the AmigaOS CPU).

## On Celeritas

[Celeritas](https://github.com/orgin/Celeritas) is a QEMU build for AmigaOS 4 with devices of its
own. Vividus installs there as above: add the two drivers to the Kickstart you boot Celeritas
with. Celeritas adds:

- **Host 2D.** With its accelerator device next to the virtio-gpu, the host CPU draws the
  board's 2D: fills, copies, text, patterns, lines and the Workbench's window effects, exactly as
  the AmigaOS CPU draws them (the smallest ones stay on the AmigaOS CPU, which is as fast for
  them).

      -device virtio-gpu-gl-pci -device celeritas-accel

  vividus.chip finds the device by itself: nothing needs to be installed or set in AmigaOS.
  `vividusprobe` then says "Via host CPU (Celeritas host 2D)". With shared memory
  (`blob=true`), the host's graphics card still blends the window effects of 16-bit screens, and
  large ones while OpenGL frames are shown.
- **The monitor's refresh rate.** Celeritas's SDL display passes the refresh rate of the monitor
  its window is on, and vividus.chip shows screens at that rate (standard QEMU's SDL display
  passes none: 60 Hz). With egl-headless or VNC, give it in mHz:
  `-device virtio-gpu-gl-pci,refresh_rate=144000`.
- Its other virtio-gpu changes (for example, less read back with egl-headless) are listed in
  Celeritas's README.

## Repository

- `library/`: vividus.library (`src/`), its SDK headers (`include/`), its test program
  vividustest (`tests/`).
- `chip/`: vividus.chip (`src/`, `include/`), the monitor's icon (`monitor/`).
- `tools/`: what you run besides the drivers:
  - `vividusprobe`, which reports what is in use;
  - `libflush`, which unloads libraries nobody has open;
  - `mkkick.py`, which adds modules to a Kickstart;
  - `infotypes.py`, which edits an icon's tool types;
  - `build_variants.sh`, which builds every test switch of the drivers.
- `release/`: what the release archive adds to the builds (the installer, `Vividus.guide`, the
  icons), and `make_lha.sh`, which packs it.
- `tests/`: programs that check the drivers against AmigaOS's own drawing, and programs that
  measure. `tests/README.md` lists them.

## Known QEMU issues

- **A virtio-gpu reset can hang QEMU** (seen from QEMU 10.2 up to 11.2-rc1; the reset code in
  11.2.0 is the same). The drivers avoid it: after a warm reboot, which leaves the device running,
  they take it over and clean up what the earlier session left on the host.

## Licence

MIT: see `LICENSE`. It covers everything in this repository. `library/LICENSE` carries the
same terms for vividus.library and its SDK headers (copyright: the vividus.library authors), and
`chip/include/celeritas_accel.h` is Celeritas's, under the same terms.
