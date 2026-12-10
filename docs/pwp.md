# PWP, the Periscope Wire Protocol — version 1

PWP connects `periscoped` (on the QNX target) to a client such as the Periscope GUI or `pwpdump`. It runs over one TCP connection, default port **7770**. The C definitions are in [`include/pwp/pwp.h`](../include/pwp/pwp.h); this document is the normative description.

All integers are **little-endian**. Strings are UTF-8 without a terminating NUL.

## Framing

Every frame is an 8-byte header followed by `length` bytes of payload.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 2 | magic, the bytes `P` `W` |
| 2 | 1 | protocol version, `1` |
| 3 | 1 | frame type |
| 4 | 4 | payload length (at most 16 MiB) |

A reader that sees a bad magic closes the connection. A reader **skips frame types it does not know**, using the length.

| Type | Value | Direction | Payload |
| --- | --- | --- | --- |
| HELLO | 1 | both | JSON object |
| COMMAND | 2 | client → daemon | JSON object |
| REPLY | 3 | daemon → client | JSON object |
| STRINGS | 4 | daemon → client | binary, see below |
| EVENTS | 5 | daemon → client | binary, see below |
| STATUS | 6 | daemon → client | JSON object |

## Connection sequence

1. The client connects and may send a HELLO (`{"proto":1,"client":"name"}`); the daemon ignores its content.
2. The daemon sends HELLO: `{"proto":1,"daemon":"periscoped 0.1.0","os":"QNX","arch":"x86_64","node":"...","pid":123}`.
3. The daemon sends one STRINGS frame with every string it has interned so far, then any EVENTS frames it **spooled** while no client was connected, then a STATUS frame.
4. From then on it streams STRINGS (new strings only), EVENTS and, once per second, STATUS. A string is always sent before the first event that references it.

The daemon serves one client at a time; a new connection replaces the old one.

## Commands and replies

A COMMAND is a flat JSON object with a numeric `id` and a `cmd`. The REPLY echoes `id` and has `"ok":true` or `"ok":false,"error":"..."`.

| `cmd` | Arguments | Reply extras |
| --- | --- | --- |
| `watch` | `match`: `"name"` or `"pid"`; `value`: process name (string) or PID (number); optional `failures_only` (bool), `ring_kb` (number) | — |
| `unwatch` | `match`, `value` as above | — |
| `unwatch_all` | — | — |
| `list_watches` | — | `watches`: `[{"match","value","failures_only","ring_kb"}]` |
| `list_processes` | — | `processes`: `[{"pid","name","ppid","lens","registered","watched"}]` |
| `ping` | — | — |

`ppid` is the parent PID (0 if unknown). `lens` is `true` when `libperiscope.so` is mapped into the process, `false` when it is not, and `null` when the daemon may not read the process's mappings. On QNX both come from `/proc/<pid>/ctl` (`DCMD_PROC_INFO`, `DCMD_PROC_MAPINFO`, `DCMD_PROC_MAPDEBUG`). `registered` means the process has a ring (it is or was watched with the lens loaded). A name watch matches the executable's base name exactly and also applies to processes that start later.

## STRINGS payload

| Size | Field |
| --- | --- |
| 4 | count |
| then `count` times: | |
| 4 | id (≥ 1) |
| 2 | length in bytes |
| length | bytes |

Ids are stable for the life of the daemon. Id 0 means "no string".

## EVENTS payload

| Size | Field |
| --- | --- |
| 4 | count |
| 2 | record size in bytes (52 in version 2, 48 in version 1) |
| 2 | record version (2) |
| count × record size | records |

Readers use the record size to step, and ignore bytes beyond the fields they know, so later versions can append fields.

### Event record, version 2 (52 bytes)

Version 1 is the first 48 bytes; version 2 appends `ppid`.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 8 | time, nanoseconds since the Unix epoch (target clock) |
| 8 | 4 | pid |
| 12 | 4 | tid |
| 16 | 2 | event type: 1 = open |
| 18 | 2 | call: 1 open, 2 openat, 3 creat, 4 fopen, 5 freopen, 6 opendir, 7 sopen, 8 open_ext (7 and 8 are QNX-only); clients show unknown values as numbers |
| 20 | 4 | result: file descriptor; 0 for a successful fopen/freopen/opendir; −1 on failure |
| 24 | 4 | errno on failure, else 0 (numbering of the target OS) |
| 28 | 4 | flags, portable `PWP_O_*` bits (below) |
| 32 | 4 | mode bits used when creating |
| 36 | 4 | path string id |
| 40 | 4 | process name string id |
| 44 | 4 | errno name string id (`"EACCES"`), 0 if unknown |
| 48 | 4 | parent PID when the process last exec'd, 0 if unknown (version 2) |

Because errno values differ between operating systems, clients should show the errno **name** and keep the number as a detail.

### Portable open flags

| Bits | Meaning |
| --- | --- |
| `0x0003` mask | access mode: 0 read-only, 1 write-only, 2 read-write |
| `0x0100` | O_CREAT |
| `0x0200` | O_EXCL |
| `0x0400` | O_TRUNC |
| `0x0800` | O_APPEND |
| `0x1000` | O_NONBLOCK |
| `0x2000` | O_DIRECTORY |
| `0x4000` | O_CLOEXEC |
| `0x8000` | O_NOFOLLOW |
| `0x10000` | O_SYNC |

For `fopen`-style calls the mode string is mapped to the equivalent flags (`"w"` → write-only, create, truncate).

## STATUS payload

```json
{"events_total":1234,"spool_dropped":0,
 "rings":[{"pid":4100,"name":"myservice","dropped":0,"written":812,"fill":3}]}
```

`dropped` counts events a process could not record because its ring was full; `fill` is the ring's current use in percent. A client should make non-zero drop counts visible.

## Capture files

A capture (`.pscap`) is the 8 bytes `P S C A P 1 \n \0`, then HELLO, STRINGS and EVENTS frames exactly as on the wire. A HELLO starts a new string-id stream, so one file can hold sessions from several daemons. The GUI saves and opens captures; `periscoped -f` writes its spool in this format and `pwpdump -r` prints one.

## Security

PWP has no authentication or encryption. Use it on lab networks and QEMU only; bind the daemon to a specific address with `periscoped -a`.
