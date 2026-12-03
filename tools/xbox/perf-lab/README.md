# Jadyx Perf Lab — 1-by-1 Xbox Performance Test Kit

This build (`perf-lab`) reads an optional writable override file on every game launch:

1. `LocalState\boot_override.cfg`
2. `LocalState\jadyx\boot_override.cfg` *(applied second if both exist)*

You do **not** need to rebuild or reinstall `.appx` between tests, and you do **not** even need to restart Jadyx:
1. Exit the game back to the Library.
2. Replace `LocalState\jadyx\boot_override.cfg` with the next `.cfg` file (via Xbox Device Portal → File Explorer → `LocalAppData\Jadyx.Canary...\LocalState\jadyx\` or Jadyx's built-in File Manager).
3. Launch the game again and verify in `LocalState\jadyx\log\jadyx_diag.txt` that `boot_override.cfg: loaded ...` appears with your key.

---

## Step-by-Step Testing Order

Pick **one fixed save/scene** (camera pan + combat/area transition) and turn on the **Performance Overlay** in `Settings → System`.

### Phase A — Tier 1 Baseline (UI / `00_baseline_tier1.cfg`)
Copy `00_baseline_tier1.cfg` → `boot_override.cfg` (or set manually in Jadyx UI: **Upscaling = Bilinear**, **GPU Accuracy = Low**, **Shaders = Skip**).
Record your **Baseline FPS / 1% low / stutter** before moving to Phase B.

### Phase B — Test Each Setting 1-by-1
Each `.cfg` file below starts from `00_baseline_tier1.cfg` and adds **only ONE test change** so you can measure its exact gain or regression in isolation:

| File | Setting Tested | Expected Impact |
| :--- | :--- | :--- |
| `00_baseline_tier1.cfg` | `upscaling=bilinear`, `gpu_accuracy=low`, `async_pipelines=full` | Baseline (removes 4K FSR, High GPU syncs, 6 ms PSO wait budget) |
| `01_logging.cfg` | `log_filter=*:Critical`, `log_flush_line=0` | Cuts synchronous SSD log flushes |
| `02_no_audit_bugtracker.cfg` | `memory_audit=0`, `bug_tracker=0` | Removes 60 s process-heap lock & log tap |
| `03_jit_shared.cfg` | `jit_shared_cache=1` | 1 shared JIT code cache instead of 4×256 MiB private caches |
| `04_jit_inline.cfg` | `jit_thunks=0` | Inline guest loads/stores (no function call/ret per access) |
| `04b_jit_shared_inline.cfg` | `jit_shared_cache=1` + `jit_thunks=0` | Combined `eden-uwp 0.4.0.8` JIT mode |
| `05_jit_pageable.cfg` | `jit_lock_code=0`, `jit_lock_exec=0` | Releases locked working-set RAM *(watch stability on heavy games)* |
| `06_no_geo_oob.cfg` | `geo_oob=0` | Disables per-draw CPU OOB index scan & fix |
| `07_pso_priority.cfg` | `pso_workers=2`, `pso_priority=2`, `pso_boost=3` | Faster foreground shader compilation with lower contention |
| `08a_swap_no_pause_hosts.cfg` | `guest_swap_pause_hosts=0` | Stops Permafrost from suspending GPU/audio/host threads on read-back |
| `08b_swap_no_pause_fill.cfg` | `guest_swap_pause_hosts=0`, `guest_swap_pause_fill=0` | Unpaused incremental swap read-back (no stop-the-world pause) |
| `09_swap_thresholds.cfg` | Lower swap/texture eviction thresholds (`320`–`640` MiB free) | Delays premature swapping/eviction from 1024/768 MiB free |
| `10_cpu_pin_eden.cfg` | `cpu_pin=map:...` isolating Core 0, GPU, and background workers | Matches `eden-uwp 0.4.0.8` Core-0 + foreground/background split |
| `11_pso_fold.cfg` | `pso_fold=on` | Jadyx experimental PSO key folding (fewer unique shaders compiled) |
| `12a_shader_unorm_off.cfg` | `unorm_round=0` | Skips injected UNORM8 tie-down rounding in fragment shaders |
| `12b_shader_depth_bias_off.cfg` | `depth_bias_shader=0` | Skips injected fragment-shader depth bias |
| `12c_shader_a2c_off.cfg` | `a2c_shader=0` | Skips injected alpha-to-coverage shader dither |
| `12d_shader_cube_half_off.cfg` | `cube_sanitize=0`, `half_ftz=0` | Skips cube NaN sanitize & fp16 denormal flush ALU ops |
| `12e_small_bc_palette_off.cfg` | `small_bc_palette=0` | Skips CPU guest-palette decode for small BC1-3 textures |
| `99_eden_full_profile.cfg` | All `eden-uwp`-style wins combined | Full combined profile for end-to-end comparison |

### Phase C — Standalone Single-Setting `.appx` Builds (Optional)
If you also want separate `.appx` builds with a single setting baked directly into `boot.cfg`, open **GitHub → Actions → Perf Lab Build → Run workflow** and enter the key(s) into `extra_boot_cfg` (for example `jit_shared_cache=1` or `pso_fold=on`).

### Phase D — Tier 3 C++ Ports (`tier3-all` or individual `tier3-*` branches)
All Tier 3 ports default to **OFF** and are toggled individually in `boot_override.cfg`:

| File | Feature Tested | Branch |
| :--- | :--- | :--- |
| `20_tier3_pso_critical_lane.cfg` | `pso_critical_lane=1` (2-thread foreground `D3D12PipelineCritical` lane) | `tier3-pso-critical-autotuner` / `tier3-all` |
| `21_tier3_pso_auto_tune.cfg` | `pso_auto_tune=1` (1 s FPS-probing builder concurrency auto-tuner) | `tier3-pso-critical-autotuner` / `tier3-all` |
| `22_tier3_pso_critical_and_autotune.cfg` | Both `pso_critical_lane=1` + `pso_auto_tune=1` | `tier3-pso-critical-autotuner` / `tier3-all` |
| `23_tier3_jit_page_reuse.cfg` | `jit_page_reuse=1`, `jit_cap_floor_mib=192`, `jit_release_cap_mib=0` | `tier3-jit-page-reuse` / `tier3-all` |
| `24_tier3_elastic_clock.cfg` | `elastic_clock=1` (adaptive Q16.16 0.85×–1.0× guest clock + self-harm guard) | `tier3-elastic-clock` / `tier3-all` |
| `25_tier3_all_combined.cfg` | Full combined Tier 1 + Tier 2 + Tier 3 profile | `tier3-all` |
