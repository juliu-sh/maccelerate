#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
# Existing expectations use the historical macOS 27 sign (natural scrolling off).
export ISS_NATURAL_SCROLLING="${ISS_NATURAL_SCROLLING:-0}"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/maccelerate-async-tests.XXXXXX")
trap 'rm -rf "$test_dir"' EXIT
flags=(-std=c11 -Wall -Wextra -Werror -Wno-pointer-bool-conversion -Wno-ignored-attributes -Wno-unused-function)
frameworks=(-framework ApplicationServices -framework CoreFoundation -framework IOKit)
clang "${flags[@]}" diagnostics/test_async_switch.c Sources/ISS/event_serialize.c "${frameworks[@]}" -o "$test_dir/async"
"$test_dir/async"
clang "${flags[@]}" -DLEGACY_TRACE diagnostics/test_async_switch.c Sources/ISS/event_serialize.c "${frameworks[@]}" -o "$test_dir/legacy"
"$test_dir/legacy" > "$test_dir/legacy.txt"
diff -u diagnostics/macos26-baseline.txt "$test_dir/legacy.txt"
echo 'PASS: macOS 26 event trace, return values and callbacks match the preserved baseline'
