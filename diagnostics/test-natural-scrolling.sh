#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/maccelerate-natural-tests.XXXXXX")
trap 'rm -rf "$test_dir"' EXIT
clang -std=c11 -Wall -Wextra -Werror -I Sources/ISS -Wno-pointer-bool-conversion \
  -Wno-ignored-attributes -Wno-unused-function \
  -Dsysctlbyname=fixture_sysctlbyname \
  diagnostics/test_natural_scrolling.c Sources/ISS/event_serialize.c \
  -framework ApplicationServices -framework CoreFoundation -framework IOKit \
  -o "$test_dir/natural"
for version in 27.2.1 27.2 28.0 26.7.2 13.0; do
  for natural in 0 1; do
    "$test_dir/natural" "$version" "$natural"
  done
done
