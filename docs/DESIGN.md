# Periscope design (as built)

This is the design as implemented in this repository. The original design draft is the Claude Doc "Periscope — Live Call Inspector for QNX (Design Draft)" (https://claude.ai/artifact/1k5azWkSG5xbCBggnREBvF). Where the two differ, **this file wins**; the differences are listed at the end.

## Goal

Inspect the file opens of a live QNX 8 system from a desktop GUI, at near-zero cost when nobody is watching. The first use case is secpol denials: a process fails on a file and nothing says which file.

## Parts

```
QNX target                                                     developer PC

process + lens ──record──► /periscope/ring.<pid> ──drain──┐
process + lens ──record──► /periscope/ring.<pid> ──drain──┤
      ▲                                                   ▼
      └──read── /periscope/ctl ◄──watch table──── periscoped ◄──PWP, TCP 7770──► Periscope GUI
                /periscope/reg ◄──claim a slot                                    or pwpdump
```

| Part | Source | What it does |
| --- | --- | --- |
| Lens, `libperiscope.so` | `src/lens/lens.c` | Preloaded into processes; wraps `open`, `openat`, `creat`, `fopen`, `freopen`, `opendir`, plus `sopen` and `open_ext` on QNX and `open64`, `openat64`, `fopen64` on Linux |
| Daemon, `periscoped` | `src/daemon/` | Owns the control block and registration table, drains rings, serves PWP |
| Ring buffer | `src/common/ring.c` | Lock-free, many writers and one reader, in shared memory |
| Layout | `include/periscope/layout.h` | Shared-memory structures used by lens and daemon |
| Protocol | `include/pwp/pwp.h`, `docs/pwp.md` | The wire format |
| `pwpdump` | `tools/pwpdump.c` | Command-line client, strace-style output |

## Shared memory

| Object | Writer | Readers | Contents |
| --- | --- | --- | --- |
| `/periscope/ctl` | daemon | every lens (read-only) | magic, layout version, generation, daemon PID, default ring size, 64 watch entries |
| `/periscope/reg` | each lens (one slot) | daemon | 1024 PID slots, claimed with compare-and-swap |
| `/periscope/ring.<pid>` | that process's threads | daemon | ring header + data area |

On QNX these appear under `/dev/shmem/periscope/`; procnto creates the directory when the first object is made. glibc's `shm_open` rejects names with an inner `/`, so on Linux the names are flat (`/periscope.ctl`, `/periscope.reg`, `/periscope.ring.<pid>`) and appear in `/dev/shm`. `layout.h` picks the names.

**Stale rings**: the daemon releases a ring when its process exits. A process that outlives the daemon keeps its ring (its lens reuses it on re-attach), so on start and on exit the daemon also removes every ring whose process is gone.

**Watch table updates** work like a seqlock: the daemon makes `generation` odd, edits, then makes it even. A lens copies the table only while `generation` is even and unchanged across the copy.

**Daemon restarts**: on exit, and on start for any block left by a crashed daemon, the daemon sets `generation` to `PSC_GEN_DEAD`. Lenses see the change, go dormant and re-attach to the new block within seconds. Lenses never unmap a control block (another thread may be reading it), so a restart leaks two small mappings per process.

## Lens states

| State | Cost per intercepted call | Leaves when |
| --- | --- | --- |
| Dormant (no daemon) | one counter increment; every 64 calls, if 2 s passed, one attach attempt | the attach succeeds |
| Attached, not watched | one atomic load and compare of `generation` | `generation` moves |
| Watched | the real call, a `ClockCycles()` timestamp (monotonic ns on Linux), one ring record | `generation` moves |

Measured with `tools/vm/vm.sh bench` (the fastest of 5 rounds of 100 000 failing opens, ns per call):

| | x86_64 (KVM) | aarch64 (emulated) |
| --- | --- | --- |
| No lens | 16 600 to 16 800 | 77 900 |
| Lens, no daemon | 16 700 to 16 800 | 78 000 |
| Lens, not watched | 16 600 to 16 800 | 80 000 |
| Lens, watched (one event per call) | 16 700 | 81 100 |

On x86_64 the lens is lost in the noise of the message to the process manager. Emulation inflates the lens's own instructions more than the kernel's work, so the aarch64 figures are an upper bound.

Rules: libc only, no malloc on the hot path, never block (a full ring drops the event and counts it), a thread-local guard stops recursion (so `fopen` calling `open` inside libc is reported once, as `fopen`), and any setup error leaves the process as if the lens were not loaded. The daemon process itself is never traced.

**fork()**: a `pthread_atfork` child handler drops the inherited ring mapping; the child gets its own ring when it first opens something.

**exec()**: the new image reuses the existing ring of its PID rather than recreating it, so the daemon's mapping stays valid.

## Ring buffer

Records are variable length, 8-byte aligned, never split across the end (a writer that would wrap first writes a PAD record). A writer reserves space with a compare-and-swap on `reserve`, fills the record, then sets the COMMIT bit in its header with release ordering. The single reader stops at the first uncommitted record, zeroes every byte it consumes, then advances `read`, so stale bytes can never look committed.

Tested in `tests/test_ring.c`: wrap-around with PAD records, drops when full, and six threads writing 1.2 million records while the reader checks per-writer order and checksums (also clean under ThreadSanitizer on Linux). `vm.sh test` runs it on QNX x86_64 and aarch64le as well; it passed 20 runs in a row on each. QEMU emulates aarch64 on an x86 host, whose memory ordering is stronger, so a run on real ARM hardware is still the stronger check.

## Daemon loop

`poll()` with a 5 ms timeout, single-threaded:

1. Accept a client (a new one replaces the old) and read commands.
2. Drain every registered ring, turning records into PWP events: wall-clock time, interned path, process name and errno name. Lens timestamps are raw `ClockCycles()` values (on QNX about half the cost of `clock_gettime`: 13 vs 27 ns on x86_64); the daemon converts them with `cycles_per_sec` from the system page and one (cycles, wall clock) pair read at start-up. On Linux the raw clock is `CLOCK_MONOTONIC` in ns.
3. Once a second: release slots and rings of exited processes, send STATUS.
4. Without a client, encoded events go to the spool (8 MB by default, `-s`): in memory, or with `-f file` in a file. It is sent when a client connects, right after HELLO and the string table, and then emptied.

The spool file is a capture (`PWP_CAPTURE_MAGIC`, a HELLO, then STRINGS before the EVENTS that use them), so it can be read without the daemon: `pwpdump -r`, or the GUI's Open. A frame that would pass the size limit, or fails to write, is dropped whole (counted in STATUS `spool_dropped`) and the file is cut back, so it never holds half a frame. At start-up an existing file is renamed to `file.1`: the trace of a boot that never saw a client survives the next one.

`periscoped -w name` (or `-W name` for failures only) creates watches at startup, so early-boot processes are traced before any GUI connects.

**Starting at boot**: with `-b` the daemon forks only after the shared memory and the startup watches are in place; the parent exits once the child has written its PID into the control block, so a boot script's next command already runs with the daemon in place. The two synchronise with signals, not a pipe: at the top of the IFS script QNX has no pipe manager yet. If the network stack is not running, the daemon traces and spools anyway and retries `listen` every second.

`list_processes` reads each process's `/proc/<pid>/ctl` on QNX: `DCMD_PROC_INFO` for the parent PID, `DCMD_PROC_MAPINFO` then `DCMD_PROC_MAPDEBUG` on each ELF object to tell whether `libperiscope.so` is mapped (on Linux, `/proc/<pid>/stat` and `/proc/<pid>/maps`).

## Differences from the design draft

| Draft | As built | Why |
| --- | --- | --- |
| Spool in a local file | In memory by default; in a file with `-f`, bounded by `-s` | A default path may not exist on every image |
| Daemon adds parent PIDs to events from `/proc` | The lens writes `getppid()` into its ring header at each exec; the daemon sends it in every event (record version 2) | Same value without a `/proc` lookup per process; `list_processes` does use `/proc` |
| Commands `set_filter`, `fetch_spool` | `watch` takes `failures_only`; the spool is sent automatically on connect | Fewer commands |
| Event record: path id only | Also process-name id and errno-name id | Clients need no per-OS errno tables |
| Raw `O_*` flags | Portable `PWP_O_*` flags | QNX and Linux use different values |

## Which opens the lens sees (QNX)

Checked on QNX 8 (x86_64 and aarch64le) by disassembling `libc.so.6` and confirmed by `tests/e2e.sh` on QEMU:

- Inside libc, every function that opens a file calls `open`, `fopen` or `opendir` **through the PLT**, so the preloaded wrappers see them: `getpwnam`/`getgrnam` (`fopen`), `mkstemp`, `tzset`, `openlog`, `daemon`, `getutent` (`open`), `scandir`, `glob` (`opendir`).
- `fopen` itself goes `fopen → _fsopen → sopen → _vopen → _open_ext → _connect_ctrl`, not through `open`. A program calling `sopen` or `open_ext` directly would bypass the `open` wrapper, so the lens wraps both (call ids 7 and 8). Inside a wrapped `fopen`, the guard hides the nested `sopen`, so each open is reported once.
- Wrapping libc's lower-level `_connect_ctrl` is therefore not needed. It has no public prototype in SDP 8, and its other callers are not file opens: `stat`, `access`, `unlink`, `rename`, `chdir`, `shm_open`.
- Not seen: shared libraries loaded by the runtime linker, IPC objects opened through `_connect` (`shm_open`, `mq_open`, `sem_open`, `name_open`), and code that sends `_IO_CONNECT` itself.

On Linux, glibc's `fopen` opens files internally without the exported `open`; the lens reports it as `fopen` anyway, but opens inside other glibc functions (`getpwnam`, `mkstemp`) are not seen.

## Decided

**Ring discovery** uses the registration table. **Dormant re-check**: every 64 calls, at most once per 2 s.
