#!/bin/sh
# One-shot Unicode data build:
#   download the Unicode data -> build unicode_gen -> generate the table
#   header into build/unidata/include/libunicode-table.h.
#
# Usage:
#   ./unidata/build.sh                    # download, generate, output header
#   SKIP_DOWNLOAD=1 ./unidata/build.sh    # reuse already downloaded data
#
# Environment:
#   CC               C compiler (default: cc)
#   CFLAGS           extra compiler flags
#   OUTDIR           output directory (default: <project-root>/build/unidata)
#   UNICODE_VERSION  Unicode version to download (default: 17.0.0)
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
OUTDIR=${OUTDIR:-$ROOT/build/unidata}
DATA="$OUTDIR/data"
INCLUDE="$OUTDIR/include"
CC=${CC:-cc}
CFLAGS=${CFLAGS:-}
UNICODE_VERSION=${UNICODE_VERSION:-17.0.0}

mkdir -p "$DATA" "$INCLUDE"

if [ "${SKIP_DOWNLOAD:-0}" != 1 ]; then
    echo "==> Downloading Unicode ${UNICODE_VERSION} data"
    "$HERE/unicode_download.sh" "$DATA" "$UNICODE_VERSION"
fi

echo "==> Building unicode_gen"
$CC -O2 -I "$ROOT/src/quickjs" $CFLAGS \
    -o "$OUTDIR/unicode_gen" "$HERE/unicode_gen.c" "$ROOT/src/quickjs/cutils.c"

echo "==> Generating libunicode-table.h"
"$OUTDIR/unicode_gen" "$DATA" "$INCLUDE/libunicode-table.h"

echo "==> Done"
echo "    header: $INCLUDE/libunicode-table.h"
