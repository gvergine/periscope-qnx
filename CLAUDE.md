# periscope-qnx

Target side of Periscope: a preload library (the lens), a daemon and a command-line client for QNX 8, in C11. The desktop GUI lives in the separate `periscope-gui` repo.

Read `docs/DESIGN.md` first; `docs/pwp.md` is the wire protocol. The original design draft is linked from DESIGN.md.

## Build and test

- Host (Linux): `cmake --preset host && cmake --build build/host && ctest --preset host`. Always run this after a change; the end-to-end test starts the daemon, preloads the lens into `tests/opener` and checks `pwpdump` output.
- QNX: `source <sdp>/qnxsdp-env.sh`, then `cmake --preset qnx-x86_64` or `qnx-aarch64le`. QNX builds cannot run in GitHub's hosted CI (licensed SDP).
- Before a merge: `tools/check-all.sh` (SDP sourced) runs everything locally in under two minutes: host ctest, both QNX builds, unit tests and e2e.sh on both VMs, and the boot test (`vm.sh -V boot test`: lens and daemon in the IFS, every service preloaded) on both. QNX cannot run in hosted CI, so this is the gate; GitHub CI covers the host only.
- `vm.sh bench` measures what the lens costs per `open()`. Its results are not published.
- QNX on QEMU: `tools/vm/vm.sh create` once (mkqnximage image in `build/vm-x86_64`), then `vm.sh start` and `vm.sh test` after each QNX build; it pushes the binaries and runs `tests/e2e.sh` on the target. `-a aarch64le` for the ARM VM (emulated, slower). `vm.sh ssh <cmd>` runs commands as root; `vm.sh console <cmd>` types on the serial console when ssh is down (output lands in `build/vm-*/output/qemu.out`).
- Secpol: `vm.sh -V secpol create` builds a second image with `secpolgenerate` running (`--secpol=open`, ports 2224/7772). Run the daemon with `on -T periscoped_t`, exercise it, read `/dev/secpolgenerate/policy`. To verify the snippet, merge it into that generated policy in place of the generated `periscoped_t` rules and recreate with `--secpol=develop --policy=<file>` (enforcing, denials in `/dev/secpolgenerate/errors`).
- Images use secure procfs (mkqnximage's default): a non-root process cannot read even its own `/proc/<pid>` files. Do not rely on `/proc/self` in the lens; e2e.sh traces a uid-100 process on QNX to catch this.
- `tests/e2e.sh` runs under QNX's ksh as well as Linux sh: keep it POSIX (e.g. `${1+"$@"}`, not `"$@"`, under `set -u`).

## Rules

- The lens runs inside every process: libc only, no malloc on the hot path, never block, never call a wrapped function from inside the lens (use `t_in_lens`), and fall back to doing nothing on any error. A crash in the lens breaks boot.
- Keep QNX and Linux behaviour in one code path; isolate differences with `#ifdef __QNXNTO__` / `__linux__`.
- `include/periscope/layout.h` is shared between lens and daemon: bump `PSC_LAYOUT_VERSION` on any layout change.
- `include/pwp/pwp.h` is shared with the GUI, which uses this repo as a git submodule pinned to a release tag: keep it header-only, C and C++ compatible, and update `docs/pwp.md` with every protocol change. Never reorder existing fields; append and bump the record version.
- Releases: bump the version in `CMakeLists.txt` and `PERISCOPED_VERSION`, run `tools/check-all.sh`, tag `vX.Y.Z` on `master` and publish a GitHub release (source only: building needs an SDP licence). A protocol change then reaches the GUI by moving its `third_party/periscope-qnx` submodule to the new tag.
- Licence headers: Apache-2.0, SPDX line at the top of each source file.

## Status

The first version was written without the SDP. On 2026-12-10, with the SDP, every compromise that was made for that reason was replaced by the original design or by a measured decision: `usemsg` usage messages, `ClockCycles()` timestamps, `sopen`/`open_ext` wrappers (libc's own opens already go through the PLT), a file spool in the capture format, parent PIDs and "lens loaded" from `/proc`, shared memory under `/dev/shmem/periscope/`, and a secpol snippet verified in restricted mode. The rows left in `docs/DESIGN.md` ("Differences from the design draft") are deliberate; keep that table current when the design changes.
