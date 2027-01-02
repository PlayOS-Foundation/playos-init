#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# check-license.sh — verify this repository's license files and SPDX headers (Sprint 154).
set -euo pipefail
cd "$(dirname "$0")/.."
fail=0
err() { echo "license-check: $*" >&2; fail=1; }

[ -f LICENSE ] || err "missing LICENSE"
[ -f NOTICE ] || err "missing NOTICE"
[ "$(grep -c 'Permission is hereby granted, free of charge' LICENSE || true)" -gt 0 ] || err "LICENSE is not MIT"

exts='\.c$|\.h$|\.go$|\.py$|\.sh$|\.cpp$|\.hpp$|\.js$|\.mjs$|\.css$|\.html$'
exclude=''
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    list="$(git ls-files)"
else
    list="$(find . -type f | sed 's|^\./||')"
fi
while IFS= read -r f; do
    [ -n "$f" ] || continue
    printf '%s\n' "$f" | grep -Eq "$exts" || continue
    if [ -n "$exclude" ] && printf '%s\n' "$f" | grep -Eq "$exclude"; then continue; fi
    [ -f "$f" ] || continue
    if ! grep -q 'SPDX-License-Identifier' "$f"; then
        err "missing SPDX header: $f"
        continue
    fi
    grep -q 'SPDX-License-Identifier: MIT' "$f" || err "expected SPDX MIT: $f"
done <<< "$list"

if [ "$fail" -ne 0 ]; then
    echo "license-check: FAILED" >&2
    exit 1
fi
echo "license-check: OK"
