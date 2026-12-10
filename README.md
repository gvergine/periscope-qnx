<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/svg/lockup-on-dark.svg">
    <img src="assets/brand/svg/lockup.svg" alt="Periscope" height="72">
  </picture>
</p>

# periscope-qnx

**See which files your QNX processes open, live, and which opens fail.**

Periscope is a tracer for QNX 8. A small preload library, the *lens*, records every `open`, `openat`, `creat`, `fopen`, `freopen`, `opendir`, `sopen` and `open_ext` of the processes you choose to watch, including the files libc opens on a program's behalf (`getpwnam` reading `/etc/passwd`, `mkstemp`, time zones and so on). A daemon, `periscoped`, streams those events over TCP to the [Periscope GUI](https://github.com/gvergine/periscope-gui) or to the bundled `pwpdump` command-line client.

The first use case is secpol: a service fails with `EACCES` or `EPERM` and nothing tells you which file it tried to open. With Periscope you see the path, the flags, the result and the errno name.

```
$ pwpdump -h 10.0.2.15 -W myservice
12:04:31.204511 myservice[4100/1] open("/etc/myservice.conf", O_RDONLY) = -1 EACCES (13)
12:04:31.204640 myservice[4100/1] fopen("/data/cache/index", O_RDWR|O_CREAT|O_TRUNC) = -1 EPERM (1)
```

Unwatched processes pay almost nothing: one atomic load and compare per call. Nothing is recorded until someone watches. Measured on QEMU (`tools/vm/vm.sh bench`), a failing `open()` costs about 17 µs on x86_64 with or without the lens, watched or not; on emulated aarch64 the lens adds about 3% unwatched and 4% watched.

## Status

Version 0.1, first cut. It builds for QNX 8 x86_64 and aarch64le, and the end-to-end test (daemon, lens and client) passes on both, in QEMU images made with `mkqnximage`. The same test runs on Linux in CI.

## Build

Requirements: QNX SDP 8.0 with its environment sourced, CMake 3.21 or later.

```sh
source ~/qnx800/qnxsdp-env.sh
cmake --preset qnx-x86_64          # or qnx-aarch64le
cmake --build build/qnx-x86_64
cmake --install build/qnx-x86_64   # into install/x86_64
```

This produces:

| File | Install path | Purpose |
| --- | --- | --- |
| `libperiscope.so` | `lib/` | The lens, loaded with `LD_PRELOAD` |
| `periscoped` | `sbin/` | The daemon |
| `pwpdump` | `sbin/` | Command-line client (also builds on Linux and macOS) |

Periscope is distributed as source only. Build it with your own QNX SDP licence.

### Testing on QEMU

`tools/vm/vm.sh` builds a QNX 8 QEMU image with the SDP's `mkqnximage`, boots it with user-mode networking (no root or bridge setup needed) and runs the end-to-end test on it:

```sh
source ~/qnx800/qnxsdp-env.sh
tools/vm/vm.sh create      # once; add -a aarch64le for the ARM image
tools/vm/vm.sh start
tools/vm/vm.sh test        # push binaries, run tests/e2e.sh on the target
tools/vm/vm.sh stop
```

The VM's ssh is forwarded to `127.0.0.1:2222` and PWP to `127.0.0.1:7770`, so the GUI can connect to `127.0.0.1` while `periscoped` runs in the VM.

### Host build and tests (Linux)

Everything except QNX-specific paths also runs on Linux, which is how CI tests it:

```sh
cmake --preset host
cmake --build build/host
ctest --preset host
```

## Use

Start the daemon before the processes you want to trace, then load the lens in one of three ways. All three behave the same; which one to use is your choice.

| Mode | How |
| --- | --- |
| System-wide | In the boot script: start `periscoped -b`, then `export LD_PRELOAD=/lib/libperiscope.so` before the services you care about (see below) |
| One program | `LD_PRELOAD=/lib/libperiscope.so ./myapp` |
| One subtree | Export `LD_PRELOAD` only in the script that launches a group of services |

Then watch from the GUI, or from the command line:

```sh
pwpdump -h <target-ip> -w myservice     # every open of processes named myservice
pwpdump -h <target-ip> -W myservice     # failures only
pwpdump -h <target-ip> -P 4100          # one PID
pwpdump -h <target-ip> -l               # list processes
```

To catch processes that start before any client connects, give the daemon watches up front: `periscoped -W myservice &`. Events are kept in memory (8 MB by default, `-s`) until a client connects. With `-f file` they go to a file instead: a self-contained capture you can read on the target with `pwpdump -r file`, or copy off and open in the GUI, even if no client ever connected. A previous run's file is kept as `file.1`, so a boot trace survives a reboot:

```sh
periscoped -W myservice -f /data/var/periscope/boot.pscap &
...
pwpdump -r /data/var/periscope/boot.pscap
```

### Tracing from boot

To see what services open while the system starts, put `libperiscope.so` and `periscoped` in the IFS and start the daemon at the top of the IFS startup script, before anything else:

```
[+script] startup-script = {
    ...
    periscoped -b -W slogger2 -W devb-eide -W io-sock
    LD_PRELOAD=/proc/boot/libperiscope.so
    /proc/boot/startup.sh
}
```

`-b` makes the daemon go to the background only once it is ready, so every service started after it is traced from its first open. The network stack does not run yet at that point: the daemon keeps tracing into its spool and starts listening as soon as `io-sock` is up. The first client to connect receives the whole boot trace. Setuid programs (such as `ping`) are never traced, because the runtime linker ignores `LD_PRELOAD` for them.

`tools/vm/vm.sh -V boot test` builds a QEMU image set up this way, boots it and checks that every service has the lens and was traced.

A lens loaded before the daemon was running stays dormant and re-attaches on its own: it checks every 64 calls, at most once every 2 seconds.

### Daemon options

```
periscoped [-a addr] [-p port] [-k ring_kb] [-s spool_mb] [-f file] [-w name]... [-W name]... [-b] [-v]
```

### Security policy

If your image uses secpol, run the daemon under its own type (`on -T periscoped_t periscoped`) and add the rules in [`secpol/periscoped.policy`](secpol/periscoped.policy). They were generated with `secpolgenerate` and then verified in restricted mode on a QNX 8 image made by `mkqnximage --secpol`: listing processes, streaming events and the file spool all work with no denials. The type names of other services (`io_sock_t`) are mkqnximage's; adjust them to your policy. The lens needs no rules, and traced services may run as any user and type.


## Limits

- Processes started before `LD_PRELOAD` is exported, statically linked programs and setuid programs (the runtime linker drops `LD_PRELOAD` for them) are not traced.
- Code that sends `_IO_CONNECT` messages itself, bypassing libc, is invisible.
- Shared libraries loaded by the runtime linker (at start-up or by `dlopen`) are not reported.
- Opens of IPC objects (`shm_open`, `mq_open`, `sem_open`, `name_open`) are not reported.
- For debug builds only: the shared memory is world-writable and PWP has no authentication.

## Documentation

- [`docs/DESIGN.md`](docs/DESIGN.md): architecture, shared memory, lens states
- [`docs/pwp.md`](docs/pwp.md): the wire protocol, for writing other clients
- [`include/pwp/pwp.h`](include/pwp/pwp.h): protocol constants and encoders, header-only

## Licence

Apache-2.0. See [LICENSE](LICENSE).
