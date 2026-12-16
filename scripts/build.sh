#!/bin/sh
# Builds bin/taptapd (arm64, Android 12+) and the flashable module zip in dist/.
#   ANDROID_NDK_HOME=/path/to/ndk scripts/build.sh
set -eu
cd "$(dirname "$0")/.."
NDK=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
[ -n "$NDK" ] || { echo "set ANDROID_NDK_HOME" >&2; exit 1; }
TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
CC=$TC/aarch64-linux-android31-clang

mkdir -p build
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter \
	-fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE -pie \
	-ffunction-sections -fdata-sections \
	-Wl,--gc-sections -Wl,--as-needed -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack \
	-Wl,-z,max-page-size=16384 -Wl,--build-id=sha1 \
	-o build/taptapd src/taptapd.c -ldl
"$TC/llvm-strip" --strip-all build/taptapd

VERSION=$(sed -n 's/^version=//p' module/module.prop)
rm -rf dist
mkdir -p dist/module/bin
cp -R module/. dist/module/
cp build/taptapd dist/module/bin/taptapd
ZIP=dist/taptap-$VERSION.zip
(cd dist/module && find . -type f | LC_ALL=C sort | zip -q -X -9 -@ "../$(basename "$ZIP")")
(cd dist && sha256sum "$(basename "$ZIP")" > "$(basename "$ZIP").sha256")
ls -l build/taptapd "$ZIP"
