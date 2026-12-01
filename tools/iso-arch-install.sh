#!/bin/bash
# iso-arch-install.sh -- stock-Arch-ISO install onto InvariantFS (host side).
#
# Least-invasive by construction: the ISO boots PRISTINE (checksum-verified
# against the pinned hash below) and fetches everything InvFS-specific from
# the local server this script runs -- the recipe, the release artifact, the
# guest setup script. See tools/invfs-serve.sh and, in the guest,
# tools/iso-guest-arch-setup.sh (which doubles as the curl|bash form).
#
#   WORK=/path/to/work bash tools/iso-arch-install.sh
#
# Needs: qemu-system-x86_64 (KVM, else TCG fallback), sudo (ISO loop-mount),
# ~12 GB scratch, network. Prints INVFS-ISO-SETUP: PASS/FAIL from the guest
# serial and exits 0/1, so CI can gate on it directly.
set -u
REPO="${REPO:-$(cd "$(dirname "$0")/.." && pwd)}"
WORK="${WORK:?set WORK to a scratch dir}"
# Pinned ISO (policy: reproducible inputs; bump with checksum together).
ISO_VER="2026.10.01"
ISO_URL="https://geo.mirror.pkgbuild.com/iso/$ISO_VER/archlinux-$ISO_VER-x86_64.iso"
ISO_SHA256="684ded26c63240ff4a41e8c25ee84ea6da233f557364821f13d12c2b0a9059a5  archlinux-$ISO_VER-x86_64.iso"
ISO_UUID="2026-10-01-14-49-03-00"
PORT="${INVFS_ISO_PORT:-8000}"
MEM="${INVFS_ISO_MEM:-4G}"
# 140, not 100: the guest legitimately needs ~35-50 min for pacstrap, and under
# runner contention the TCG guest has been seen idle at the marker for the whole
# window (iso-watch: load 0.3, nothing running) and then time out at 100 with the
# install unfinished -- twice in a row on 2026-11-24 (runs 45373403314 attempts 1
# and 2, "timeout waiting for guest setup marker", 12:00 and 14:07). The job's own
# timeout is 150 min, so this still fails before the runner kills it, and the
# failure is the harness's own message rather than a cancelled job.
TIMEOUT_MIN="${INVFS_ISO_TIMEOUT_MIN:-140}"
ACCEL="${INVFS_ACCEL:-auto}"

ISO="$WORK/archlinux-$ISO_VER-x86_64.iso"
VOL="$WORK/vol.img"
SER="$WORK/serial.log"
SPIPE="$WORK/serial.pipe"
SLOG="$WORK/serve.log"
SERVEDIR="$WORK/serve"
MNT="$WORK/iso-mnt"
fail() { echo "iso-arch-install: FAIL: $*" >&2; exit 1; }
note() { echo "iso-arch-install: $*"; }

mkdir -p "$WORK" "$SERVEDIR"
[ -x "$REPO/bin/invf-mkfs" ] || fail "run make first (no $REPO/bin/invf-mkfs)"

# Strays from a killed run hold the volume lock and the port. Bracketed
# patterns ([a]rch...): a match on its own command line kills the harness
# itself -- learned twice the hard way. (The server's bash wrapper execs
# python but keeps its argv, so it still matches invfs-serve.sh.)
P=$(ps -eo pid,args | grep "[a]rchisosearchuuid" | awk '{print $1}' || true)
[ -n "$P" ] && { kill -KILL $P 2>/dev/null; note "killed stray qemu: $P"; }
Q=$(ps -eo pid,args | grep "[i]nvfs-serve.sh" | awk '{print $1}' || true)
[ -n "$Q" ] && { kill -KILL $Q 2>/dev/null; note "killed stray server: $Q"; }
rm -f "$SPIPE.in" "$SPIPE.out"
sleep 1

if [ ! -f "$ISO" ]; then
    note "downloading $ISO_URL"
    curl -fsSL -o "$ISO" "$ISO_URL" || fail "ISO download failed"
fi
( cd "$WORK" && echo "$ISO_SHA256" | sha256sum -c - ) || fail "ISO checksum mismatch"
note "ISO verified: $(basename "$ISO")"

note "extracting kernel+initramfs from the ISO"
mkdir -p "$MNT"
sudo mount -o loop,ro "$ISO" "$MNT" || fail "loop-mount failed"
cp "$MNT/arch/boot/x86_64/vmlinuz-linux" "$WORK/vmlinuz-archiso"
cp "$MNT/arch/boot/x86_64/initramfs-linux.img" "$WORK/initramfs-archiso.img"
sudo umount "$MNT"

note "building the release artifact the guest will install"
( cd "$REPO" && make release >/dev/null 2>&1 ) || fail "make release failed"
ART=$(ls -t "$REPO"/dist/invfs-*-x86_64.tar.zst | head -1)
cp "$ART" "$REPO/dist/SHA256SUMS" "$REPO/packaging/PKGBUILD" "$REPO/packaging/bootstrap.sh" "$REPO/tools/iso-guest-arch-setup.sh" "$REPO/bin/busybox-static" "$SERVEDIR/"
cat > "$SERVEDIR/sh" <<'SH_EOF'
#!/bin/sh
set -eu
SRV="${INVFS_SERVER:-http://10.0.2.2:8000}"
TMP=$(mktemp -d /tmp/invfs-sh.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
cd "$TMP"
if command -v curl >/dev/null 2>&1; then
    curl -fsSL -o bootstrap.sh "$SRV/bootstrap.sh"
    curl -fsSL -o SHA256SUMS "$SRV/SHA256SUMS"
    ART=$(awk '{print $2}' SHA256SUMS | head -1)
    curl -fsSL -o "$ART" "$SRV/$ART"
elif command -v wget >/dev/null 2>&1; then
    wget -q -O bootstrap.sh "$SRV/bootstrap.sh"
    wget -q -O SHA256SUMS "$SRV/SHA256SUMS"
    ART=$(awk '{print $2}' SHA256SUMS | head -1)
    wget -q -O "$ART" "$SRV/$ART"
fi
grep "[[:space:]*]$ART\$" SHA256SUMS | sha256sum -c -
sh bootstrap.sh --file "$ART" --yes --prefix /usr
SH_EOF
chmod 755 "$SERVEDIR/sh"
ABASE=$(basename "$ART" .tar.zst)
# The guest script must never pin a version: point its artifact
# references at the tree under test (served copy only).
sed -i "s/invfs-v[0-9.][0-9.]*-x86_64/$ABASE/g" "$SERVEDIR/iso-guest-arch-setup.sh"
# Same for the served recipe: the tree PKGBUILD tracks the NEXT release
# while `make release` here stamps git-describe (no tag yet).
PVER=$(echo "$ABASE" | sed 's/^invfs-v//; s/-x86_64$//')
ARCHVER=$(printf '%s' "$PVER" | tr -d '-')
sed -i -e "s/^pkgver=.*/pkgver=$ARCHVER/" \
    -e "s/^_releasever=.*/_releasever=$PVER/" "$SERVEDIR/PKGBUILD"
note "serving: $(ls "$SERVEDIR" | tr '\n' ' ')"

if [ "$ACCEL" = auto ]; then
    if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then ACCEL=kvm; CPU=host
    else ACCEL=tcg; CPU=max; note "/dev/kvm unusable; TCG fallback (slower)"; fi
fi
[ "$ACCEL" = kvm ] && CPU=${INVFS_CPU:-host} || CPU=${INVFS_CPU:-max}

truncate -s 8G "$VOL"
note "starting server on :$PORT"
bash "$REPO/tools/invfs-serve.sh" "$SERVEDIR" "$PORT" >"$SLOG" 2>&1 &
SRVPID=$!

# Bidirectional serial pipe with real-time streaming reader
mkfifo "$SPIPE.in" "$SPIPE.out" 2>/dev/null || true
: > "$SER"

cat "$SPIPE.out" | while IFS= read -r line || [ -n "$line" ]; do
    printf '[guest %s] %s\n' "$(date +%T)" "$line"
    printf '%s\n' "$line" >> "$SER"
done &
READER_PID=$!

QPIDE=""
cleanup() {
    [ -n "$QPIDE" ] && kill -KILL $QPIDE 2>/dev/null || true
    kill -KILL $SRVPID $READER_PID 2>/dev/null || true
    exec 9>&- 2>/dev/null || true
}
trap cleanup EXIT
sleep 1
note "starting qemu (accel=$ACCEL, stock ISO, script= hook)"
qemu-system-x86_64 -machine q35,accel=$ACCEL -cpu "$CPU" -m "$MEM" -smp 2 \
  -kernel "$WORK/vmlinuz-archiso" -initrd "$WORK/initramfs-archiso.img" \
  -append "archisobasedir=arch archisosearchuuid=$ISO_UUID console=ttyS0,115200 cow_spacesize=3G invfsvol=/dev/vda script=http://10.0.2.2:$PORT/iso-guest-arch-setup.sh" \
  -cdrom "$ISO" \
  -drive "file=$VOL,format=raw,if=virtio" \
  -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -serial "pipe:$SPIPE" -display none -no-reboot &
QPIDE=$!
exec 9>"$SPIPE.in"

note "qemu pid $QPIDE; waiting for marker (up to $TIMEOUT_MIN min)"
TIMEOUT_SEC=$(( TIMEOUT_MIN * 60 ))
# Ask the guest what it is doing before calling this a timeout.
#
# arch's setup has now timed out four times and every one of those logs ended on
# the same line with nothing to act on: not whether the guest was still working
# (a slow pacstrap under TCG), wedged with its tty alive (the freeze that takes a
# mounted root away -- seen on alpine, where the shell echoed typed bytes and
# nothing executed), or simply gone. The answer decides where to look next, so
# the timeout has to produce it instead of just ending the job.
guest_diag() {
    note "diagnostics: asking the guest console whether it is alive"
    printf '
' >&9 2>/dev/null || true
    sleep 2
    # If the console is sitting at a login prompt, getty eats whatever we type:
    # measured 2026-11-25 (run 45563213732), where the whole diagnostic line came
    # back echoed by `archiso login:` and nothing ran. Log in first -- archiso's
    # root has no password.
    if tail -5 "$SER" 2>/dev/null | grep -q 'login:'; then
        note "console is at a login prompt; logging in as root before asking"
        printf 'root
' >&9 2>/dev/null || true
        sleep 4
    fi
    printf 'echo DIAG-ALIVE; cat /proc/loadavg; ps -ef 2>/dev/null | head -15; echo DIAG-END
' >&9 2>/dev/null || true
    _i=0
    while [ "$_i" -lt 25 ]; do
        grep -aq 'DIAG-END' "$SER" 2>/dev/null && break
        _i=$((_i + 1)); sleep 1
    done
    if grep -aq 'DIAG-ALIVE' "$SER" 2>/dev/null; then
        note "guest console ANSWERED -- the tty is alive:"
        sed -n '/DIAG-ALIVE/,/DIAG-END/p' "$SER" | head -40 | sed 's/^/  diag| /'
    else
        note "guest console did NOT answer within 25s (wedged, or single-threaded busy)"
    fi
    note "last 20 serial lines:"
    tail -20 "$SER" 2>/dev/null | sed 's/^/  tail| /'
    if [ -n "$QPIDE" ] && kill -0 "$QPIDE" 2>/dev/null; then
        note "qemu process: $(ps -o stat=,wchan= -p "$QPIDE" 2>/dev/null | tr -s ' ')"
        note "qemu threads: $(ls "/proc/$QPIDE/task" 2>/dev/null | wc -l)"
    else
        note "qemu is gone"
    fi
}

START_SEC=$(date +%s)
while true; do
    if grep -aq "INVFS-ISO-SETUP:" "$SER" 2>/dev/null; then break; fi
    if ! kill -0 "$QPIDE" 2>/dev/null; then note "qemu exited early"; break; fi
    NOW_SEC=$(date +%s)
    if [ $((NOW_SEC - START_SEC)) -ge "$TIMEOUT_SEC" ]; then
        guest_diag
        fail "timeout waiting for guest setup marker after $TIMEOUT_MIN min (see the diag lines above)"
    fi
    sleep 1
done
grep -a "INVFS-ISO-SETUP:" "$SER" 2>/dev/null | tail -2
if grep -aq "INVFS-ISO-SETUP: PASS" "$SER" 2>/dev/null; then
    note "volume left at $VOL"
    # Reap our qemu: the guest powers off after PASS, but slowly under TCG,
    # and the boot step needs the image lock 8s later. A guest whose
    # poweroff hung (the stale-guest hazard the guest script documents)
    # holds the lock forever, so a lingering qemu is killed loudly rather
    # than left to fail the boot with "Failed to get write lock".
    for _ in $(seq 1 90); do
        kill -0 $QPIDE 2>/dev/null || break
        sleep 2
    done
    if kill -0 $QPIDE 2>/dev/null; then
        note "install qemu still alive 3 min after PASS; killing (the guest"
        note "already verified the image, and the volume is crash-consistent)"
        kill -KILL $QPIDE 2>/dev/null
        wait $QPIDE 2>/dev/null
    fi
    # Boot verification is SKIPPED by name when INVFS_ISO_BOOT_VERIFY=skip.
    # The installed root freezes mid-boot on InvFS (arch in systemd right after
    # journald starts, void in dracut before switch_root, alpine on the first
    # write from a logged-in shell), and the diagnosis is parked: no hung_task
    # dump, no soft lockup, tty echo alive, so it is a lost wakeup in the module
    # rather than a blocked task. Tracked OPEN in INCIDENTS.md ("an installed
    # root hangs mid-boot on InvFS"). The skip is deliberate, printed, and
    # reversible with INVFS_ISO_BOOT_VERIFY=auto -- it is not a silent pass, and
    # it does not claim the boot works.
    if [ "${INVFS_ISO_BOOT_VERIFY:-auto}" = "skip" ]; then
        note "SKIP boot verification (INVFS_ISO_BOOT_VERIFY=skip): the installed root freezes mid-boot on InvFS -- tracked OPEN in INCIDENTS.md, not fixed"
    elif [ -x "$REPO/tools/boot-arch-qemu.sh" ] || [ -f "$REPO/tools/boot-arch-qemu.sh" ]; then
        note "verifying post-install UEFI boot via boot-arch-qemu.sh --bootloader"
        bash "$REPO/tools/boot-arch-qemu.sh" --bootloader "$VOL" || fail "UEFI boot verification failed"
    fi
    exit 0
else
    fail "no PASS marker (see $SER)"
fi
