#!/bin/sh
# Host tests (Linux, any C compiler with sanitizers): config, app specs, log ring, quiet hours,
# screen rule, touch region. Needs ANDROID_NDK_HOME only for <android/sensor.h>.
set -eu
cd "$(dirname "$0")/.."
NDK=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
[ -n "$NDK" ] || { echo "set ANDROID_NDK_HOME (for <android/sensor.h>)" >&2; exit 1; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/inc/android"
for h in looper.h sensor.h; do
	cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/android/$h" "$T/inc/android/"
done
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
	-Wno-nullability-completeness -Wno-unknown-attributes -Wno-format-truncation \
	-fsanitize=address,undefined -fno-sanitize-recover=all \
	'-D__INTRODUCED_IN(x)=' '-D__DEPRECATED_IN(x,...)=' '-D__REMOVED_IN(x,...)=' \
	-DDATA_DIR="\"$T\"" -I "$T/inc" -o "$T/host_test" tests/host_test.c -ldl
ASAN_OPTIONS=detect_leaks=0 "$T/host_test"
