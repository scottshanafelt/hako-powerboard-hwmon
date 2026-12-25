#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build the driver's power maths in userspace and check it against known-good
# values. Needs only a C compiler, so it runs on macOS and in CI.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -I"$here/shim" \
    -fsanitize=undefined -fno-sanitize-recover \
    -o "$out/power_test" "$here/power_test.c" "$here/../src/hako_power.c"
"$out/power_test" "$here/power_vectors.csv"
