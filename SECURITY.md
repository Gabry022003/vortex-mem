# Security Policy

## Supported versions

Only the latest release receives security fixes.

| Version | Supported |
|---|---|
| 1.3.x | Yes |
| < 1.3 | No |

## Reporting a vulnerability

Please **do not open a public issue** for security problems.

Report them privately through GitHub's
[private vulnerability reporting](https://github.com/Gabry022003/vortex-mem/security/advisories/new)
(Security tab → "Report a vulnerability"). Include the Vortex version, your OS / glibc version, and
the smallest program or request that reproduces the problem.

You can expect an acknowledgement within 7 days and a fix or a mitigation plan within 30 days for
confirmed issues. Fixes are announced in `CHANGELOG.md` and in a GitHub security advisory; please
keep the details private until the fix is released.

## Security model (what Vortex does and does not protect)

- `libvortex.so` runs **inside** the profiled process (via `LD_PRELOAD`) with that process's
  privileges. Only profile programs you would run anyway: Vortex is a debugging tool, not a sandbox.
- Reports (`vortex_report*.json`, `.sarif`) contain call stacks, source paths and function names of
  the profiled program. Treat them like a core dump: do not publish them for proprietary code.
- The dashboard server (`vortex_server`) listens on **127.0.0.1 only**, rejects requests whose
  `Host` header is not `localhost`/`127.0.0.1`/`[::1]` (DNS-rebinding protection), sends no CORS
  headers and serves only the dashboard and `vortex_report*`/`test_report*` files from the current
  directory. It has **no authentication**.
- `--bind-all` / `VORTEX_BIND_ALL=1` exposes the dashboard and the reports to the whole network and
  disables the `Host` check. Use it only on a trusted network.
- The live telemetry channel is a UDP socket on `127.0.0.1` (default port 8001). Any local user can
  send packets to it and alter the live chart of a running dashboard; it cannot reach files or the
  final report. On shared multi-user machines, pick a private port with `--udp-port`.
