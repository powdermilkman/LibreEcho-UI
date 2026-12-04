#!/bin/bash
# Runs inside the le-dev image. Incrementally cross-compiles LibreEcho-UI
# daemons for the Echo (static ARM32, release flags) and stages them in /out.
#
#   /src   the developer's LibreEcho-UI checkout (read-only)
#   /work  cached volume: build tree + objects, survives between runs
#   /out   host directory that receives the results
#
# usage: le-dev-build NAME...   (libreecho-<name> binaries, or "webui")
set -euo pipefail

SRC=/src
TREE=/work/src
OUT=/out
ADAPTER=/opt/le/platform/ui
CROSS=/usr/bin/arm-linux-gnueabihf-
JOBS=${LE_DEV_JOBS:-$(nproc)}
MBEDTLS=/opt/le/mbedtls
OPUS=/opt/le/opus
TLS_LIBS="$MBEDTLS/lib/libmbedtls.a $MBEDTLS/lib/libmbedx509.a $MBEDTLS/lib/libmbedcrypto.a"
OPUS_LIBS="$OPUS/lib/libopusfile.a $OPUS/lib/libopus.a $OPUS/lib/libogg.a"

[[ $# -gt 0 ]] || { echo "usage: le-dev-build NAME..." >&2; exit 2; }
[[ -f $SRC/Makefile && -d $SRC/src ]] || { echo "ERROR: /src is not a LibreEcho-UI checkout" >&2; exit 1; }

# Sync the source into the cached tree. rsync keeps mtimes, so make only
# rebuilds what really changed. The adapter-owned files are excluded here and
# written by the adapter below (only when their adapted content changes).
mkdir -p "$TREE" "$OUT"
rsync -a --delete \
    --exclude /.git --exclude /build --exclude /.le-dev \
    --exclude /src/api.c --exclude /src/ota_v3_health.h \
    --exclude /web/js/app.js --exclude '/init/*.init' \
    "$SRC/" "$TREE/"
python3 /opt/le/apply_platform_adapter.py "$ADAPTER" "$SRC" "$TREE"

binaries=()
want_webui=0
for name in "$@"; do
    case "$name" in
        webui) want_webui=1 ;;
        libreecho-*) binaries+=("$name") ;;
        *) binaries+=("libreecho-$name") ;;
    esac
done

if ((${#binaries[@]})); then
    targets=()
    for b in "${binaries[@]}"; do targets+=("build/$b"); done
    # Same make variables as Platform tools/mt8163-arm32/ui/build_ui_bundle.sh
    # and the Makefile's release target, minus the clean.
    export CPPFLAGS="-I$OPUS/include/opus -I$OPUS/include -I$MBEDTLS/include"
    start=$(date +%s)
    make -C "$TREE" -j"$JOBS" \
        CROSS_COMPILE="$CROSS" CC=gcc \
        ESPHOMED_NOISE=1 ESPHOMED_TLS_LIBS="$TLS_LIBS" \
        WEB_TLS_LIBS="$TLS_LIBS" RADIOD_TLS_LIBS="$TLS_LIBS" \
        RADIOD_OPUS_PREFIX="$OPUS" RADIOD_OPUS_LIBS="$OPUS_LIBS" \
        CFLAGS="-Os -ffunction-sections -fdata-sections" \
        LDFLAGS="-static -Wl,--gc-sections -L$MBEDTLS/lib" \
        "${targets[@]}"
    echo "make: $(( $(date +%s) - start ))s"
    mkdir -p "$OUT/sbin"
    for b in "${binaries[@]}"; do
        path="$TREE/build/$b"
        desc=$(file -b "$path")
        case "$desc" in
            *"ELF 32-bit"*"ARM"*"statically linked"*) ;;
            *) echo "ERROR: $b is not a static ARM32 binary: $desc" >&2; exit 1 ;;
        esac
        install -m 0755 "$path" "$OUT/sbin/$b.tmp"
        "${CROSS}strip" --strip-unneeded "$OUT/sbin/$b.tmp"
        mv -f "$OUT/sbin/$b.tmp" "$OUT/sbin/$b"
        printf '%s  %s\n' "$(sha256sum "$OUT/sbin/$b" | cut -d' ' -f1)" "sbin/$b"
    done
fi

if ((want_webui)); then
    rsync -a --delete "$TREE/web/" "$OUT/web/"
    echo "webui: staged $(find "$OUT/web" -type f | wc -l) files"
fi
