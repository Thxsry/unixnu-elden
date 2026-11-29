# SoftwareAES

Software AES-CBC through `IOAESAccelerator` (backed by the kernel's registered `corecrypto`, using ARMv8.2 Crypto Extensions `FEAT_AES` / `FEAT_SHA256` on SM8750 Oryon).

Built into the kernel and used by the `sheng` and `elden` (`ipados-27.2.1-24B156`) crypto paths.

## Implementation & Telemetry

A request expands its AES key schedule once per `performAES()` call and streams in 4096-byte pieces through a scrubbed kernel bounce buffer via `aes_encrypt_cbc` / `aes_decrypt_cbc` (registered `com.apple.kec.corecrypto`). RAII scrubbers (`cc_clear`) zero derived keys, expanded key schedules, chaining IVs, SHA-256 contexts, chip-ID temporaries, and bounce buffers across every exit path.

Exported `extern "C"` diagnostics:
- Request throughput: `native_aes_completed`, `native_aes_raw_key_uses`, `native_aes_bytes`, `native_aes_ticks`.
- Per-device UID0 stand-in derivations (`0x8a4` boot nonce, `0x899` FairPlay local wrap, `0x89c` FairPlay UID0-parented key): `native_aes_nonce_key_uses`, `native_aes_fairplay_key_uses`, `native_aes_fairplay_0x89c_key_uses`.
- Permanently refused hardware/shared selectors (`0xbb8` hardware descrambler, `0x8a1` GID1, raw GID/UID slots) and `native_aes_format_diag()` formatter for `kern.unixnu_fairplay_diag`.
- Refused selector diagnostics (reset after start-up KAT so post-boot telemetry is clean):
  - `native_aes_unsupported_key`, `native_aes_last_unsupported_selector`
  - `native_aes_unsupported_ring[16]` + `native_aes_unsupported_ring_head` (last 16 refused selectors)
  - `native_aes_unsupported_hist_selector[16]` + `native_aes_unsupported_hist_count[16]` + `native_aes_unsupported_hist_overflow` (deduplicated per-selector counts)
  - `native_aes_probe_unsupported_count`, `native_aes_last_probe_unsupported_selector` (`isKeySupported()` refusals)

See [`docs/IPADOS27-SM8750-PLAN.md`](docs/IPADOS27-SM8750-PLAN.md) for the full iPadOS 27.2.1 (`24B156`) selector audit, SM8750 Oryon `FEAT_AES` vs QCE evaluation, and live-silicon verification plan.

## Host Validation

```bash
python3 -m unittest tests/test_software_aes.py -v
```

Build and interface details: [documentation](https://unixnu.com/drivers/software-aes). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).
