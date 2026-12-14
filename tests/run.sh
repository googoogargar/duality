#!/usr/bin/env bash
# Batch-run JavaScript cases on duality and compare stdout with index.txt.
set -u

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITES_DIR="$TESTS_DIR/suites"
ROOT="$(cd "$TESTS_DIR/.." && pwd)"
WORKDIR="$(mktemp -d)"
trap 'rm -rf "$WORKDIR"' EXIT

die() { printf '%s\n' "$*" >&2; exit 2; }

usage() {
    printf '%s\n' \
        "Usage: tests/run.sh [SUITE ...] [--android]" \
        "" \
        "Run each case through the duality test driver and compare its stdout" \
        "with tests/suites/<suite>/index.txt (one line per case:" \
        "<file with extension> <stdout>)." \
        "" \
        "  SUITE       one or more suite names (e.g. basic); all suites if omitted" \
        "  --android   run build/test/arm64-v8a/bin/test on the connected device"
}

MODE=host
ARG_SUITES=()
while [ "$#" -gt 0 ]; do
    case "$1" in
        --android) MODE=android; shift ;;
        -h|--help) usage; exit 0 ;;
        -*) die "unknown option: $1" ;;
        *) ARG_SUITES+=("$1"); shift ;;
    esac
done

SUITES=()
if [ "${#ARG_SUITES[@]}" -gt 0 ]; then
    for s in "${ARG_SUITES[@]}"; do
        [ -f "$SUITES_DIR/$s/index.txt" ] || die "no such test suite: $s"
        SUITES+=("$s")
    done
else
    for d in "$SUITES_DIR"/*; do
        [ -d "$d" ] || continue
        [ -f "$d/index.txt" ] || continue
        SUITES+=("${d##*/}")
    done
fi
[ "${#SUITES[@]}" -gt 0 ] || die "no test suites found under $SUITES_DIR"

HOST_BIN="$ROOT/build/test/bin/test"
ANDROID_BIN="$ROOT/build/test/arm64-v8a/bin/test"
ASH="$ROOT/ash"

exec_duality() {
    local case="$1" out="$2" err="$3"
    if [ "$MODE" = android ]; then
        [ -f "$ANDROID_BIN" ] || die "missing $ANDROID_BIN (run ./build.sh)"
        [ -x "$ASH" ] || die "missing executable $ASH"
        "$ASH" "$ANDROID_BIN" < "$case" > "$out" 2> "$err"
    else
        [ -x "$HOST_BIN" ] || die "missing $HOST_BIN (run ./build.sh)"
        "$HOST_BIN" < "$case" > "$out" 2> "$err"
    fi
}

FAILED=0
for suite in "${SUITES[@]}"; do
    index="$SUITES_DIR/$suite/index.txt"
    exp="$WORKDIR/expected" act="$WORKDIR/actual" err="$WORKDIR/stderr"
    total=0 passed=0

    printf '== suite: %s ==\n' "$suite"
    while IFS=' ' read -r filename expected; do
        [ -n "$filename" ] || continue
        total=$((total + 1))
        case_file="$SUITES_DIR/$suite/$filename"
        if [ ! -f "$case_file" ]; then
            printf 'FAIL %s: missing %s\n' "$filename" "$filename"
            FAILED=$((FAILED + 1))
            continue
        fi

        printf '%s' "$expected" > "$exp"
        exec_duality "$case_file" "$act" "$err"
        rc=$?

        if [ "$rc" -eq 0 ] && cmp -s "$act" "$exp"; then
            printf 'PASS %s\n' "$filename"
            passed=$((passed + 1))
        else
            printf 'FAIL %s\n' "$filename"
            printf '  expected <%s>\n' "$expected"
            printf '  actual   <%s> exit=%s\n' "$(<"$act")" "$rc"
            if [ -s "$err" ]; then
                printf '  stderr: <%s>\n' "$(<"$err")"
            fi
            FAILED=$((FAILED + 1))
        fi
    done < "$index"

    printf 'summary %s: %s/%s passed\n' "$suite" "$passed" "$total"
done

if [ "$FAILED" -eq 0 ]; then
    printf 'ALL PASSED\n'
    exit 0
fi
printf '%s case(s) failed\n' "$FAILED"
exit 1
