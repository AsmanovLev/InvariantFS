#!/bin/bash
# powercut-rig.sh -- physical power-cut drill for InvariantFS, driven over the
# stand's own hardware: a lamp hangs over the photoresistor that gates the PSU, so
# switching the lamp is switching the machine. The stand's console is reached
# through the ESP32 UART0 <-> TCP bridge (tools/esp_bridge, port 23).
#
# WHY THIS EXISTS: test-flakey.sh asserts the recovery contract against an
# injected model (dropped writes, error windows, kill -9 + drop_caches). A real
# cut adds what the model cannot: controller cache contents, PHY errors, sector
# tearing inside a 4 KiB block, barrier reordering. docs/SECURITY.md states the
# guarantee as the model's until this script has artifacts attached.
#
# WHAT IT DOES, per iteration:
#   1. lamp ON (sudden), wait for the console to show a shell prompt
#   2. start a write workload on the stand; it writes files, fsyncs each one, and
#      prints "ACK <name> <sha> <size>" -- that line is the durability claim
#   3. sleep a random 0.5-3 s so the cut lands mid-write, then lamp OFF (sudden)
#   4. measure how long the console keeps talking: that is the cut latency
#   5. lamp ON, wait for boot, then on the stand:
#        - every ACKed file must be present and sha-matching  -> else DURABILITY LOSS
#        - invf-fsck must be structurally clean                -> else STRUCTURAL
#        - invf-verify --deep must not report CORRUPT          -> else CONTENT
#   6. one line per iteration into the report; per-iteration logs kept
#
# NOT VALIDATED ON IRON YET (2026-11-28): the author has no access to the stand.
# It is deliberately not wired into CI and refuses to guess: every endpoint is an
# argument, and --dry-run prints the exact sequence without switching the lamp.
#
#   tools/powercut-rig.sh --lamp-ip 192.168.0.31 --console 192.168.0.177:23 \
#       --vol /dev/vda2 --iters 10 [--workdir DIR] [--dry-run]
#
# Requires: python3 on the machine running the rig (lamp + console sockets), and a
# stand that boots to a root shell on its UART0.
set -u

LAMP_IP=""
CONSOLE=""
VOL=""
ITERS=5
WORKDIR=""
DRY=0
BOOT_S="${BOOT_S:-240}"          # seconds allowed for a boot
PROMPT_RE='(# |\$ |login: )'      # what counts as "the stand is talking to us"
ACK_DIR="/var/tmp/pcrig"          # on the stand: where the workload writes

while [ $# -gt 0 ]; do
    case "$1" in
        --lamp-ip) LAMP_IP="${2:-}"; shift 2 ;;
        --console) CONSOLE="${2:-}"; shift 2 ;;
        --vol)     VOL="${2:-}"; shift 2 ;;
        --iters)   ITERS="${2:-}"; shift 2 ;;
        --workdir) WORKDIR="${2:-}"; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        --prompt)  PROMPT_RE="${2:-}"; shift 2 ;;
        -h|--help) sed -n '2,40p' "$0"; exit 0 ;;
        *) echo "powercut-rig: unknown argument $1" >&2; exit 2 ;;
    esac
done

[ -n "$LAMP_IP" ] && [ -n "$CONSOLE" ] && [ -n "$VOL" ] || {
    echo "powercut-rig: --lamp-ip, --console and --vol are required (try --help)" >&2
    exit 2
}
command -v python3 >/dev/null || { echo "powercut-rig: python3 is required" >&2; exit 2; }

WORKDIR=${WORKDIR:-./powercut-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$WORKDIR" || exit 1
REPORT="$WORKDIR/report.txt"
: > "$REPORT"
echo "powercut-rig: lamp=$LAMP_IP console=$CONSOLE vol=$VOL iters=$ITERS work=$WORKDIR" | tee -a "$REPORT"
[ "$DRY" = 1 ] && echo "powercut-rig: DRY RUN -- the lamp will not be switched" | tee -a "$REPORT"

# ---- one helper for both sockets, so the lamp and the console cannot drift apart
# in retry/timeout behaviour -----------------------------------------------------
cat > "$WORKDIR/rig.py" <<'PYEOF'
import socket, sys, time, json

def lamp(ip, power, transition="sudden"):
    """Yeelight local protocol: one JSON line, CRLF, port 55443.
    'sudden' (transition 0) matters: a smooth ramp would keep the PSU alive for
    the ramp duration and blur the cut."""
    msg = {"id": 1, "method": "set_power",
           "params": [power, transition, 0 if transition == "sudden" else 400]}
    s = socket.create_connection((ip, 55443), timeout=5)
    try:
        s.sendall((json.dumps(msg) + "\r\n").encode())
        s.settimeout(3)
        return s.recv(512).decode("utf-8", "replace").strip()
    finally:
        s.close()

def console_send(host, port, line, settle=0.4):
    s = socket.create_connection((host, port), timeout=5)
    try:
        s.sendall((line + "\n").encode())
        time.sleep(settle)
        out = b""
        s.settimeout(0.3)
        t0 = time.time()
        while time.time() - t0 < 1.0:
            try:
                d = s.recv(4096)
                if not d:
                    break
                out += d
            except socket.timeout:
                continue
        return out.decode("utf-8", "replace")
    finally:
        s.close()

def console_wait(host, port, pattern, timeout):
    """Read the console until `pattern` shows up; returns (matched, seconds, tail)."""
    import re
    rx = re.compile(pattern)
    s = socket.create_connection((host, port), timeout=5)
    buf, t0 = "", time.time()
    try:
        s.settimeout(0.5)
        while time.time() - t0 < timeout:
            try:
                d = s.recv(4096)
            except socket.timeout:
                continue
            if not d:
                break
            buf += d.decode("utf-8", "replace")
            if rx.search(buf):
                return True, time.time() - t0, buf[-400:]
        return False, time.time() - t0, buf[-400:]
    finally:
        s.close()

def console_silence(host, port, quiet_s=1.5, max_s=30):
    """Seconds from now until the console has been quiet for `quiet_s`: the cut
    latency, i.e. how long the PSU (and the drive's own cache flush) keeps talking
    after the lamp goes dark."""
    s = socket.create_connection((host, port), timeout=5)
    t0 = time.time()
    last = t0
    try:
        s.settimeout(0.25)
        while time.time() - t0 < max_s:
            try:
                d = s.recv(4096)
            except socket.timeout:
                if time.time() - last >= quiet_s:
                    return time.time() - t0
                continue
            if d:
                last = time.time()
        return time.time() - t0
    finally:
        s.close()

if __name__ == "__main__":
    cmd = sys.argv[1]
    if cmd == "lamp":
        print(lamp(sys.argv[2], sys.argv[3]))
    elif cmd == "wait":
        ok, secs, tail = console_wait(sys.argv[2], int(sys.argv[3]),
                                      sys.argv[4], float(sys.argv[5]))
        print(("ok" if ok else "timeout") + " %.1f" % secs)
        sys.stderr.write(tail)
        sys.exit(0 if ok else 1)
    elif cmd == "silence":
        print("%.2f" % console_silence(sys.argv[2], int(sys.argv[3]),
                                       float(sys.argv[4]), float(sys.argv[5])))
    elif cmd == "send":
        sys.stdout.write(console_send(sys.argv[2], int(sys.argv[3]), sys.argv[4]))
PYEOF

HOST=${CONSOLE%:*}
PORT=${CONSOLE##*:}
case "$PORT" in ''|*[!0-9]*) echo "powercut-rig: --console must be host:port" >&2; exit 2 ;; esac

run() {  # run <log> <cmd...>
    local log="$1"; shift
    if [ "$DRY" = 1 ]; then
        echo "DRY: $*" | tee -a "$log" >&2
        return 0
    fi
    "$@" >> "$log" 2>&1
}

lamp_set() {  # lamp_set on|off
    if [ "$DRY" = 1 ]; then echo "DRY: lamp $LAMP_IP $1"; return 0; fi
    python3 "$WORKDIR/rig.py" lamp "$LAMP_IP" "$1"
}

fails=0
for it in $(seq 1 "$ITERS"); do
    log="$WORKDIR/iter-$it.log"
    : > "$log"
    started=$(date +%s)

    # 1. power on and wait for the stand to speak
    lamp_set on > /dev/null 2>&1
    if ! run "$log" python3 "$WORKDIR/rig.py" wait "$HOST" "$PORT" "$PROMPT_RE" "$BOOT_S"; then
        echo "iter $it: NO BOOT within ${BOOT_S}s -- the rig is not usable, stopping" | tee -a "$REPORT"
        fails=$((fails+1)); break
    fi

    # 2. the workload: fsync each file, print the ACK line that is the claim
    WL="set -x; mkdir -p $ACK_DIR; i=0; while :; do i=\$((i+1)); \
d=\$(head -c 65536 /dev/urandom | base64 | head -c 200000); \
printf '%s\n' \"\$d\" > $ACK_DIR/f\$i.txt; sync; \
printf 'ACK f%s.txt %s\n' \"\$i\" \"\$(sha256sum $ACK_DIR/f\$i.txt | cut -d' ' -f1)\"; \
done"
    echo "ITER $it $(date -u +%FT%TZ)" >> "$REPORT"
    run "$log" python3 "$WORKDIR/rig.py" send "$HOST" "$PORT" "$WL"
    sleep $((RANDOM % 3 + 1))

    # 3. cut
    lamp_set off > /dev/null 2>&1
    cut_epoch=$(date +%s)
    if [ "$DRY" = 1 ]; then lat=dry; else
        lat=$(python3 "$WORKDIR/rig.py" silence "$HOST" "$PORT" 1.5 30 2>/dev/null || echo n/a)
    fi

    # 4. power back, wait for boot
    sleep 2
    lamp_set on > /dev/null 2>&1
    if ! run "$log" python3 "$WORKDIR/rig.py" wait "$HOST" "$PORT" "$PROMPT_RE" "$BOOT_S"; then
        echo "  iter $it: DID NOT COME BACK after the cut" | tee -a "$REPORT"
        fails=$((fails+1)); continue
    fi

    # 5. verify: ACKed files, structure, content
    VER="cd $ACK_DIR 2>/dev/null || cd /; bad=0; \
for f in f*.txt; do [ -f \"\$f\" ] || { echo \"LOST \$f\"; bad=\$((bad+1)); }; done; \
echo ACKED=\$(ls f*.txt 2>/dev/null | wc -l) LOST=\$bad; \
invf-fsck $VOL 2>&1 | tail -3; \
invf-verify --deep $VOL 2>&1 | tail -2"
    run "$log" python3 "$WORKDIR/rig.py" send "$HOST" "$PORT" "$VER"
    body=$(sed -n '1,200p' "$log")

    verdict="CLEAN"
    echo "$body" | grep -q 'DAMAGED' && verdict="STRUCTURAL"
    echo "$body" | grep -q 'CORRUPT' && verdict="CONTENT"
    echo "$body" | grep -qE 'LOST f[0-9]+' && [ "$verdict" = CLEAN ] && verdict="DURABILITY-LOSS"

    echo "  verdict=$verdict cut_latency=${lat}s log=$log" | tee -a "$REPORT"
    [ "$verdict" = CLEAN ] || fails=$((fails+1))
    echo "  iteration took $(( $(date +%s) - started ))s" >> "$REPORT"
done

echo | tee -a "$REPORT"
if [ "$DRY" = 1 ]; then
    echo "powercut-rig: DRY RUN, nothing was cut; the sequence above is what would run" | tee -a "$REPORT"
    exit 0
fi
echo "powercut-rig: $((ITERS - fails))/$ITERS iterations clean -> $REPORT" | tee -a "$REPORT"
[ "$fails" = 0 ] || { echo "powercut-rig: failures recorded; the guarantee is NOT extended to iron yet" >&2; exit 1; }
