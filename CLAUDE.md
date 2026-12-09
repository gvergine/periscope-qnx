# periscope-qnx

Target side of Periscope: a preload library (the lens), a daemon and a command-line client for QNX 8, in C11. The desktop GUI lives in the separate `periscope-gui` repo.

Read `docs/DESIGN.md` first; `docs/pwp.md` is the wire protocol. The original design draft is linked from DESIGN.md.

## Build and test

- Host (Linux): `cmake --preset host && cmake --build build/host && ctest --preset host`. Always run this after a change; the end-to-end test starts the daemon, preloads the lens into `tests/opener` and checks `pwpdump` output.
- QNX: `source <sdp>/qnxsdp-env.sh`, then `cmake --preset qnx-x86_64` or `qnx-aarch64le`. QNX builds cannot run in GitHub's hosted CI (licensed SDP).

## Rules

- The lens runs inside every process: libc only, no malloc on the hot path, never block, never call a wrapped function from inside the lens (use `t_in_lens`), and fall back to doing nothing on any error. A crash in the lens breaks boot.
- Keep QNX and Linux behaviour in one code path; isolate differences with `#ifdef __QNXNTO__` / `__linux__`.
- `include/periscope/layout.h` is shared between lens and daemon: bump `PSC_LAYOUT_VERSION` on any layout change.
- `include/pwp/pwp.h` is shared with the GUI (vendored there): keep it header-only, C and C++ compatible, and update `docs/pwp.md` with every protocol change. Never reorder existing fields; append and bump the record version.
- Licence headers: Apache-2.0, SPDX line at the top of each source file.
