# 16 GiB SKU: physical DRAM vs. XNU-managed capacity

## Conclusion on the development unit

The installed capacity is 16 GiB, but **14.118709564 GiB (15,159,848,960 bytes, approximately 15.16 decimal GB)** is the XNU-managed memory on the current 16 GiB bring-up unit. This value is not an application cache budget or a current free-memory number. The archived same-unit read-only `/mem` response (`r38-daily-audit/mem_before.json`, `r37-daily-audit/mem_before.json`) reports `total_mb=14457.55859375`, `page_size=4096`. The AppSync endpoint obtains that number directly from `hw.memsize`, dividing by 1024². Current R40 and R41 boot logs independently reproduce the page counts and exclusions that give exactly the same number.

A new authenticated, read-only `/mem` query on the actual R41 diagnostic tablet, after gallery and standby/wake testing, directly returned the same `total_mb=14457.55859375` MiB with 4096-byte pages. At that particular snapshot free was 5790.02 MiB, wired 2888.53 MiB, active 5220.21 MiB and inactive 555.46 MiB. These live residency counters vary by workload; do not confuse them with the physical-capacity accounting. No process list or credentials have been retained in the repository.

| Item (non-overlapping accounting) | MiB | Bytes |
|---|---:|---:|
| Physical capacity | 16,384 | 17,179,869,184 |
| High bank, 14 GiB raw | 14,336 | 15,032,385,536 |
| High-window boundary not adopted | -2 | -2,097,152 |
| High firmware holes (`9 + 171 MiB`) | -180 | -188,743,680 |
| Usable managed high window | 14,154 | 14,841,544,704 |
| Low bank, 2 GiB raw | 2,048 | 2,147,483,648 |
| Actually adopted low pages (`77711 * 4096`) | 303.55859375 | 318,304,256 |
| Low bank not adopted | 1,744.44140625 | 1,829,179,392 |
| **Total XNU-managed** | **14,457.55859375** | **15,159,848,960** |
| **Difference from installed** | **1,926.44140625** | **2,020,020,224** |

### Evidence from the same tablet and exact packaged configuration

- Read-only extraction of the R40 GMEM+encoder payload ADT (`mcopy -i payload.img ::/EFI/UniXNU/Payloads/kernel.macho.adt ...`, then the board's ADT parser) gives `/chosen/darwinboot-memory-size=0x37fe00000` = 13.998046875 GiB, `/chosen/dram-base=0x80000000`, `/chosen/dram-size=0xb80000000`. The latter is a **physical address range**, not the sum of bytes of installed RAM; there is a large non-DRAM gap between the banks. The memory class is 8, the intended 16 GiB SKU.
- The actual R41 mainline and diagnostic boot logs each report `pmap` excluding `0x8af700000..0x8b0000000` (9 MiB) and `0x8b5500000..0x8c0000000` (171 MiB), then `memory outside the span: 77711 pages adopted, 0 refused`. The historical same-unit `root-47-adopt-dram/usb.log` directly reported `ELDEN_MEMMAP window base=0x880004000 size=0x37fe00000`. The 14 GiB high bank extends from `0x880000000` to `0xc00000000`; the 14 GiB−2 MiB aligned window leaves only about 2 MiB at its boundaries. The 180 MiB high holes are deliberately never used.
- In `arm_vm_init.c`, `max_mem = mem_size - arm_vm_excluded_size`; `elden-24b156-window-outside-memory-adoption.patch` adds `adopted * PAGE_SIZE` to `max_mem`, `max_mem_actual` and the related memory counters. On iPadOS `hw.memsize` reads `max_mem` (`kern_mib.c`). This yields `0x37fe00000 - 0xb400000 + 0x12f8f000 = 0x38798f000`, matching the archived same-unit read-only sysctl response exactly. `vm_page_bootstrap` free and wired counts describe the allocator at a different instant, not physical capacity.
- The actual R40/R41 packaged boot argument lists have `vm_compression_limit=1572864` (1,572,864 * 4 KiB = 6 GiB compressor **virtual pool**, not a physical memory cap); they have no `maxmem` restriction or `memory-outside=0`. The boot log shows adoption working. The 256 MiB A830 hybrid pool is reserved from managed memory after boot, not subtracted from `hw.memsize` as another missing physical bank. Its dynamic fallback remains native pageable wired memory.

## Why most of the low 2 GiB is not adopted

The real firmware build log identifies `Platforms/PakalaPkg/Device/lenovo-y700g4/Library/PlatformMemoryMapLib/PlatformMemoryMapLib.c`. Its **static** low-bank descriptions sum as follows; these are build-source ranges, not the final EBS memory-map types or proof of ownership of every unlisted hole.

| Static low-bank description | MiB |
|---|---:|
| `Reserv` entries | 798.1875 |
| `BsData`/`RtData` entries | 20 |
| Unlisted gaps between entries | 760.8125 |
| `Conv`: DXE Heap | 469 |
| Total | 2048 |

The principal named `Reserv` entries are PIL/DSP firmware 407 MiB, a legacy labelled low `Kernel` range 256 MiB, Display Demura 44.5 MiB, splash/display 43 MiB, initial `NOMAP` 25.375 MiB, and miscellaneous 21.3125 MiB. A label or unlisted gap is not sufficient to conclude the memory may be reclaimed.

Actual same-unit firmware discovery (`root-41-memmap/usb.log`) listed low free runs `0xb90c0000 + 0x14670000`, `0xcfbc0000 + 0x13b0000`, `0xd0f80000 + 0x230000`: 348.3125 MiB total. In `root-47-adopt-dram/usb.log`, 89,168 pages were adopted and `max_mem=0x38a650000`. The other reported ~1.94 MiB run near the high bank's end was not adopted because the outside-memory implementation adopts only ranges below the window.

The modern R40 payload ADT declares four low-bank `/chosen/darwinboot-memory-outside-kept` DMA reservations:

| Base | Size | MiB |
|---|---:|---:|
| `0xd1000000` | `0x10000` | 0.0625 |
| `0xba000000` | `0x1618000` | 22.09375 |
| `0xbb618000` | `0x1618000` | 22.09375 |
| `0xbcc30000` | `0x10000` | 0.0625 |
| Total | | 44.3125 |

These are outside the high window; the two ~22 MiB surfaces are the reserved display buffers, and the small spans include the touch/other DMA pages. They account for almost all of the change between the original 348.3125 MiB adoption and the current 303.55859375 MiB (remaining 0.44140625 MiB difference requires the current-EBS range report, not guesswork). The scanout addresses must not be handed to general VM merely to improve `hw.memsize`.

DarwinBoot's `MemoryWindow.h` intentionally counts only `EfiConventionalMemory`, `EfiLoaderCode` and `EfiLoaderData` inside the window. Its outside-range list is stricter: conventional/free memory only, aligned to 64 KiB, runs of at least 1 MiB. Boot-services data/code is not reclaimed simply on ExitBootServices: the firmware may have set up a device still performing DMA. The conservative ownership contract is documented in the source. Historical discovery listed approximately 14,504 MiB of usable firmware-provided ranges; practically all of those available at that boot were adopted. That is different from claiming the missing portion of the installed 16 GiB is all irreclaimable silicon/secure memory.

## Cross-device Android reference and opportunity (not current ownership evidence)

A **different** captured 16 GiB TB322FC raw Android FDT (`.../reports/artifacts/gunyah-capid-20261024/android-fdt.dtb` in the local xiaquwan1001 reference checkout, 2 address and 2 size cells) has `/memory/reg` totalling 15,520.93359375 MiB, with top address `0xc00000000`: high-bank 14,156 MiB (the same two 180 MiB holes) and low-bank 1364.93359375 MiB. In its low-bank reserved-memory nodes, `no-map` spans total 500.19140625 MiB and are already excluded from its memory/reg; named `reusable`/other reservations overlap reg by 219 MiB (176 MiB reusable and 43 MiB splash). Major named `no-map` regions there include Gunyah 18 MiB, modem MPSS 246 MiB, DSM 83.5 MiB, ADSP/SLPI 58.5 MiB, CDSP 25 MiB, camera/video/CVP firmware, AOP/TZ, and fixed SMEM, among others. These must not be added to memory/reg as if they were unowned DRAM; there are additional unmapped gaps with no names in that FDT.

After taking only that reference Android memory/reg, subtracting *all* its named reserved-memory `reg` ranges, and intersecting the result with unlisted gaps in our static UEFI low map, the observed intersection is **303.171875 MiB**. Its largest segments are `0xe3720000..0xf3800000` (256.875 MiB), `0xd65c0000..0xd8000000` (26.25 MiB) and `0xa6180000..0xa7000000` (14.5 MiB). Another 256 MiB intersects the static labelled low `Kernel` range `0xa8000000..0xb8000000`. The total ~559.17 MiB is a **cross-device investigation opportunity**, not proven safe memory to reclaim. The raw Android FDT of our current physical unit was not located in the available captures. The local `inputs-elden/elden-upstream.dtb` is only the 256 MiB bring-up placeholder, and `elden-firmware-memory.dts` describes a sanitized 12 GiB capture; neither may substitute for the current 16 GiB unit's live source.

### Required read-only proof before changing capacity

1. On the same tablet, use the existing `/mem` read-only endpoint to record only VM statistics (no tokens or process list are needed), and boot a RAM image with **`elden-memmap=1`** to print exact current `gPhysBase`, `gPhysSize`, `max_mem`, `max_mem_actual` and the `/chosen/darwinboot-memory-outside`, `-excluded`, `-outside-kept`, and loader-input intervals. This only enables reporting. Match it to the exact RAM image hash and active boot args.
2. Capture that *same* unit's stock Android `/sys/firmware/fdt`, `/proc/iomem` and `/proc/meminfo` when it is intentionally brought up in stock Android. Retain only the memory/reg and reserved/ownership evidence needed for the analysis. A reference FDT does not authorize remapping another unit's low memory.
3. Obtain a typed, read-only EFI `GetMemoryMap` report immediately before `ExitBootServices`, comparing only current actual conventional runs, loader/runtime and DMA reservations, and physical addresses proven by the current firmware. The existing kernel physical readability probe is **not** an ownership proof (readable memory may still be another owner's or a DMA target).
4. Do not remove high excluded intervals, fixed display/touch/peripheral/remoteproc allocations, or secure-world carve-outs. Do not mark the unlabeled ranges conventional solely because a different Android capture included them. For a genuinely validated low free range, prefer the existing outside-memory adoption contract, preserving its address/ownership checks, rather than broadening the linear high window or reporting fictitious capacity. Use staged RAM A/B tests for any carefully justified future map change.

## Relation to the GPU Prepare bottleneck

Capacity and latency are separate. In the archived R38 actual `/mem` snapshot, total was 14,457.56 MiB, free 8,832.50 MiB and wired 2,180.83 MiB; this was not a system out of physical memory. Additional verified physical capacity could reduce reclaim/pressure on workloads with genuine scarcity, but cannot remove the native I/O-wire work for each freshly backed, large GPU allocation. The R41 diagnostic already matched three large `backboardd` texture requests: 69.28125 MiB reported size→80 MiB BO (17.348 ms Prepare), 86.48828125→96 (20.041 ms), and 105.578125→112 (23.375 ms). The wire cost was approximately 0.21 ms/MiB in that sample. Turnip's size classes rounded those three up by 26.65 MiB combined; this is directly measurable allocator work, independently of adding physical capacity. The 192 MiB gallery event still requires matched provenance/reuse evidence (see `FLUIDITY-MEMORY-TRACE.md`). Do not enlarge a permanent wired GPU reservation just to hide the first-use cost without a real residency/thermal and overall-flow A/B.

This is an accounting and read-only verification plan. No reservation, ownership policy, memory-class value, boot argument limiting memory, or firmware map was changed.
