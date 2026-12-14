# guestprof

Shows which AmigaOS code the emulated CPU runs: a sampling profiler for an AmigaOS 4 guest in
QEMU, run from the host. Two parts:

- `guestprof.py` (host, Python 3, standard library only) talks to QEMU's monitor (QMP, or a
  human monitor's Unix or TCP socket). Each sample stops the virtual machine, reads the
  registers (NIP, LR, MSR, SRR0, SRR1) and the running task, and lets the machine run on.
  Default: 50 samples a second.
- `pcname` (guest, a Shell command) names addresses with AmigaOS's debug symbols
  (exec's `debug` interface, `ObtainDebugSymbol`): module, offset, and function where the module
  has one.

## Use

In the guest, `pcname` without arguments prints `thistask XXXXXXXX`, the address of
`SysBase->ThisTask`. On the host:

    guestprof.py sample --qmp 127.0.0.1:PORT --thistask XXXXXXXX --seconds 12 --out run.txt

writes `run.txt` (one line a sample: time, NIP, LR, MSR, task pointer, task name, SRR0, SRR1)
and `run.txt.pcs` (the addresses to name). Copy `run.txt.pcs` into the guest, run
`pcname run.txt.pcs >run.names` there in the same boot, and copy `run.names` back. Then

    guestprof.py report run.txt run.names [other.txt other.names ...] [--not-task NAME]

prints tables with one column per file: running task, CPU state, the exception vector just
entered, module, function (or 256-byte block), function with its caller (LR), task with module.

## Notes

- **QMP over TCP:** give QEMU's `-qmp` option `nodelay=on`. Without it every stop waits for
  TCP's delayed acknowledgement, many times longer than the stop itself. guestprof warns if the
  stops are that slow.
- **Disturbance:** each stop pauses the guest for a moment, so a high sample rate slows it down. The PowerPC time
  base stands still while the machine is stopped, so the guest's own timing sees little of it.
- **Exceptions:** a sample taken just as the CPU entered an exception vector (a system call, an
  interrupt) is counted for SRR0, the code the CPU came from.
- **Task names** are read only while the CPU has data translation on (MSR DR). At a vector's
  entry it is off, and the monitor would read physical memory instead.
- **Safety:** guestprof refuses to start if the machine is not running, always lets it run on
  when it ends, and follows only pointers that can be AmigaOS RAM (below 0x80000000). A monitor
  read through a page table that is not set up can crash QEMU itself.

Build `pcname`: `tests/build.sh guestprof` (newlib, walkero's os4-gcc15 Docker image).
