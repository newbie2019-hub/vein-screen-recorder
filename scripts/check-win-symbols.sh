#!/bin/sh
# Checks that every C function the Blood code binds (`= "vein_..."` in an `extern service`) is
# defined in the Windows C sources listed in package.blood, so a feature added with only a
# macOS shim shows up here and not as a link error on Windows. Add what's missing to
# stubs_win.c (or a real *_win.c). Runs anywhere: it only reads the sources.
set -eu
cd "$(dirname "$0")/.."
srcs=$(sed -n '/windows: Link/,/}/p' package.blood | grep c_sources | grep -o '"[^"]*"' | tr -d '"')
missing=0
for sym in $(grep -ho '= "vein_[a-z0-9_]*"' ./*.blood | grep -o 'vein_[a-z0-9_]*' | sort -u); do
    # shellcheck disable=SC2086
    if ! grep -qE "^[A-Za-z_][A-Za-z0-9_ ]*[ *]$sym\(" $srcs; then
        echo "missing on Windows: $sym ($(grep -l "\"$sym\"" ./*.blood | tr '\n' ' '))"
        missing=1
    fi
done
[ "$missing" = 0 ] && echo "ok: every vein_* function Blood binds is defined in: $(echo $srcs)"
exit "$missing"
