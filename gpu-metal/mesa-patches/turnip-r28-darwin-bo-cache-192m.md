# Turnip Darwin BO Cache Round 28 Tuning (`tu_knl_darwin.cc`)

Changes applied in `src/freedreno/vulkan/tu_knl_darwin.cc`:
- Default `TU_DARWIN_BO_CACHE_MB`: `192 MiB` for compositor (`backboardd`/`WindowServer`), `96 MiB` for clients (up from `64 MiB`), retaining CPU unmap on `>= 4 MiB` BOs and instant flush on `DISPATCH_MEMORYPRESSURE_WARN | CRITICAL`.
- Large-BO-first eviction in `darwin_cache_put()`: when `cache_bytes > budget`, evicts oldest `>= 4 MiB` BOs first so 32-48 MiB image allocations cannot evict hot `< 4 MiB` command-stream and descriptor BOs.
- Idle trim TTL in `darwin_cache_trim()`: `10 s` for compositor, `3 s` for clients (up from `1 s`), with `darwin_arm_idle_trim()` timer `5 s`.
