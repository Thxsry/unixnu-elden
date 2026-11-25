# Elden AW99706 for 24B156

## Worker API

Include `Backlight.h`, zero-initialize one board-owned `EldenBacklight`, and
install its `platform.io` callbacks. Call
`elden_24b156_backlight_run(&state, operation, &reading)` from a single serialized
worker. The optional reading contains the programmed 12-bit brightness and the
separate enable bit. Zero means the reading was verified and the controller
lease was released.

- `EldenBacklightRead` qualifies the controller and chip and returns live state.
- `EldenBacklightDisable` clears bit 7 of register `0x0d`. Enable sets it.
  Both preserve the lower seven bits and the raw brightness bytes at `0x04/0x05`.
  A transition verifies all three bytes. A request for the already observed
  enable state completes from the fresh probe.
- `EldenBacklightRestore` restores the enable bit captured by the first
  qualified observation, including an initially disabled state. The same
  observation captures desired brightness. All mutations refuse brightness
  drift with `EldenBlVerify`. Restore before capture returns `EldenBlNotCaptured`.

Use `elden_24b156_backlight_run_settled` when the worker can wait for the
inherited `open=0x3c`, `short=0`, `flags=0x08` transient. The function holds
one SE2 lease across the 100 ms wait and a second full inspection. A clean
sample qualifies the requested operation. A persistent fault or a canceled
wait prevents chip data writes.

The worker owns the chip for the inherited HWEN epoch and borrows SE2 for each
request. FIFO admission requires an idle I2C engine and inherited clocks,
timings, GPIO8/9 mux and GPIO88 output-high. The first chip transaction
reads register `0x11` at I2C address `0x76` and requires ID `0x07`.
The same-device mode, LED configuration and fault checks also apply.
The only chip data write is to `0x0d`. Pin and HWEN accesses are read-only.

On error the optional reading retains its previous value. If a write reached
the chip before a readback error, the hardware can already have transitioned.
A fresh read or restore can reconcile a cleanly released lease. For diagnosis,
record the return code, `platform.stage`, `platform.error`,
`platform.entry_*`, `platform.quarantined` and `release_error`.
If the engine cannot be proven idle or cleanup fails, keep the quarantined
lease and mappings for board recovery. Subsequent calls return the latched
error without hardware access. The polling loop has a count limit even if
the time source stalls. An operation without a settling wait issues at most
13 transfers and requests at most 799 ms of polling delay, plus the caller's
bounded GCC lock callbacks and execution/scheduling latency. A settling wait
adds at most nine transfers and one 100 ms callback.

Release checks the idle engine again after restoring its saved configuration
and before restoring IRQ forwarding. Under the existing ownership checks, it
acknowledges the primary RX interrupt with one write-one-to-clear and verifies
the status readback. An uncleared interrupt quarantines the lease with
forwarding masked. Any interrupt that arrives after the release check still
goes through the next acquisition's admission checks.

## NativeLegacyDisplay handoff

Use the owned primary Elden display and take the initial reading on its worker
after the inherited panel state is stable. The existing
`NativeLegacyDisplay::setPowerState` path in
`artifacts/24b156/prelink-ufs/unixnu/drivers/GopFramebuffer/NativeLegacyDisplay.cpp`
handles logical PM ordinals 0 and 1 under `offline-legacy-pm=1` and
`offline-legacy-phase=4`. Queue disable for display-off and enable after scanout
is ready for display-on. Keep transport polling off the PM callback and scanout
gate. For a deferred transition, return the bounded PM deadline in microseconds
and acknowledge completion from the worker with `acknowledgeSetPowerState()`.
Report the backlight status separately from the existing logical PM status.
On stop or board handoff, drain the worker and run restore before relinquishing
ownership. Map the following register windows as device MMIO.

| Callback space | Physical base | Bytes |
| --- | --- | --- |
| `EldenBlGcc` | `0x00100000` | `0x60000` |
| `EldenBlPins` | `0x0f108000` | `0x2000` |
| `EldenBlEnable` | `0x0f158000` | `0x1000` |
| `EldenBlSe` | `0x00888000` | `0x4000` |

Wrapper 2 at `0x008c0000` runs in its inherited state. The MMIO callbacks use
32-bit ordered reads and writes, with the same write completion barrier as
the reference `BacklightRuntime.cpp` adapter. Validate mappings before use.
Supply monotonic microseconds and a bounded microsecond delay.
`gcc_lock(context, true)` must take the arbiter shared by all writers to
`GCC+0x52010`, returning zero when acquired. Pass `false` on unlock.
The reference runtime uses `sm8750_gcc_vote_owner`. A board with another
arbiter must use its own shared lock for this register. The release RMW preserves
inherited and unrelated votes and retains common wrapper votes if a sibling
SE or IBI client is active.

Add this directory to the C and C++ include paths and compile
`Backlight.c`, `Aw99706.c`, `Platform.c` and `GeniI2c.c` as C11 for
`arm64e-apple-ios27.2.0`. The component-only check used
`xcrun --sdk iphoneos clang` with `-mkernel -mgeneral-regs-only -ffreestanding
-nostdlibinc -fno-builtin -O2 -Wall -Wextra -Werror`. With these flags, the
four units resolve each other's references and import kernel `memcpy`.
Use the existing 24B156 kernel C recipe from
`display/integration/build-legacy-display-24b156.py` and include the four
objects once in `libNativeLegacyDisplay.late.a`. A component-only compile
with the captured 24B156 C flags also resolved `memcpy` in the baseline
kernel. The public header is C++ compatible and the backend
depends only on the C types, the supplied callbacks and ordinary kernel C
linkage. It has no class initializers or AppleARMBacklight bindings.

## Host verification and sources

Run `./run-host-tests.sh` with Clang. The reused controller/pin/clock model
executes the actual backend and GENI core. It covers off/on/restore and their
readback, wrong ID, retained faults, refused FIFO takeover, stuck commands,
readback failures, brightness drift, and inherited/sibling vote preservation.
Release coverage includes a primary RX interrupt latching during engine
restoration, a dropped clear, a newly active engine, and preservation of
foreign IRQs before and after the clear.

## USB capture verification

Run `python3 -B check_capture.py /path/to/usb.log` on the USB log from one
owner-run RAM boot. A passing report finds a qualified mode 2 enabled
reading and matching PM off and on operations at the same brightness, with
the opposite enable state in each operation's preflight inspection. The
launchd checkpoint precedes the off operation. The cycle precedes the
`reboot-sync` acknowledgment, disk sync, APFS Data unmount, system unmount
completion and `MACH Reboot`.

The JSON report includes line numbers, operation failures and primary RX
IRQ evidence. Exit 0 means the log verifies the operations and orderly
reboot, exit 1 means evidence is incomplete or a checkpoint failed, and
exit 2 means the input could not be read. Record physical panel off and on
observations separately. Run `python3 -B test_capture.py` to check the
modeled success case and replay Root-85, Root-93 and Root-95.

## Sources

`Aw99706.c`, `Platform.c`, `Platform.h` and the test model are adapted from
`UniXNU_elden/drivers/EldenBacklight/`. Board constants come from
`UniXNU_elden/soc/sm8750/include/EldenBacklightResources.h`. The GENI source,
header and license are byte-for-byte from
`UniXNU_elden/profiles/v91/sources/backlight/`, which pins UniXNU-sheng
`9109d4ca01bbf28d89170fc26ae4115fb7c1e117`.
