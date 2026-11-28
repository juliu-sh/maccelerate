#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/maccelerate-overlay-shortcut-tests.XXXXXX")
trap 'rm -rf "$test_dir"' EXIT
clang -std=c11 -Wall -Wextra -Werror -Wno-unused-function -I Sources/ISS \
  diagnostics/test_overlay_shortcut.c Sources/ISS/event_serialize.c \
  -framework ApplicationServices -framework CoreFoundation -framework IOKit \
  -o "$test_dir/overlay-shortcut"
for natural in 0 1; do
  ISS_NATURAL_SCROLLING=$natural "$test_dir/overlay-shortcut" 1
  ISS_NATURAL_SCROLLING=$natural "$test_dir/overlay-shortcut" 0
done
