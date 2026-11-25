# Elden AW99706 integration for 24B156

The adapter starts after successful phase-4 publication of the primary
NativeLegacyDisplay. Set `elden-lcd=1` for one initial sample and another
sample after each delivered successful PM ordinal 0 or 1. Reads leave the
AW99706 registers unchanged. Each read still borrows the GENI controller and
may make temporary controller and clock writes. With `elden-lcd=2` the first
successful read qualifies the worker for later PM-driven operations. A
confirmed ordinal 0 requests disable and ordinal 1 requests enable. Missing
or other `elden-lcd` values leave the adapter inactive.

The observer stores a single atomic pending ordinal. A newer callback can
replace a pending ordinal before the worker takes it. An operation already
in progress finishes before the worker handles the next ordinal. Each
invocation runs at most one backend command. The transport's bounded polling
and the bounded GCC lock attempts run on the worker. Service termination
discards pending work and releases clean mappings after any in-flight
operation, with quarantined mappings retained until reboot. No teardown
operation writes the chip.

The adapter maps GCC, GPIO8/9, GPIO88 and SE2 on the worker using the board
runtime's 32-bit MMIO access and `dsb sy` write barrier. GPIO mux and HWEN
are read-only. RMW on GCC `0x52010` uses the coalescible
`sm8750_gcc_vote_owner` used by the Elden Bluetooth and PCIe references.
Any other kernel writer to that register must use the same arbiter. The
backend preserves inherited and unrelated votes and retains added common
votes while sibling SE/IBI clients are active. The scratch touch path uses
QUP1 votes at `0x52008`.

## Expected logs

With `elden-lcd=1`, a qualified initial sample after phase-4 publication
looks like this. Brackets denote live values.

```text
ELDEN_LCD mode=1 source=initial op=read result=0 level=<0..4095> enabled=<0|1>
```

A successful `NativeLegacyDisplay::setPowerState(0, ...)` observed in
mode 1 produces the following pair when the read succeeds. For ordinal 1
the first line says `ordinal=1`.

```text
ELDEN_LCD pm stage=4 status=0x0 ordinal=0
ELDEN_LCD mode=1 source=pm op=read result=0 level=<0..4095> enabled=<0|1>
```

In mode 2, the corresponding successful operation lines after qualification
are `mode=2 source=pm op=off result=0 level=<0..4095> enabled=0` and
`mode=2 source=pm op=on result=0 level=<0..4095> enabled=1`, both prefixed
by `ELDEN_LCD`. If the initial read fails, a later confirmed PM event can
qualify the worker with a read. A subsequent confirmed event can then
request an operation. Transfer failures report the signed result, backend
stage, platform error, release status, quarantine and entry registers.
Mapping failures report `ELDEN_LCD mode=<1|2> map space=<0..3> result=failed`.

The original observer emits stage 4 only with `offline-legacy-pm=1` and
the phase-4 primary GOP PM path. The IOService domain-capability function
chooses the highest state whose input requirements are satisfied. The
registered NativeLegacyDisplay states both have zero input-power requirements
and the driver requests state 1 at startup. Thus a parent-domain change
alone does not force ordinal 0, and lock or display blanking can yield only
the initial read or the initial read and a boot `ordinal=1`. Positive
asynchronous PM returns also carry no completion confirmation through this
observer. A blank swap does not call it. Phase-4 read mode still takes the
initial sample when no successful PM callback arrives.

## Slot 375 diagnostic

Root-81 logged `request_power_change fId 17 ... powerstate 0` near blank
frames. That userland line alone does not establish an IOService PM
callback. In modes 1 and 2, the qualified slot-375 override snapshots the
four incoming words, calls the original `applyStateRequest` with the same
pointer and boolean, and returns its result. The worker logs the latest
available record independently of PM. An example with a zero original
return for the firmware-powered announcement is

```text
ELDEN_LCD applyStateRequest slot=375 skipRequested=1 requested=0 skipPowered=0 powered=1 gated=0 result=0
```

The exact values for a real off/wake pair require a device trace. These
records never post a PM ordinal or select a backlight operation. The
24B156 builder checks the reviewed slot number, name and target and audits
the compiled vtable's original `0x74f2` diversity. The generated override
uses the authenticated original base vtable entry at byte offset `0xbc8`.

## Build and host checks

Use the existing 24B156 display archive step with `UNIXNU_DEVICE` naming
the scratch board. It compiles the adapter with the captured IOPlatformExpert
recipe and the [completed backend](../../../../backlight) with the captured
startup C recipe and `-std=c11`. The report records the display archive
member list, the five backlight object hashes and the hashes of their inputs.
The touch step can append its members and update the archive hash in the
same report. [Archive verification and hashes](archive-evidence.json)
record the isolated build and symbol checks.

From the workspace root, run the policy test and the unchanged backend model
with Clang.

```sh
adapter=artifacts/24b156/prelink-ufs/board/package/EldenLcd24B156
backend=artifacts/24b156/backlight
pm_test=$(mktemp)
clang++ -std=c++17 -Wall -Wextra -Werror -I "$backend" \
    "$adapter/TestEldenLcdPm.cpp" -o "$pm_test" && "$pm_test"
rm -f "$pm_test"
CC=clang "$backend/run-host-tests.sh"
```
