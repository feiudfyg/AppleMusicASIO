# AppleMusicASIO Remediation Transactions

Baseline: `bfb8611` (0.7.0)
Source review: `CODE_REVIEW.md`

Status legend: `PENDING`, `ACTIVE`, `DONE`, `BLOCKED`.

Rules:
- One transaction per independently verifiable change set.
- Do not mix behavior changes with repository hygiene.
- Every transaction ends with a clean build (`build.ps1`) and a review of the
  affected paths.
- Do not package or install a build unless explicitly requested.

| ID | Priority | Review IDs | Transaction | Primary files | Depends on | Status |
|----|----------|------------|-------------|---------------|------------|--------|
| T01 | P0 | C1 | Serialize ASIO consumer publication and callback reads with an exclusive/shared handshake; make detach wait for in-flight callbacks. | `src/asio_host.c`, `src/asio_host.h` | - | DONE |
| T02 | P0 | C2 | Add a feeder-exit handshake to WASAPI; never release or free a sink while its feeder can still run. | `src/sink_wasapi.c`, `src/sink.h`, `src/stream.c` | - | DONE |
| T03 | P0 | C1 | Make sink start/close transactional in `Stream`; hold the stream lock or a sink reference across `Start`. | `src/stream.c`, `src/sink.h` | T01, T02 | DONE |
| T04 | P0 | H2 | Remove real-time logging and per-buffer exclusive converter locks; cache converter format and rate-limit diagnostics. | `src/app_hooks.c`, `src/hooks.c`, `src/stream.c` | - | DONE |
| T05 | P0 | H3, H4 | Make capture initialization/switch transactional; fall back to a working fake/normal stream on sink failure. | `src/hooks.c`, `src/stream.c` | T02, T03 | DONE |
| T06 | P0 | H5 | Rebase the capture clock at the first app render and on resume; remove pre-render sink progress from the virtual clock. | `src/stream.c`, `src/sink_wasapi.c`, `src/asio_host.c` | T05 | DONE |
| T07 | P0 | H6 | Replace the 8M-frame capture ring and staging allocation with bounded latency/memory sizes. | `src/stream.c` | T05 | DONE |
| T08 | P0 | C3, H7, H13 | Harden installer traversal (no reparse points, depth cap, checked copy), recover stale System32 links by hash, and reject over-the-shoulder elevation. | `src/setup_common.c`, `src/verifier_install.c`, `src/setup.c` | - | DONE |
| T09 | P0 | H1, M7 | Remove the diagnostic persistence DLL from the shipped product; keep only the installer junction fix. | `build.ps1`, `release.ps1`, `src/setup.c`, `src/setup_common.c`, `src/bridge.c`, `README.md` | - | DONE |
| T10 | P0 | H8 | Define and implement mode/device precedence consistently at load and reload; make `monitor`/`off` authoritative. | `src/config.c`, `src/config.h` | - | DONE |
| T11 | P0 | H9 | Negotiate WASAPI exclusive against the selected endpoint's mix format and candidate matrix; do not silently use another endpoint. | `src/sink_wasapi.c`, `src/hooks.c` | T02 | DONE |
| T12 | P1 | H10, H11, M3 | Make ASIO release idle buffers/drivers, handle driver rate/reset notifications, add a host message pump, and hide unusable drivers in setup. | `src/asio_host.c`, `src/sink_asio.c`, `src/bridge.c`, `src/setup.c` | T01 | DONE |
| T13 | P1 | H12 | Fix capture-rate selection, stale qlac state, tolerance, format validation, and planar buffer bounds. | `src/app_hooks.c`, `src/hooks.c` | T05, T06 | DONE |
| T14 | P1 | M1, M2 | Gate ASIO callbacks on `Stop`; clear capture rings; add `IAudioClock2` (or document the supported service set). | `src/hooks.c`, `src/stream.c`, `src/stream.h` | T01, T03 | DONE |
| T15 | P1 | M4 | Stage/verify installer files and cross-check the shim's embedded bridge hash during release. | `src/setup_common.c`, `src/verifier_install.c`, `release.ps1` | T08 | DONE |
| T16 | P1 | M5 | Remove or implement no-op configuration (`StrictBitPerfect`, `device_poll_ms`, prewarm-only ASIO options) and document the contract. | `src/config.c`, `src/config.h`, `src/sink_asio.c`, `README.md` | T12 | DONE |
| T17 | P1 | M6 | Cap/rotate logs, write UTF-8, fail closed on path resolution, and reduce release log level. | `src/log.c`, `src/log.h`, `src/config.c`, `README.md` | T04 | DONE |
| T18 | P1 | M8 | Add a small Apple build/package compatibility gate and a single explicit unsupported-build warning. | `src/app_hooks.c`, `src/verifier_shim.c`, `src/bridge.c` | - | DONE |
| T19 | P2 | C3 remainder | Split elevated machine setup from per-user settings if the shell-token check is insufficient. | `src/setup.c`, `src/setup_common.c` | T08 | DONE |
| T20 | P2 | L1 | Remove dead code, legacy injectors/COM forwarders, tracked release binaries and duplicate GUID definitions. | `src/`, `tools/`, `release/`, `.gitignore` | - | DONE |
| T21 | P2 | L2 | Add `/W4 /WX` and static analysis, then fix warnings; add a minimal test target for format/ring/config. | `build.ps1`, `tests/` | T01-T18 | DONE |
| T22 | P2 | L3 | Make the installer DPI/resize-aware and move device probing off the UI thread. | `src/setup.c` | - | DONE |
| T23 | P2 | docs | Reconcile README with actual modes/device precedence, ASIO hold behavior, INI ACL, WASAPI format limits, and package/version constraints. | `README.md` | T09-T18 | DONE |

## Verification log

| Date | Transaction | Build | Result / notes |
|------|-------------|-------|----------------|
| 2026-11-17 | T01 | `build.ps1` remediation1 | Consumer lock/handshake, WASAPI feeder handshake, capture transaction/clock/memory, installer traversal, prefs removal, config precedence, WASAPI negotiation, logging and release hash check compile cleanly. |
| 2026-11-17 | T02-T11, T17 | `build.ps1` remediation1 | Build succeeded: `bin/x64/Release/remediation1`; static runtime/ASCII checks passed. Runtime hardware testing pending. |
| 2026-11-17 | T01, T12-T16, T19 | `build.ps1` remediation4 | `/W4` first-party compile clean; ASIO message-only window, IAudioClock2, release hash cross-check and package hash validation compile. `release.ps1` hash check passed for a verification build. |
| 2026-11-17 | T18, T21 | `build.ps1` remediation5 | Added export-set compatibility gate, ASIO message pump/setup probe, and `AMUnitTests.exe`; unit tests passed. |
| 2026-11-17 | T12, T13, T15, T21 | `build.ps1` remediation6-8 | ASIO idle/rate/reset handling, capture validation, release hash cross-check, and `/W4` build verified. |
| 2026-11-17 | T08, T14, 8.x | `build.ps1` remediation9 | Capture stop/ring ordering, `IAudioClock2`, format/volume contracts, installer state reporting, and unit tests verified at commit `889ad68`. |
| 2026-11-19 | T22 | `build.ps1` remediation10 | Per-monitor DPI layout and background device enumeration verified at commit `800881f`. |
| 2026-11-19 | T20 | `build.ps1` cleanup1-3 | Legacy injection paths, tracked release binaries and dead ASIO/capture branches removed; GUID definitions now use `DEFINE_GUID`; commit `e0408eb`. |
| 2026-11-19 | T21 | `build.ps1` warnings8, `-Analyze` analyze13 | First-party `/W4 /WX` clean, Microsoft static analysis clean, unit tests pass, CI workflow added; commit `6c4f2c5`. Runtime hardware testing remains pending. |
