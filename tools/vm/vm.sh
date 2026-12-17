#!/bin/sh
# QNX 8 QEMU test VM for Periscope, built with mkqnximage from the SDP.
#
#   tools/vm/vm.sh [-a arch] create      build the image (once, or after changes)
#   tools/vm/vm.sh [-a arch] start       boot it headless, wait for startup
#   tools/vm/vm.sh [-a arch] stop
#   tools/vm/vm.sh [-a arch] push        copy build/qnx-<arch> binaries to /data/psc
#   tools/vm/vm.sh [-a arch] test        push, then run the unit tests and
#                                        tests/e2e.sh on the target
#                                        (-V boot: rebuild, boot, check the boot trace;
#                                        needs build/host/pwpdump)
#   tools/vm/vm.sh [-a arch] bench       cost of open() with the lens in each state
#   tools/vm/vm.sh [-a arch] console cmd type a line on the serial console
#   tools/vm/vm.sh [-a arch] ssh [cmd]   run a command (or a shell) as root
#
# arch is x86_64 (default) or aarch64le. The VM uses QEMU user networking:
# host 127.0.0.1:2222 -> guest ssh, 127.0.0.1:7770 -> guest PWP (x86_64);
# aarch64le uses 2223 and 7771. Needs qnxsdp-env.sh sourced for create.
#
# -V selects another image in build/vm-<arch>-<variant>. Options after
# `create` go to mkqnximage.
#   -V secpol  security policies with secpolgenerate running
#              (mkqnximage --secpol=open); ports 2 higher
#   -V boot    the system-wide mode: periscoped and the lens in the IFS,
#              the daemon started first and LD_PRELOAD exported for every
#              service; ports 4 higher. Re-run create after each QNX build.
#
# Copyright 2026 Giovanni Vergine
# SPDX-License-Identifier: Apache-2.0
set -eu

ARCH=x86_64
VARIANT=
while getopts a:V: opt; do
    case $opt in
    a) ARCH=$OPTARG ;;
    V) VARIANT=$OPTARG ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))

TOP=$(cd "$(dirname "$0")/../.." && pwd)
VM=$TOP/build/vm-$ARCH${VARIANT:+-$VARIANT}
case $ARCH in
x86_64)    SSH_PORT=2222; PWP_PORT=7770 ;;
aarch64le) SSH_PORT=2223; PWP_PORT=7771 ;;
*) echo "vm.sh: unknown arch $ARCH" >&2; exit 2 ;;
esac
case $VARIANT in
'') ;;
secpol) SSH_PORT=$((SSH_PORT + 2)); PWP_PORT=$((PWP_PORT + 2)) ;;
boot)   SSH_PORT=$((SSH_PORT + 4)); PWP_PORT=$((PWP_PORT + 4)) ;;
*) echo "vm.sh: unknown variant $VARIANT" >&2; exit 2 ;;
esac

ssh_vm() {
    ssh -q -i "$VM/id_ed25519" -p "$SSH_PORT" -o StrictHostKeyChecking=no \
        -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@127.0.0.1 "$@"
}

running() {
    [ -f "$VM/output/qemu.pid" ] && kill -0 "$(cat "$VM/output/qemu.pid")" 2>/dev/null
}

# The system-wide mode as the README describes it, from the very start of
# the IFS script: every service started by startup.sh runs with the lens.
BOOT_WATCH="slogger2 fsevmgr random devc-pty dumper io-sock dhcpcd sshd"
case $ARCH in
x86_64)    BOOT_WATCH="$BOOT_WATCH pci-server devc-ser8250 devb-eide" ;;
aarch64le) BOOT_WATCH="$BOOT_WATCH devc-serpl011 devb-virtio" ;;
esac
boot_snippets() {
    B=$TOP/build/qnx-$ARCH
    cat >local/snippets/ifs_files.custom <<EOF
# Periscope (vm.sh -V boot)
[perms=0555] libperiscope.so=$B/libperiscope.so
[perms=0555] periscoped=$B/periscoped
[perms=0555] pwpdump=$B/pwpdump
EOF
    {
        echo "# Periscope (vm.sh -V boot): daemon first, then the lens for everything"
        printf '    periscoped -b -v'
        for n in $BOOT_WATCH; do printf ' -w %s' "$n"; done
        echo
        echo '    LD_PRELOAD=/proc/boot/libperiscope.so'
    } >local/snippets/ifs_start.custom
    mkqnximage --noprompt --build >/dev/null
}

create() {
    mkdir -p "$VM"
    [ -f "$VM/id_ed25519" ] || ssh-keygen -q -t ed25519 -N '' -C periscope-vm -f "$VM/id_ed25519"
    cd "$VM"
    mkqnximage --noprompt --force --type=qemu --arch="$ARCH" --hostname=periscope \
        --ssh-ident="$VM/id_ed25519.pub" --data-size=64 "$@" >/dev/null
    # The SDP's OpenSSH needs sshd-auth, which mkqnximage's template does not
    # put in the image: without it sshd starts but cannot serve a connection.
    # Every forwarded connection also comes from the one QEMU NAT address, so
    # per-source penalties are turned off.
    if ! grep -q sshd-auth local/snippets/system_files.custom; then
        echo 'bin/sshd-auth=usr/libexec/sshd-auth' >>local/snippets/system_files.custom
        cat >>local/snippets/post_start.custom <<'EOF'

# Periscope test VM: restart sshd with the sshd-auth path it needs.
slay -f sshd
/system/bin/sshd -f /system/etc/ssh/sshd_config -o SshdAuthPath=/system/bin/sshd-auth -o PerSourcePenalties=no
EOF
        mkqnximage --noprompt --build >/dev/null
    fi
    [ "$VARIANT" = boot ] && boot_snippets
    echo "vm.sh: image ready in $VM"
}

start() {
    running && { echo "vm.sh: already running"; return; }
    cd "$VM"
    rm -f output/qemu.out
    net="user,id=net0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22,hostfwd=tcp:127.0.0.1:$PWP_PORT-:7770"
    # Serial console on a socket (for `console`), also logged to qemu.out.
    rm -f output/console.sock
    common="-m 1G -smp 2 -kernel output/ifs.bin -display none
            -chardev socket,id=con0,path=output/console.sock,server=on,wait=off,logfile=output/qemu.out
            -serial chardev:con0 -pidfile output/qemu.pid -daemonize -netdev $net
            -object rng-random,filename=/dev/urandom,id=rng0"
    if [ "$ARCH" = x86_64 ]; then
        accel="-cpu max"
        [ -w /dev/kvm ] && accel="-enable-kvm -cpu host"
        # shellcheck disable=SC2086
        qemu-system-x86_64 $common $accel \
            -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
            -device virtio-net-pci,netdev=net0 -device virtio-rng-pci,rng=rng0
    else
        # mkqnximage uses virt-4.2, which QEMU 10 removed; any virt-N is fine.
        machine=virt-4.2
        qemu-system-aarch64 -machine help | grep -q '^virt-4.2 ' || machine=virt
        # shellcheck disable=SC2086
        qemu-system-aarch64 $common -machine $machine -cpu cortex-a57 \
            -drive file=output/disk-qemu.vmdk,if=none,id=drv0 \
            -device virtio-blk-device,drive=drv0 \
            -device virtio-net-device,netdev=net0 -device virtio-rng-device,rng=rng0
    fi
    # Wait on the serial log, not on ssh: failed ssh attempts are penalised.
    i=0
    until grep -q 'Startup complete' output/qemu.out 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt 300 ] && { echo "vm.sh: boot timed out, see $VM/output/qemu.out" >&2; exit 1; }
        sleep 1
    done
    sleep 2 # post_start restarts sshd
    echo "vm.sh: $ARCH VM up, ssh port $SSH_PORT, PWP port $PWP_PORT"
}

stop() {
    running && kill "$(cat "$VM/output/qemu.pid")"
    rm -f "$VM/output/qemu.pid"
}

push() {
    B=$TOP/build/qnx-$ARCH
    ssh_vm 'mkdir -p /data/psc'
    tar -cf - -C "$B" libperiscope.so periscoped pwpdump opener test_ring test_util bench_open \
        -C "$TOP/tests" e2e.sh |
        ssh_vm 'tar -C /data/psc -xf -'
    echo "vm.sh: pushed to /data/psc"
}

# -V boot: rebuild with the current binaries, boot, and check that the
# services started by the boot script were traced from their first open.
boot_test() {
    out=$VM/boot-trace.txt fail=0
    stop
    create >/dev/null
    start
    # The guest's network comes up a few seconds after startup completes,
    # and the first client that connects receives (and empties) the spooled
    # boot trace: wait until ssh answers before connecting.
    i=0
    until ssh_vm true 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt 60 ] && { echo "vm.sh: guest network not up" >&2; exit 1; }
        sleep 1
    done
    i=0
    until "$TOP/build/host/pwpdump" -p "$PWP_PORT" -v -t 3 >"$out" 2>"$out.err" &&
          grep -q '^hello:' "$out.err"; do
        i=$((i + 1))
        [ $i -gt 20 ] && { echo "vm.sh: no answer from periscoped" >&2; exit 1; }
        sleep 1
    done
    # Every process but the kernel, the daemon and setuid programs (ping:
    # the runtime linker ignores LD_PRELOAD for them) must have the lens.
    "$TOP/build/host/pwpdump" -p "$PWP_PORT" -l -t 3 | tr '{' '\n' |
        grep '"lens":false' | grep -v -e '"name":"procnto' -e '"name":"periscoped"' -e '"name":"ping"' >"$out.nolens" || true
    if [ -s "$out.nolens" ]; then
        echo "  FAIL lens not loaded in:"; cat "$out.nolens"; fail=1
    else
        echo "  ok   lens loaded in every process started at boot"
    fi
    for n in $BOOT_WATCH; do
        if grep -q "^[0-9:.]* $n\[" "$out"; then
            echo "  ok   $n traced at boot"
        else
            echo "  FAIL $n: no events"; fail=1
        fi
    done
    if ssh_vm 'test -e /dev/shmem/periscope/ctl && pidin -f a >/dev/null'; then
        echo "  ok   system up, ssh works"
    else
        echo "  FAIL system not healthy"; fail=1
    fi
    echo "vm.sh: boot trace in $out ($(wc -l <"$out") events)"
    [ $fail -eq 0 ] && echo "boot test: ok" || { echo "boot test: FAILED"; exit 1; }
}

# The host end-to-end test, run on the target against the pushed binaries.
run_test() {
    [ "$VARIANT" = boot ] && { boot_test; return; }
    push
    ssh_vm 'cd /data/psc && ./test_ring && ./test_util && sh ./e2e.sh /data/psc'
}

# Type one command line on the serial console and print what follows.
console() {
    printf '%s\r' "$*" | socat -t 3 - "UNIX-CONNECT:$VM/output/console.sock"
}

# What the lens costs per open(), in each of its states.
bench() {
    push >/dev/null
    ssh_vm 'cd /data/psc
        L=/data/psc/libperiscope.so
        slay -f periscoped 2>/dev/null; sleep 0.3
        echo "no lens:               $(./bench_open) ns per open"
        echo "lens, no daemon:       $(LD_PRELOAD=$L ./bench_open) ns"
        ./periscoped -b -a 127.0.0.1 -p 17999
        echo "lens, not watched:     $(LD_PRELOAD=$L ./bench_open) ns"
        slay -f periscoped; sleep 0.3
        ./periscoped -b -a 127.0.0.1 -p 17999 -k 16384 -w bench_open
        echo "lens, watched:         $(LD_PRELOAD=$L ./bench_open) ns (one event per call)"
        slay -f periscoped'
}

cmd=${1:-}
[ $# -gt 0 ] && shift
case $cmd in
create)
    [ "$VARIANT" = secpol ] && set -- --secpol=open "$@"
    create "$@" ;;
start)  start ;;
stop)   stop ;;
push)   push ;;
test)   run_test ;;
bench)  bench ;;
ssh)    ssh_vm "$@" ;;
console) console "$@" ;;
*)      sed -n '2,18p' "$0" >&2; exit 2 ;;
esac
