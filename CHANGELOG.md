# Changelog

All notable changes to the **Vortex Memory Profiler** project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [1.3.0] - 2026-11-26

### Added
- **SARIF v2.1.0 Export**: Full support for `--sarif [file]` or `VORTEX_SARIF=1`, generating standard OASIS SARIF reports directly consumable by GitHub Code Scanning, VS Code SARIF Viewer, GitLab CI, and SonarQube.
- **Suppression Rules (`.vortexignore`)**: Configurable via `.vortexignore` or `--suppress <file>` (`VORTEX_SUPPRESS`) to filter known library leaks or intentional allocations.
- **Public Programmatic C/C++ API (`include/vortex.h`)**:
  - `vortex_is_active()`: Query whether the process is being monitored.
  - `vortex_pause()` / `vortex_resume()`: Programmatically control profiling scope.
  - `vortex_checkpoint(name)`: Insert named milestone markers on the live telemetry timeline.
  - `vortex_dump_report(path)`: Snapshot memory status on-demand without terminating the process.
  - Includes weak symbol fallbacks for compilation without linking issues when running unprofiled.
- **Quick One-Liner Installer (`install.sh`)**: Direct shell installer (`curl -fsSL ... | bash`) supporting Linux and WSL2 with automatic dependency checking and `--uninstall` option.
- **GitHub Release Automation**: Workflow (`.github/workflows/release.yml`) bundling precompiled Linux x86_64 and aarch64 binaries, the web dashboard, SHA-256 checksums and a signed build-provenance attestation; the full test suite must pass before anything is published.
- **Comparative Benchmark Suite (`tests/bench_compare.sh`)**: Measures execution speedup of Vortex vs another tool passed as `REF_TOOL`.
- **Changelog**: Added `CHANGELOG.md`; development notes are in the README.
- **Mismatched free detection**: memory allocated with `new`, `new[]` or `malloc` and released with the wrong function (`free`, `delete`, `delete[]`, `realloc`) is reported as *Mismatched Free* (SARIF rule `VORTEX007`).
- **Per-process reports for child processes**: a forked child, or any program it starts, writes `vortex_report_<pid>.json` (and `.sarif`) next to the main report instead of overwriting it (`VORTEX_ROOT_PID` marks the profiled process).
- **Emergency allocator for crash reports**: after a fatal signal (or a termination signal that interrupts the allocator) all allocations, including glibc-internal ones such as `fopen()`, are served by Vortex's mmap-based allocator. A report is now written even when the program aborts from inside a corrupted `malloc`/`free`, where glibc's arena lock is held.
- 33 new checks (93 in total), including an 8-thread stress test of concurrent tracker resizes; the 12 that target the bugs below fail on the 1.2 code.

### Fixed
- **Tracker Stripe Concurrency**: Added `resize_lock` with atomic test-and-set serialization in `resize_stripe_sync` (`src/tracker.c`) to eliminate the race condition during hash table resize.
- **Error Array Allocation Cap**: Capped dynamic error array expansion at `VX_MAX_ERRORS` (100,000) in `src/tracker.c` to prevent unbounded memory usage on repetitive error loops.
- **HTTP Server Thread Throttling**: Added atomic active client tracking (`MAX_ACTIVE_CLIENTS = 64`) with 503 Service Unavailable responses in `src/server.c` to protect against connection flooding.
- **Boot Allocator Teardown**: Implemented `vx_boot_cleanup()` in `src/bootstrap.c` called at library destructor (`vortex_fini`) to unmap auxiliary boot chunks.
- **`vortex_pause()` false positives**: freeing a block allocated while paused (or reallocating it, which could crash in heavy mode) was reported as an *Invalid Free*, or as a *Double Free* when the address had been used before, in which case the block was not actually freed. Paused blocks are now recorded for bookkeeping, marked as ignored and never reported. `VORTEX_TRACK_ALLOCS=0` now means "start paused".
- **Hash table clustering**: the tracker and the call-stack table used the same hash bits to pick the stripe and the slot, so only 1/64 of the slots could start a probe sequence. Up to 23% faster with many live allocations.
- **Hot-path layout**: early exits placed before the stack-capture call made libgcc's unwinder replay extra CFI state for every frame; they are now moved out of the hot path. Thread-locals use the `initial-exec` TLS model (no `__tls_get_addr()` call per malloc/free).
- **Truncated reports on Ctrl+C**: the `SIGINT`/`SIGTERM` handler waited only 2 s while symbol resolution could take 30 s. It now waits for the report (symbol resolution capped at 8 s) and the process ends with the original signal instead of a plain exit code.
- **Missing crash report when a program aborts inside `free()`**: the telemetry thread sampled heap statistics with `mallinfo2()`, which waits for the arena lock that the crashing thread never releases, so now and then no report was written. Heap sampling now runs on its own thread, and the first sample is taken during initialization: calling `mallinfo2()` before the program's first `malloc()` raced with glibc's malloc initialization and could crash the program at startup (SIGSEGV inside `mallinfo2`, seen on glibc 2.39). When the report timed out, the process also ended with exit code 128+N instead of the signal, because the signal was still blocked inside its handler.
- **Atomic report files**: JSON and SARIF reports are written to `<file>.tmp.<pid>` and renamed, so readers never see a partial file.
- **Async signals on the telemetry thread** are now blocked, so a `SIGINT`/`SIGTERM` can no longer land on the thread that writes the report.
- **Bogus crash address for `abort()`**: `si_addr` is only reported for kernel-generated faults.
- **`realloc(p, 0)`** frees `p` and returns `NULL`, like glibc (a 1-byte allocation would leak in programs written for glibc semantics).
- **Integer overflow with red zones**: `malloc`/`calloc`/`realloc` of sizes close to `SIZE_MAX` wrapped around and wrote the canaries out of bounds.
- `posix_memalign`, `aligned_alloc`, `memalign`, `valloc`, `pvalloc` called from inside Vortex no longer fail with `ENOMEM`/`NULL`.
- **Launcher (`vortex`)**: the report is written to the current directory (it defaulted to the script's directory, i.e. `/usr/local/bin` once installed, where it could not be written); stale reports are removed before each run; the CI gate reads only the report summary and fails when no readable report was produced.
- **Installer (`install.sh`)**: it recognised any directory with a `Makefile` and `src/` as the Vortex sources (running the one-liner inside another C project built that project); it now also builds the web dashboard when `npm` is available, and re-installing no longer nests `frontend_dist/dist`.
- **Server**: `SIGPIPE` is ignored and every `send()` uses `MSG_NOSIGNAL` (defence in depth); report files are served only as plain `vortex_report*`/`test_report*` names ending in `.json`/`.sarif`.
- `summary.ignored_leaks` counts only leaks suppressed by user rules (glibc's stdio buffer is always ignored).
- CI and release workflows use Node.js 20 (Node 18 is end-of-life).
- **Benchmarks**: `bench_workload` calibrated its work loop under the tool being measured, so under a slow instrumentation tool it ran ~30x less computation and hid most of that tool's cost; the loop is now calibrated natively once and every tool runs the same work. The comparison script no longer prints a hard-coded "15x to 35x faster" conclusion, and the README numbers were re-measured (Vortex is 1.6x – 3.6x faster than a binary-instrumentation checker on this benchmark).

### Security
- Report files are created with `O_CREAT|O_EXCL|O_NOFOLLOW`: a symlink planted in a shared directory (e.g. `/tmp`) can no longer make Vortex overwrite another file (CWE-59).
- The one-line installer builds the **released tag** (`VORTEX_REF`, default `v1.3.0`) instead of whatever is on `main`, implements the documented `--prefix` option, and runs `npm ci --ignore-scripts` (no third-party install hooks, possibly as root).
- Dashboard build dependencies updated (Vite 6, patched esbuild and source-map-js): `npm audit` reports 0 vulnerabilities. These were build-time only: nothing vulnerable was shipped in `dist/`.
- GitHub Actions pinned to commit SHAs, workflow token permissions reduced to `contents: read` (release job: only what publishing needs), Dependabot for npm and Actions.
- Development container runs as a non-root user with a `.dockerignore`; `docker-compose` publishes the dev server on `127.0.0.1` only.
- Dashboard responses carry a Content-Security-Policy (`script-src 'self'`, `connect-src 'self'`, `frame-ancestors 'none'`, ...), `X-Frame-Options: DENY` and `Referrer-Policy: no-referrer`; URLs containing `%00` are rejected and non-GET requests get `405`.
- `SECURITY.md` with the security model and private vulnerability reporting.

---

## [1.2.0] - 2026-11-01

### Added
- **Sampled Guard-Page Allocator (`--guard N`)**: Hardware-assisted fault detection using `mprotect(PROT_NONE)` for exact-instruction overflow, underflow, and use-after-free diagnostics.
- **Detailed 3-Stack Diagnostics**: Tracking allocation site, free site, and faulting instruction site for memory errors.
- **Heap Retention Analysis**: Integrated `mallinfo2()` sampling with adaptive backoff to diagnose memory trapped below high-watermark survivor blocks.
- **Crash Reporting on Alternate Stack**: Intercepting `SIGSEGV`, `SIGBUS`, `SIGABRT` to output diagnostic reports before re-raising.

---

## [1.0.0] - 2026-09-15

### Added
- Initial release of Vortex Memory Profiler.
- `LD_PRELOAD` dynamic interception of standard memory allocation functions.
- 64-stripe concurrency table with microsecond-latency stacktrace collection.
- Real-time C web server streaming UDP telemetry to web browsers via SSE.
- React-based dashboard featuring memory timeline, flame graph, and callsites table.
