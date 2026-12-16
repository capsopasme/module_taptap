#!/bin/sh
# Tests module/service.sh with a fake daemon: the restart back-off after exit 75, the stop after
# three quick crashes, the stop on exit 0 / 2, and a disabled module. Needs to write
# /dev/taptap_svc.pid (root).
set -eu
cd "$(dirname "$0")/.."
SRC=$PWD/module/service.sh
W=$(mktemp -d -t taptap-svc.XXXXXX)
trap 'rm -rf "$W"; rm -f /dev/taptap_svc.pid' EXIT
mkdir -p "$W/modules/taptap/bin" "$W/shim"
cp "$SRC" "$W/modules/taptap/service.sh"
printf '#!/bin/sh\necho 1\n' >"$W/shim/getprop"
printf '#!/bin/sh\nexit 0\n' >"$W/shim/log"
# the fake daemon: each `daemon` run records its start time and exits with the next code of the queue
cat >"$W/modules/taptap/bin/taptapd" <<EOS
#!/bin/sh
[ "\$1" = daemon ] || exit 0
date +%s.%N >>"$W/starts"
rc=\$(head -n1 "$W/queue")
sed -i 1d "$W/queue"
exit "\${rc:-0}"
EOS
chmod +x "$W/shim/getprop" "$W/shim/log" "$W/modules/taptap/bin/taptapd"

fails=0
pass() { echo "  ok   $1"; }
fail() {
	echo "  FAIL $1"
	fails=$((fails + 1))
}
run() { PATH=$W/shim:$PATH sh "$W/modules/taptap/service.sh"; }
starts() { wc -l <"$W/starts" | tr -d ' '; }
# the gap between start N and start N+1, in tenths of a second
gap() { awk -v n="$1" 'NR>1 && NR-1==n {printf "%d\n", ($1-p)*10} {p=$1}' "$W/starts"; }
fresh() {
	printf '%s\n' "$@" >"$W/queue"
	: >"$W/starts"
	rm -f /dev/taptap_svc.pid
}

echo "exit 75 three times, then 0: back-off 1, 2, 4 s"
fresh 75 75 75 0
rc=0
run || rc=$?
if [ "$rc" = 0 ] && [ "$(starts)" = 4 ]; then pass "ran 4 times, supervisor exits 0"; else fail "ran $(starts) times, exit $rc"; fi
g1=$(gap 1) g2=$(gap 2) g3=$(gap 3)
if [ "$g1" -ge 9 ] && [ "$g1" -le 15 ] && [ "$g2" -ge 19 ] && [ "$g2" -le 25 ] && [ "$g3" -ge 39 ] && [ "$g3" -le 45 ]; then
	pass "gaps $g1 / $g2 / $g3 (tenths of a second)"
else
	fail "gaps $g1 / $g2 / $g3"
fi

echo "three quick crashes: the supervisor gives up"
fresh 1 1 1 1
rc=0
run || rc=$?
if [ "$rc" = 1 ] && [ "$(starts)" = 3 ]; then pass "3 starts, exit 1"; else fail "$(starts) starts, exit $rc"; fi

echo "exit 2 (no sensor on this phone): stop at once"
fresh 2 0
rc=0
run || rc=$?
if [ "$rc" = 0 ] && [ "$(starts)" = 1 ]; then pass "1 start, exit 0"; else fail "$(starts) starts, exit $rc"; fi

echo "a disabled module is not started"
fresh 75 0
touch "$W/modules/taptap/disable"
rc=0
run || rc=$?
if [ "$rc" = 0 ] && [ "$(starts)" = 0 ]; then pass "no start"; else fail "$(starts) starts, exit $rc"; fi

if [ "$fails" -ne 0 ]; then
	echo "service tests: $fails FAILED"
	exit 1
fi
echo "service tests: ok"
