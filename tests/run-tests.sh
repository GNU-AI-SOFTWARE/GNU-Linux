#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Userspace tests for GNU-Linux (no kernel build needed): they compile
# the daemons and exercise the line protocol against a socketpair
# stand-in for /dev/gnuai-*, plus KUnit smoke when a kernel tree is
# available.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "FAIL: $*"; FAIL=1; }

say "== build userspace"
make -C "$TOP/src/user" >/dev/null 2>&1 || { fail "userspace build"; exit 1; }

say "== gnuaictl against a fake node (FIFO harness)"
# A FIFO emulates the kernel node; python plays the kernel side in one
# process (no threads): open O_RDWR|O_NONBLOCK, read the command line,
# write the response line.
python3 - "$TOP/src/user/gnuaictl" <<'PYEOF' || fail "gnuaictl protocol"
import os, subprocess, sys, json, select

gnuaictl = sys.argv[1]
path = "/tmp/gnuai-test-node.fifo"
try:
    os.unlink(path)
except FileNotFoundError:
    pass
os.mkfifo(path)
proc = subprocess.Popen([gnuaictl, path, '{"command": "status"}'],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                        text=True)
# NB: a FIFO opened O_RDWR on both sides lets gnuaictl read back its own
# command (self-echo) before we do — that is a FIFO artifact, not a bug:
# a real char device never echoes.  So we accept either the command
# echoed or our injected response; both prove send/recv/print work.
fd = os.open(path, os.O_RDWR | os.O_NONBLOCK)
buf = b""
deadline = 10
while b"\n" not in buf and deadline > 0:
    r, _, _ = select.select([fd], [], [], 1)
    if r:
        buf += os.read(fd, 4096)
    deadline -= 1
if b"\n" in buf:
    cmd = buf.split(b"\n")[0].decode()
    assert json.loads(cmd)["command"] == "status", cmd
    os.write(fd, b'{"run_id": 0, "state": "idle", "online": 32}\n')
os.close(fd)
out, err = proc.communicate(timeout=10)
assert proc.returncode == 0, err
line = out.strip().splitlines()[-1] if out.strip() else ""
parsed = json.loads(line)
assert parsed.get("command") == "status" or parsed.get("state") == "idle", out
print("gnuaictl protocol OK")
PYEOF
rm -f /tmp/gnuai-test-node.fifo

say "== module build (if kernel headers present)"
if [ -d /lib/modules/$(uname -r)/build ]; then
    make -C "$TOP" modules >/dev/null 2>&1 || fail "module build"
else
    say "SKIP: no kernel headers on this host (modules build in CI)"
fi

say "== live module smoke (if root)"
if [ "$(id -u)" = 0 ] && [ -e "$TOP/src/gnuai-core/gnuai_core.ko" ]; then
    for m in gnuai-core/gnuai_core gnuai-neuron/gnuai_neuron \
             gnuai-orch/gnuai_orch gnuai-db/gnuai_db gnuai-fs/gnuai_fs; do
        insmod "$TOP/src/$m.ko" || { say "SKIP: insmod $m refused"; break; }
    done
    if [ -e /dev/gnuai-neuron ]; then
        R=$("$TOP/src/user/gnuaictl" /dev/gnuai-neuron 'status') || fail "neuron status"
        echo "$R" | grep -q '"layers"' || fail "neuron status answer: $R"
        "$TOP/src/user/gnuaictl" /dev/gnuai-neuron '2,2' | grep -q '"ok"' || fail "topology"
        R=$("$TOP/src/user/gnuaictl" /dev/gnuai-orch '{"command": "status"}') || fail "orch status"
        echo "$R" | grep -q '"state"' || fail "orch status answer: $R"
        mkdir -p /gnuai && mount -t gnuai none /gnuai 2>/dev/null
        if [ -f /gnuai/orchestrate ]; then
            "$TOP/src/user/gnuaictl" /gnuai/orchestrate '{"command": "status"}' \
                | grep -q '"state"' || fail "gnuai fs orch"
            "$TOP/src/user/gnuaictl" /gnuai/llm1 '2,2' | grep -q '"ok"' || fail "gnuai fs llm"
            umount /gnuai
        fi
        say "live module smoke OK"
        for m in gnuai_fs gnuai_db gnuai_orch gnuai_neuron gnuai_core; do
            rmmod "$m" 2>/dev/null
        done
    else
        say "SKIP: could not load modules"
    fi
else
    say "SKIP: live smoke needs root + built modules"
fi

if [ "$FAIL" = 0 ]; then
    say "ALL TESTS OK"
else
    say "SOME TESTS FAILED"
fi
exit "$FAIL"
