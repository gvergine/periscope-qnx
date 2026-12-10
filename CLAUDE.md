# periscope-qnx

Target side of Periscope: a preload library (the lens), a daemon and a command-line client for QNX 8, in C11. The desktop GUI lives in the separate `periscope-gui` repo.

Read `docs/DESIGN.md` first; `docs/pwp.md` is the wire protocol. The original design draft is linked from DESIGN.md.

## Build and test

- Host (Linux): `cmake --preset host && cmake --build build/host && ctest --preset host`. Always run this after a change; the end-to-end test starts the daemon, preloads the lens into `tests/opener` and checks `pwpdump` output.
- QNX: `source <sdp>/qnxsdp-env.sh`, then `cmake --preset qnx-x86_64` or `qnx-aarch64le`. QNX builds cannot run in GitHub's hosted CI (licensed SDP).
- QNX on QEMU: `tools/vm/vm.sh create` once (mkqnximage image in `build/vm-x86_64`), then `vm.sh start` and `vm.sh test` after each QNX build; it pushes the binaries and runs `tests/e2e.sh` on the target. `-a aarch64le` for the ARM VM (emulated, slower). `vm.sh ssh <cmd>` runs commands as root; `vm.sh console <cmd>` types on the serial console when ssh is down (output lands in `build/vm-*/output/qemu.out`).
- Secpol: `vm.sh -V secpol create` builds a second image with `secpolgenerate` running (`--secpol=open`, ports 2224/7772). Run the daemon with `on -T periscoped_t`, exercise it, read `/dev/secpolgenerate/policy`. To verify the snippet, merge it into that generated policy in place of the generated `periscoped_t` rules and recreate with `--secpol=develop --policy=<file>` (enforcing, denials in `/dev/secpolgenerate/errors`).
- Images use secure procfs (mkqnximage's default): a non-root process cannot read even its own `/proc/<pid>` files. Do not rely on `/proc/self` in the lens; e2e.sh traces a uid-100 process on QNX to catch this.
- `tests/e2e.sh` runs under QNX's ksh as well as Linux sh: keep it POSIX (e.g. `${1+"$@"}`, not `"$@"`, under `set -u`).

## Rules

- The lens runs inside every process: libc only, no malloc on the hot path, never block, never call a wrapped function from inside the lens (use `t_in_lens`), and fall back to doing nothing on any error. A crash in the lens breaks boot.
- Keep QNX and Linux behaviour in one code path; isolate differences with `#ifdef __QNXNTO__` / `__linux__`.
- `include/periscope/layout.h` is shared between lens and daemon: bump `PSC_LAYOUT_VERSION` on any layout change.
- `include/pwp/pwp.h` is shared with the GUI (vendored there): keep it header-only, C and C++ compatible, and update `docs/pwp.md` with every protocol change. Never reorder existing fields; append and bump the record version.
- Licence headers: Apache-2.0, SPDX line at the top of each source file.

## Next steps (agreed 2026-12-09, for the first session with the QNX SDP)

The first version was written without the SDP, so some choices were made to keep the code testable on Linux. With the SDP available, implement the original requirements on QNX. Keep the Linux path only where it still helps CI.

1. ~~**`use` messages**: embed usage text in `periscoped`, `pwpdump` and `libperiscope.so` with `usemsg`, so `use periscoped` works on the target.~~ Done 2026-12-10: `#ifdef __USAGE` blocks in each source, embedded by a CMake post-build step on QNX. Keep them in sync with the `usage()` functions.
2. ~~**Timestamps from `ClockCycles()`** in the lens (cheaper than `clock_gettime`), converted by the daemon using the cycles-per-second from the system page.~~ Done 2026-12-10 (`clockconv` in `util.c`).
3. ~~**Catch every open**: run the spike from the README. If libc paths bypass the public wrappers, also wrap libc's lower-level connect function.~~ Done 2026-12-10: libc's internal opens go through the PLT; added `sopen` and `open_ext` wrappers instead (DESIGN.md, "Which opens the lens sees").
4. ~~**Spool to a bounded file** for early boot, as in the design, instead of memory only.~~ Done 2026-12-10: `periscoped -f file`, in the capture format; `pwpdump -r` reads it.
5. ~~**Parent PIDs and "lens loaded"** from QNX `/proc` (`DCMD_PROC_INFO`, `DCMD_PROC_MAPDEBUG`) in `list_processes` and the events.~~ Done 2026-12-10: `ppid` and `lens` in `list_processes`; `ppid` in event record v2 (from the ring header).
6. ~~**Shared-memory location**: check whether `/dev/shmem/periscope/` subdirectories work with `shm_open` on QNX 8; if so, follow the design.~~ Done 2026-12-10: they work; Linux keeps flat names.
7. ~~**Secpol snippet**: verify `secpol/periscoped.policy` with `secpolgenerate` on a real image.~~ Done 2026-12-10: regenerated and verified in restricted mode (see below).
8. ~~**Build on QNX** for x86_64 and aarch64le, test on QEMU, and fix whatever the first build finds.~~ Done 2026-12-10: both build cleanly and pass `tests/e2e.sh` on QEMU.
9. Update `docs/DESIGN.md` ("Differences from the design draft") as each item lands.
