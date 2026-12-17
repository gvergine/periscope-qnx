#!/bin/sh
# End-to-end test on a POSIX host: periscoped + LD_PRELOAD lens + pwpdump.
#
#   tests/e2e.sh <build-dir>
#
# Copyright 2026 Giovanni Vergine
# SPDX-License-Identifier: Apache-2.0
set -u

B=${1:?usage: e2e.sh <build-dir>}
LENS=$B/libperiscope.so
PORT=$((17000 + $$ % 1000))
T=$(mktemp -d)
DPID=
NSTART=0
fail=0

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null && wait "$DPID" 2>/dev/null
    rm -rf "$T"
}
trap cleanup EXIT

start_daemon() {
    NSTART=$((NSTART + 1))
    LOG=$T/daemon.$NSTART.log
    "$B/periscoped" -v -a 127.0.0.1 -p "$PORT" ${1+"$@"} 2>"$LOG" &
    DPID=$!
    # Wait until it listens: a fixed delay is too short on emulated targets.
    i=0
    until grep -q "listening on" "$LOG"; do
        i=$((i + 1))
        [ $i -gt 100 ] && { echo "  FAIL daemon did not start"; fail=1; break; }
        sleep 0.1
    done
}

stop_daemon() {
    kill "$DPID" 2>/dev/null
    wait "$DPID" 2>/dev/null
    DPID=
}

expect() { # file pattern description
    if grep -q -- "$2" "$1"; then
        echo "  ok   $3"
    else
        echo "  FAIL $3 (no line matching: $2)"
        fail=1
    fi
}

expect_not() { # file pattern description
    if grep -q -- "$2" "$1"; then
        echo "  FAIL $3 (unexpected line matching: $2)"
        fail=1
    else
        echo "  ok   $3"
    fi
}

echo "1. watched process, every kind of open"
start_daemon
"$B/pwpdump" -p "$PORT" -w opener -t 5 >"$T/a.out" &
DUMP=$!
sleep 0.5
cp "$B/opener" "$T/other"
LD_PRELOAD=$LENS "$B/opener" "$T" 3 50
LD_PRELOAD=$LENS "$T/other" "$T" 1 0
NONROOT=
if [ "$(uname -s)" = QNX ] && [ "$(id -u)" = 0 ]; then
    # A service that dropped root: it cannot read its own /proc entry under
    # secure procfs, so the lens must find its name another way.
    NONROOT=/tmp/periscope-nonroot.$$
    mkdir -p "$NONROOT" && chmod 777 "$NONROOT"
    LD_PRELOAD=$LENS on -u 100:100 "$B/opener" "$NONROOT" 1 0
fi
sleep 0.5
kill "$DUMP" 2>/dev/null; wait "$DUMP" 2>/dev/null
expect "$T/a.out" 'open("/periscope/does/not/exist", O_RDONLY) = -1 ENOENT' "failed open() with errno name"
expect "$T/a.out" "open(\"$T\", O_WRONLY) = -1 EISDIR" "EISDIR"
expect "$T/a.out" 'periscope-present.txt", O_WRONLY|O_CREAT|O_TRUNC) = [0-9]' "successful open() with flags"
expect "$T/a.out" 'openat("' "openat()"
expect "$T/a.out" 'fopen("/periscope/missing.conf", O_RDONLY) = -1 ENOENT' "failed fopen()"
expect "$T/a.out" "opendir(\"$T\"" "opendir()"
expect "$T/a.out" 'creat("' "creat()"
expect "$T/a.out" '/periscope/from/child' "forked child traced"
expect_not "$T/a.out" '^.* other\[' "unwatched process stays silent"
if [ -n "$NONROOT" ]; then
    expect "$T/a.out" "opener\\[.*open(\"$NONROOT/periscope-present.txt\"" "non-root process traced"
    rm -rf "$NONROOT"
fi
if [ "$(uname -s)" = QNX ]; then
    expect "$T/a.out" 'sopen(".*periscope-creat.txt", O_RDONLY) = [0-9]' "sopen()"
    expect "$T/a.out" 'open_ext("/periscope/ext/missing", O_RDONLY) = -1 ENOENT' "open_ext()"
    expect "$T/a.out" 'opener\[.*fopen("/etc/passwd"' "fopen() inside libc (getpwnam)"
    expect "$T/a.out" 'opener\[.*open(".*periscope-tmp\.' "open() inside libc (mkstemp)"
fi
n=$(grep -c 'opener\[' "$T/a.out")
[ "$n" -ge 24 ] && echo "  ok   $n events" || { echo "  FAIL only $n events"; fail=1; }

echo "2. failures-only watch"
"$B/pwpdump" -p "$PORT" -W opener -t 3 >"$T/b.out" &
DUMP=$!
sleep 0.5
LD_PRELOAD=$LENS "$B/opener" "$T" 2 20
sleep 0.5
kill "$DUMP" 2>/dev/null; wait "$DUMP" 2>/dev/null
expect "$T/b.out" 'ENOENT' "failures reported"
expect_not "$T/b.out" ') = [0-9]' "successes filtered out"
stop_daemon

echo "3. process started before the daemon (dormant lens retries)"
LD_PRELOAD=$LENS "$B/opener" "$T" 400 10 &
APP=$!
sleep 0.5
start_daemon -w opener
"$B/pwpdump" -p "$PORT" -l -t 1 | tr '{' '\n' >"$T/list.out"
"$B/pwpdump" -p "$PORT" -v -t 3 >"$T/c.out"
wait "$APP"
expect "$T/list.out" "\"pid\":$APP,\"name\":\"opener\",\"ppid\":$$,\"lens\":true" "list_processes: parent PID, lens loaded"
expect "$T/list.out" "\"pid\":$DPID,\"name\":\"periscoped\",\"ppid\":$$,\"lens\":false" "list_processes: lens not loaded"
expect "$T/c.out" "opener\\[$APP/.*\\[ppid $$\\]" "parent PID in events"
expect "$T/c.out" 'opener\[' "events after the lens re-attached"
expect "$T/c.out" 'ENOENT' "failures seen after re-attach"

echo "4. events spooled while no client is connected"
LD_PRELOAD=$LENS "$B/opener" "$T" 2 0
sleep 0.3
"$B/pwpdump" -p "$PORT" -t 1 >"$T/d.out"
expect "$T/d.out" 'opener\[' "spooled events delivered on connect"
stop_daemon

echo "5. spool to a file (-f)"
start_daemon -w opener -f "$T/spool.pscap"
LD_PRELOAD=$LENS "$B/opener" "$T" 1 0
sleep 0.3
stop_daemon
"$B/pwpdump" -r "$T/spool.pscap" >"$T/e.out"
expect "$T/e.out" 'opener\[.*fopen("/periscope/missing.conf", O_RDONLY) = -1 ENOENT' "spool file readable without a daemon"
start_daemon -w opener -f "$T/spool.pscap"
LD_PRELOAD=$LENS "$B/opener" "$T" 1 0
sleep 0.3
"$B/pwpdump" -r "$T/spool.pscap.1" >"$T/f.out"
expect "$T/f.out" 'opener\[' "previous spool kept as .1"
"$B/pwpdump" -p "$PORT" -t 1 >"$T/g.out"
expect "$T/g.out" 'opener\[.*ENOENT' "file spool delivered on connect"
"$B/pwpdump" -r "$T/spool.pscap" >"$T/h.out"
expect_not "$T/h.out" 'opener\[' "spool file emptied once delivered"
stop_daemon

echo "6. -b returns once the daemon is ready (boot scripts)"
"$B/periscoped" -b -a 127.0.0.1 -p "$PORT" -w opener 2>"$T/daemon.b.log"
LD_PRELOAD=$LENS "$B/opener" "$T" 1 0   # no delay: must already be traced
"$B/pwpdump" -p "$PORT" -v -t 1 >"$T/i.out" 2>"$T/i.err"
DPID=$(sed -n 's/^hello: .*"pid":\([0-9]*\)}.*/\1/p' "$T/i.err")
expect "$T/i.out" 'opener\[.*ENOENT' "process started right after -b is traced"
[ -n "$DPID" ] && stop_daemon

echo "7. shared memory released when the daemon stops"
if [ "$(uname -s)" = QNX ]; then SHM=/dev/shmem/periscope; P=; else SHM=/dev/shm; P=periscope.; fi
left=$(ls "$SHM" 2>/dev/null | grep -E "^${P}(ctl|reg|ring\.)" | tr '\n' ' ')
[ -z "$left" ] && echo "  ok   nothing left in $SHM" || { echo "  FAIL left in $SHM: $left"; fail=1; }

if [ "$fail" -ne 0 ]; then
    echo "daemon logs:"; cat "$T"/daemon.*.log
    echo "e2e: FAILED"
    exit 1
fi
echo "e2e: ok"
