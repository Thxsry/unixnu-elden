# R45 deferred encoder byte snapshot optimization

This is an actual producer-path optimization candidate, **not** a claim that it resolves every GPU fence tail. The R42 stage traces put a large part of some Bilibili and gallery-open long intervals after native retirement and before the next validation. R44 additionally proved that heavy notification, rotation and gallery GPU work takes much longer **after** successful admission than in the submit call itself; that distinct GPU work/dependency path remains open.

In the existing `NBEncoder::bytes:` implementation, the deferred render/compute encoding path first constructs a `std::vector<uint8_t>` from the caller's Metal `set*Bytes` bytes, then the `[=]` closure **copies the vector** into the FIFO task. This adds two heap allocations for every nonempty byte snapshot, including synchronous re-entry on the encoder thread. `set*Bytes` must copy the caller data before returning; neither delaying that first copy nor borrowing the caller buffer is valid for asynchronous encoding.

The candidate's opt-in `EncodeByteSnapshot.h` preserves this contract. It stores 1–128 B of payload inline in the owning deferred closure and copies larger data to one vector, moving that vector into the closure. It never moves or deduplicates the actual native binding operation. The encoded FIFO order, runtime call/error handling, resource/completion ownership and submitted GPU work are unchanged. When already on the encoder thread, the call is synchronous and the runtime copies the payload before returning; staging is not necessary there. Null or zero-length input keeps the old deferred-path null pointer (the same runtime refusal), even if a zero-length input pointer was nonnull. `gEncodeThread` disabled still uses its original direct path. Memory allocation failure or an exception while constructing the deferred closure unwinds the snapshot rather than publishing a partial task.

The actual host test counts heap allocations in the snapshot path with both Clang and GCC. The old 16 B and 4096 B vector-plus-copy closures each allocate twice. New snapshots allocate zero times for 1, 16 and 128 B, and once for 129 and 4096 B (the same vector allocation identity across moves). Five sizes × 10,000 repetitions verify the exact copied bytes after caller mutation and the move into the optional used by trace closures; null, zero, allocation failure and exception-unwind coverage preserve behavior and cleanup. These counts exclude the runtime's own copies and the FIFO's existing chunk management; they are not a frame-rate benchmark.

The independent arm64e iOS 27 target plugin linked and passed strict signature verification using the qualified R44 bridge and its exact Turnip dylib. The packaged Turnip dylib is byte-identical (SHA256 `830d48142df49b2e8c65ac19a1ad7b03464420e7b3ba828d2fdc0bd40e449d71`) and runtime, shader-cache identity and scanout wire ABI match; the plugin CDHash is `9a934e5d1ab56d04602a25c7366f6f7b7aec4c4a`. No kernel change is needed for this producer optimization.

Use the **same** signed bundle in two independent RAM payloads with the following chosen flag, or set the corresponding release wrapper option:

```
--chosen-u32 elden-encode-bytes-fast=0   # ENCODE_BYTES_FAST=0, default
--chosen-u32 elden-encode-bytes-fast=1   # ENCODE_BYTES_FAST=1, experimental
```

The native diagnostic table/stage/pipeline/media tracing remains off in both. Repeat the same normal motion/rotation/HEIC gallery/Bilibili suite in comparable thermal, network-content and cache states; compare actual panel changes, input delivery, tails, and correctness. The experiment reduces guaranteed host-side allocations, but its effect on this specific device's frame production and overall acceptance must be determined by the matched hardware A/B. Do not enable the switch by default solely because the isolated unit/build tests pass.


### Actual on-device ordinary A/B

Both diagnostic-free RAM payloads used identical signed plugin/dylib and prelinked kernel SHA256 (`f14412d9…aeaa`, addon `ad242cce…3074`), with selective GMEM mode 1 and only `elden-encode-bytes-fast` varied (0/1). Full layout, prelink and packed ABI passed. Two repetitions of 12 motion scenes on each boot:

| Metric | OFF | ON |
|---|---:|---:|
| All 24 captures ≤10.5ms | 82.32% | 81.55% |
| Strict PASS / FAIL | 4 / 20 | 4 / 20 |
| ≥50ms intervals | 28 | 40 |
| Bilibili 6 captures ≤10.5ms | 85.59% | 85.67% |
| Bilibili missed refreshes | 339 | 292 |
| Home rotation 4 captures ≤10.5ms | 60.58% | 57.78% |
| GPU health / panel missing samples | 0 / 0 | 0 / 0 |

The source and host tests demonstrate the removal of redundant heap copies, but the ordinary system motion trial did not improve: large gaps and rotations worsened across these captures. Content/boot thermal state varied (initial OFF core samples were warmer than ON); this is not a proof that the optimization caused every regression, nor a qualifying overall gain. Keep `ENCODE_BYTES_FAST=0` as the ordinary default and leave the implemented candidate opt-in. The user-visible GPU-after-admission bottleneck remains distinct. Raw local captures: `r45-encode-bytes-off-live`, `r45-encode-bytes-on-live`.
