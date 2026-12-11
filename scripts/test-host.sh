#!/bin/sh
# Host tests (Linux, any C compiler): config, touch region, JSON helpers.
set -eu
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
	-DDATA_DIR="\"$T\"" -o "$T/host_test" tests/host_test.c src/config.c src/touch.c src/log.c
"$T/host_test"
