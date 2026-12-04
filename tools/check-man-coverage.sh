#!/usr/bin/env bash
# check-man-coverage.sh -- the man pages must mention what the code accepts.
#
# WHY. The docs-gate already runs `groff -z` (syntax), which says nothing about
# CONTENT: a flag can be added to the code and never reach a man page, and no
# job notices.  That is how INVFS_COMMIT_STRICT and INVFS_RETIRE_SYNC_REBUILD
# shipped undocumented -- and an operator reading the page would conclude the
# knob does not exist.
#
# WHAT IT CHECKS (both sides are derived, neither is a hand-kept list of flags):
#   1. every long option the tool's source compares against appears in the
#      tool's man page;
#   2. every getenv("INVFS_*") in src/ appears in packaging/man/invf-fuse.8
#      (the ENVIRONMENT section lives there for the daemon).
#
# Scope.  Only what an OPERATOR can reach must be documented: every long option
# the code parses, minus the universal --help/--version, minus the knobs in
# tools/man-coverage-allow.txt.  That file is a ratchet, not a dumping ground:
# each line carries a category, and a NEW option fails this check until someone
# either documents it or adds it there with a reason.  Without the ratchet the
# first run reported 100+ "gaps" (debug/trace/fault-injection knobs), which is
# a check nobody would ever make green -- and an ignored check is worse than
# none.
#
# Usage: bash tools/check-man-coverage.sh [-v]
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MAN="$ROOT/packaging/man"
VERBOSE="${1:-}"

# roff -> plain text.  Two escapes matter and they are NOT the same:
#   \c  joins the next line (deleting the backslash glues a stray letter on) --
#       that is how "--probe-uuid\c" once read as "--probe-uuidc" and produced a
#       false "the translation lost a flag" red;
#   \-  is an escaped hyphen and must become '-'.
# python3 on a developer Windows box can be the Microsoft Store stub, so the
# interpreter is resolved once (CI has python3; the author's box needs python).
PYBIN="${PYTHON:-}"
[ -n "$PYBIN" ] || PYBIN=$(command -v python3 || command -v python || true)
[ -n "$PYBIN" ] || { echo "check-man-coverage: no python interpreter"; exit 1; }

roff_plain() {
    "$PYBIN" - "$1" <<'PYX'
import sys
t = open(sys.argv[1], encoding="utf-8", errors="replace").read()
sys.stdout.write(t.replace("\c", "").replace("\-", "-"))
PYX
}

# tool -> sources that own its option parsing, and its man page
map() {
    case "$1" in
        invf-sweep)    echo "tools/invf-sweep.c packaging/man/invf-sweep.8" ;;
        invf-verify)   echo "src/cli/verify.c packaging/man/invf-verify.8" ;;
        invf-fsck)     echo "src/cli/fsck.c packaging/man/invf-fsck.8" ;;
        invf-mkfs)     echo "src/cli/mkfs.c packaging/man/invf-mkfs.8" ;;
        invf-import)   echo "tools/invf-import.c packaging/man/invf-import.8" ;;
        invf-cat)      echo "src/cli/cat.c packaging/man/invf-cat.8" ;;
        invf-ls)       echo "src/cli/ls.c packaging/man/invf-ls.1" ;;
        invf-stats)    echo "tools/invf-stats.c packaging/man/invf-stats.8" ;;
        invf-absorb)   echo "src/cli/absorb_cli.c packaging/man/invf-absorb.8" ;;
        invf-convert)  echo "tools/invf-convert.c packaging/man/invf-convert.8" ;;
        invf-fuse)     echo "src/cli/fuse_fs.c packaging/man/invf-fuse.8" ;;
        invf-rollback) echo "tools/invf-rollback.c packaging/man/invf-rollback.8" ;;
        invf-resize)   echo "src/cli/resize.c packaging/man/invf-resize.8" ;;
        invf-pack)     echo "tools/invf-pack.c packaging/man/invf-pack.8" ;;
        invf-concat)   echo "src/cli/concat.c packaging/man/invf-concat.8" ;;
    esac
}

ALLOW="$ROOT/tools/man-coverage-allow.txt"
allowed() { [ -f "$ALLOW" ] && grep -qxF -- "$1" "$ALLOW"; }

FAIL=0
TOOLS="invf-sweep invf-verify invf-fsck invf-mkfs invf-import invf-cat invf-ls invf-stats invf-absorb invf-convert invf-fuse invf-rollback invf-resize invf-pack invf-concat"

for t in $TOOLS; do
    set -- $(map "$t")
    src="$ROOT/$1"; page="$ROOT/$2"
    [ -f "$src" ] || continue
    [ -f "$page" ] || { echo "check-man-coverage: $t has no man page ($2)"; FAIL=1; continue; }

    # Options the code compares against.  The page spells them with escaped
    # hyphens (\-\-deep), so comparing raw text produces false gaps -- measured:
    # --verify-seal and --stale-mode were reported missing while both are
    # documented.  Normalise the page first, then compare whole option names.
    norm=$(roff_plain "$page")
    opts=$(grep -oE '"--[a-z][a-z0-9-]*"' "$src" | tr -d '"' | sort -u)
    missing=""
    for o in $opts; do
        case "$o" in --help|--version) continue ;; esac       # universal
        allowed "$t $o" && continue
        grep -qxF -- "$o" <<<"$norm" >/dev/null && continue
        grep -qF -- "$o" <<<"$norm" && continue
        missing="$missing $o"
    done
    if [ -n "$missing" ]; then
        echo "FAIL: $t man page lacks:$missing"
        FAIL=1
    elif [ "$VERBOSE" = "-v" ]; then
        echo "ok   $t: $(echo "$opts" | wc -w) options documented"
    fi
done

# environment variables the daemon reads
envs=$(grep -rhoE 'getenv\("INVFS_[A-Z0-9_]+"\)' "$ROOT/src" | sed 's/getenv("//; s/")//' | sort -u)
envpage="$MAN/invf-fuse.8"
missing_env=""
for e in $envs; do
    grep -q -- "$e" "$envpage" && continue
    allowed "env $e" && continue
    missing_env="$missing_env $e"
done
if [ -n "$missing_env" ]; then
    echo "FAIL: packaging/man/invf-fuse.8 lacks:$missing_env"
    FAIL=1
elif [ "$VERBOSE" = "-v" ]; then
    echo "ok   environment: $(echo "$envs" | wc -w) INVFS_* variables documented"
fi

# ---------------------------------------------------------------- RU parity --
# A translation is a derived artifact: it lags, and nothing shows it.  Rule:
# a page that carries the "translated from" marker must agree with its English
# source on every flag, every INVFS_* and the number of .TP option blocks.
# Legacy pages WITHOUT the marker are counted and reported, not failed -- they
# predate this check, and failing on them would mean either a red build nobody
# can fix today or silently excluding them (which is how a check rots).
echo
for ru in "$MAN"/ru/*.[178]; do
    [ -f "$ru" ] || continue
    base=$(basename "$ru")
    en="$MAN/$base"
    [ -f "$en" ] || { echo "RU: $base has no English source"; continue; }
    en_n=$(roff_plain "$en"); ru_n=$(roff_plain "$ru")
    ef=$(grep -oE -- '--[a-z][a-z0-9-]*' <<<"$en_n" | sort -u)
    rf=$(grep -oE -- '--[a-z][a-z0-9-]*' <<<"$ru_n" | sort -u)
    ev=$(grep -oE 'INVFS_[A-Z0-9_]+' <<<"$en_n" | sort -u)
    rv=$(grep -oE 'INVFS_[A-Z0-9_]+' <<<"$ru_n" | sort -u)
    etp=$(grep -c '^\.TP' "$en"); rtp=$(grep -c '^\.TP' "$ru")
    miss_f=$(comm -23 <(echo "$ef") <(echo "$rf") | tr '
' ' ')
    miss_v=$(comm -23 <(echo "$ev") <(echo "$rv") | tr '
' ' ')
    if grep -q 'translated from' "$ru"; then
        if [ -n "${miss_f// /}" ] || [ -n "${miss_v// /}" ] || [ "$etp" != "$rtp" ]; then
            echo "FAIL: ru/$base is marked current but differs: flags[${miss_f}] vars[${miss_v}] .TP $rtp/$etp"
            FAIL=1
        elif [ "$VERBOSE" = "-v" ]; then
            echo "ok   ru/$base: in parity with $base"
        fi
    else
        STALE=$(( ${STALE:-0} + 1 ))
    fi
done
if [ "${STALE:-0}" -gt 0 ]; then
    echo "note: $STALE ru page(s) carry no 'translated from' marker (legacy, not enforced)"
fi

[ "$FAIL" = 0 ] && echo "check-man-coverage: ok" || echo "check-man-coverage: FAILED"
exit "$FAIL"
