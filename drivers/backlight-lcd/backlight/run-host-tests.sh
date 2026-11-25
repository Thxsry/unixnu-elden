#!/bin/sh
set -eu

cd "$(dirname "$0")"
bl_test=$(mktemp "$PWD/.host-test.XXXXXX")
trap 'unlink "$bl_test"' EXIT

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -pedantic -O1 \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    Backlight.c Aw99706.c Platform.c GeniI2c.c TestBacklight.c -o "$bl_test"
"$bl_test"
