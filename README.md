<div align="center">
  <img src="assets/logo.png" alt="Vortex Memory Profiler" width="600" />

  <h1>Vortex Memory Profiler</h1>

  <p>
    Heap profiler and leak detector for C and C++ programs on Linux and WSL2.<br/>
    No recompilation, a live web dashboard, and SARIF reports for CI.
  </p>

  <p>
    <a href="https://github.com/Gabry022003/vortex-mem/actions/workflows/ci.yml"><img src="https://github.com/Gabry022003/vortex-mem/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
    <a href="https://gabry022003.github.io/vortex-mem/"><img src="https://img.shields.io/badge/docs-GitHub%20Pages-blue" alt="Documentation" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-green" alt="MIT License" /></a>
  </p>
</div>

Vortex hooks `malloc`, `free`, `new` and `delete` through `LD_PRELOAD`, so it works on any
dynamically linked binary, including ones you cannot rebuild. It records every allocation with its
call stack, reports leaks and heap errors at exit, and can stream what it sees to a dashboard in
your browser while the program runs.

```bash
curl -fsSL https://raw.githubusercontent.com/Gabry022003/vortex-mem/main/install.sh | bash
vortex run ./your_program
```

## Contents

- [What it finds](#what-it-finds)
- [Installation](#installation)
- [Usage](#usage)
- [Dashboard](#dashboard)
- [CI and SARIF](#ci-and-sarif)
- [C/C++ API](#cc-api)
- [Suppressions](#suppressions)
- [Options](#options)
- [Performance](#performance)
- [Development](#development)
- [Security](#security)

## What it finds

- Memory leaks, with exact count and size (also when stack capture is sampled)
- Double frees and invalid frees
- Mismatched `new` / `delete` / `delete[]` / `free`
- Heap overflows and underflows (with `--heavy` or `--guard`)
- Use-after-free (with `--heavy` or `--guard`)
- Heap fragmentation and memory retained by the allocator

Error reports show where the block was allocated, where it was freed and where the problem was
detected. A report is written even when the program crashes, including crashes from inside a
corrupted `malloc`.

**Limits.** Vortex only looks at the heap: it does not catch stack or global overflows, or reads
of uninitialised memory. In the default and `--heavy` modes an overflow is found when the block is
freed or at exit, not at the instruction that caused it; only `--guard` stops at the faulting
access, and only for the sampled allocations. If you need every memory access checked, use a
binary-instrumentation checker or a compiler-based sanitizer. Vortex is the faster option when you
cannot recompile, want to watch memory live, or need a quick gate in CI.

| | Vortex | Binary-instrumentation checkers | Compiler-based sanitizers |
|---|---|---|---|
| Recompilation needed | No | No | Yes |
| Typical slowdown | 1.05x – 2x (up to ~5x on allocation-heavy loops) | 4x – 8x on our benchmark | ~2x |
| Prebuilt / vendor binaries | Yes | Yes | No |
| Overflows and use-after-free | At free/exit, or at the access with `--guard` | At the access | At the access |
| Stack, globals, uninitialised reads | No | Uninitialised reads | Stack and globals |
| Live dashboard | Yes | No | No |
| SARIF output | Built in | Needs a converter | Needs a converter |

## Installation

Vortex runs on Linux (x86_64, aarch64) and on WSL2. It needs `gcc`, `g++`, `make` and `binutils`;
`npm` is only needed to build the dashboard.

**Installer.** Builds the `v1.3.0` release from source. It accepts `--prefix DIR` and
`--uninstall`, and `VORTEX_REF` selects another tag.

```bash
curl -fsSL https://raw.githubusercontent.com/Gabry022003/vortex-mem/main/install.sh | bash
```

**Prebuilt release.** Each release ships a tarball, its SHA-256 checksum and a build-provenance
attestation:

```bash
V=v1.3.0; A=linux-$(uname -m)
curl -fsSLO https://github.com/Gabry022003/vortex-mem/releases/download/$V/vortex-$V-$A.tar.gz
curl -fsSLO https://github.com/Gabry022003/vortex-mem/releases/download/$V/vortex-$V-$A.tar.gz.sha256
sha256sum -c vortex-$V-$A.tar.gz.sha256
gh attestation verify vortex-$V-$A.tar.gz --repo Gabry022003/vortex-mem   # optional
tar -xzf vortex-$V-$A.tar.gz && ./vortex-$V-$A/vortex run ./your_program
```

**From source.**

```bash
git clone https://github.com/Gabry022003/vortex-mem.git
cd vortex-mem
make -j$(nproc)
sudo make install        # optional
```

## Usage

```bash
vortex run ./your_program [args...]      # dashboard on http://localhost:8000
vortex run --heavy ./your_program        # red zones and quarantine: overflows and use-after-free
vortex run --guard 16 ./your_program     # guard pages for 1 in 16 allocations
vortex run --ci ./your_program           # no dashboard, exit code 1 on leaks or errors
vortex run --ci --sarif ./your_program   # also write vortex_report.sarif
```

Build your program with `-g` to get file names and line numbers, and with `-fno-omit-frame-pointer`
(or `-O0`) for more accurate stacks. Without `-g`, frames are shown as `module+offset`.

To see it on a program with known bugs, run `make demo`. It runs `examples/demo_app.c`, which has
a buffer overflow, a use-after-free and a leak:

```text
--- Vortex Memory Report ---
[!] 41 leaks detected (6528 bytes)
[!] 2 memory errors detected
Report saved to: .../vortex_report_demo.json
```

**Reports.** The JSON report goes to `./vortex_report.json` in the directory you run `vortex`
from (change it with `VORTEX_OUTPUT`). Files are written under a temporary name and then renamed,
so nothing ever reads a half-written report. Child processes inherit the profiler: a forked child,
or a program started with `system()`, `popen()` or `exec`, writes its own
`vortex_report_<pid>.json` next to the main one. On `SIGINT`, `SIGTERM` and fatal signals the
report is still written before the process exits with the original signal.

## Dashboard

Without `--ci`, Vortex starts a small HTTP server and opens the dashboard, which updates live
over Server-Sent Events.

<div align="center">
  <img src="docs/assets/dashboard-overview.webp" alt="Vortex dashboard" width="860" />
</div>

It shows memory usage over time, live allocations and page faults, a flame graph of where memory
is allocated, statistics per call site, and the error list with all three stacks. An analysis
panel points out patterns such as leaks inside loops, containers that keep growing, short-lived
allocations that could live on the stack, and heap fragmentation.

## CI and SARIF

`--sarif` writes a SARIF 2.1.0 file that GitHub Code Scanning, the VS Code SARIF viewer, GitLab and
SonarQube can read. On GitHub the findings show up as annotations on pull requests:

```yaml
- name: Run tests under Vortex
  run: |
    curl -fsSL https://raw.githubusercontent.com/Gabry022003/vortex-mem/main/install.sh | sudo bash
    vortex run --ci --heavy --sarif vortex_report.sarif ./bin/my_test_suite

- name: Upload results to code scanning
  uses: github/codeql-action/upload-sarif@v3
  if: always()
  with:
    sarif_file: vortex_report.sarif
```

In `--ci` mode the exit code is 1 when leaks or errors are found, or when no readable report was
produced. `--no-fail` turns this off.

## C/C++ API

`include/vortex.h` lets the program control the profiler. The functions are weak symbols, so the
same binary still runs normally without Vortex.

```c
#include <vortex.h>

int main(void) {
    if (vortex_is_active())
        printf("running under Vortex\n");

    vortex_pause();                 /* allocations made here are never reported, */
    init_third_party_library();     /* and freeing them later is not an error    */
    vortex_resume();

    vortex_checkpoint("start_processing");   /* marker on the dashboard timeline */
    do_work();

    vortex_dump_report("checkpoint_report.json");   /* report without exiting */
    return 0;
}
```

## Suppressions

Put known or intentional leaks in a `.vortexignore` file in the working directory, or pass a file
with `--suppress`. Each line is matched as a substring against the call stack of the leak or error:

```text
# third-party driver setup
libnvidia-glcore
dbus_threads_init
```

glibc's stdio buffer is always ignored and needs no rule. `summary.ignored_leaks` in the report
counts only what your rules removed.

## Options

| Flag | Environment variable | Description |
|---|---|---|
| `--ci`, `--headless` | | No server or browser; write JSON/SARIF only |
| `--heavy` | `VORTEX_RED_ZONES=1` `VORTEX_QUARANTINE=1` | 16-byte canaries and quarantine of freed memory |
| `--guard <N>` | `VORTEX_GUARD=N` | Guard pages for 1 in N allocations; stops at the faulting instruction |
| `--guard-exact` | `VORTEX_GUARD_EXACT=1` | Align guarded blocks to the exact byte, also for blocks under 16 bytes |
| `--sample <N>` | `VORTEX_SAMPLE=N` | Capture the stack for 1 in N allocations; leak totals stay exact |
| `--sarif [file]` | `VORTEX_SARIF=1` | Also write a SARIF 2.1.0 report |
| `--suppress <file>` | `VORTEX_SUPPRESS=file` | Suppression file (default `.vortexignore`) |
| `--no-symbols` | `VORTEX_SYMBOLIZE=0` | Skip `addr2line`; faster exit, `module+offset` frames |
| `--no-fail` | | In `--ci` mode, always exit with 0 |
| `-p`, `--port <port>` | `VORTEX_HTTP_PORT` | Dashboard port (default 8000) |
| `--udp-port <port>` | `VORTEX_UDP_PORT` | Telemetry port (default 8001) |

## Performance

Almost all of Vortex's cost is capturing the call stack: about 0.8 µs per allocation with full
stacks and 0.1 µs with `--sample 16`. How much that slows a program down depends on how often it
allocates.

The table shows the slowdown against a native run for one `malloc` + `free` followed by a fixed
amount of work (`tests/bench_workload.c`, single thread, Intel i7-13700H, WSL2 Ubuntu 22.04). Every
tool runs the same, natively calibrated, amount of work.

| Work per allocation | Allocations/s (native) | Vortex | Vortex `--sample 16` | Binary-instrumentation checker |
|---|---|---|---|---|
| 200 ns | 5.1 M | 4.8x – 5.1x | 1.7x – 1.8x | 8.0x |
| 1 µs | 1.0 M | 1.8x | 1.1x | 4.6x |
| 5 µs | 201 k | 1.1x – 1.2x | ~1.0x | 3.7x |
| 20 µs | 50 k | 1.06x – 1.1x | ~1.0x | 3.8x |

The work loop here is register-only arithmetic, which is the best case for instrumentation tools;
on code that touches a lot of memory the gap is larger. To measure on your machine:

```bash
make bench                                    # Vortex overhead at different allocation rates
REF_TOOL="<tool> <args>" make bench-compare   # same workload under another tool
```

## Development

```bash
make -j$(nproc)                              # library, server, tests and demo
cd frontend && npm ci && npm run build       # dashboard (Node.js 20+)
make test                                    # 93 checks
```

The tests cover leak detection, multithreading (including concurrent resizes of the tracker),
`fork` and child-process reports, C++ `new`/`delete`, quarantine and guard-page detection, crash and
signal handling, `vortex_pause()`, suppressions and SARIF output.

| Path | Role |
|---|---|
| `src/preload.c` | Allocation hooks via `dlsym(RTLD_NEXT)`, signal handlers for crash reports |
| `src/tracker.c` | Striped hash table of live allocations, quarantine, lifetimes |
| `src/guard.c` | Sampled guard-page allocator |
| `src/stacktrace.c` | Stack capture and batched symbol resolution with `addr2line` |
| `src/analyzer.c` | Pattern detection (loop leaks, growing containers, fragmentation) |
| `src/report.c` | JSON and SARIF output |
| `src/server.c` | HTTP and UDP server for the dashboard |
| `frontend/` | React dashboard |

When changing the profiler:

- Bookkeeping memory must come from `mmap`, never from the hooked allocator, and hooks must stay
  re-entrancy safe (`vx_in_hook`).
- Keep early exits out of the hot path before the stack capture (mark them `VX_UNLIKELY`); they
  slow down the unwinder on every allocation. Compare `make bench` before and after.
- Add a test for any new detection in `tests/test_regress.c` or `tests/run_tests.c`, and note the
  change in `CHANGELOG.md`.

## Security

`libvortex.so` runs inside the profiled process with its privileges, so only profile programs you
would run anyway. The dashboard has no authentication: it listens on `127.0.0.1` and rejects
requests with a non-local `Host` header. `VORTEX_BIND_ALL=1` exposes it and the reports to the
network; use it only on a trusted network. Reports contain call stacks and source paths, so treat
them like a core dump.

See [SECURITY.md](SECURITY.md) for the full security model and for how to report a vulnerability
privately.

## License

MIT. See [LICENSE](LICENSE).
