#!/bin/sh
# MirrorLink over a real network, without a car and without root: the phone
# side (examples/minimal-mirrorlink with --network: interface address + DHCP
# server, as the root helper does on the USB network) and the scripted head
# unit (tools/fake_ml_hu.py: DHCP client, SSDP search, UPnP, VNC) in two
# network namespaces joined by a veth pair.
#
#   tools/mirrorlink-netns-test.sh [build-dir] [extra fake_ml_hu.py arguments]
#
# Needs unprivileged user namespaces (unshare -Urn), iproute2 and python3.
set -eu

BUILD=${1:-build}
[ $# -gt 0 ] && shift
PHONE_BIN="$BUILD/examples/minimal-mirrorlink/carfish-minimal-mirrorlink"
HERE=$(dirname "$0")

if [ ! -x "$PHONE_BIN" ]; then
    echo "no $PHONE_BIN: build with CARFISHLIB_EXAMPLES and CARFISHLIB_SYSTEM" >&2
    exit 2
fi
if [ "${MIRRORLINK_NETNS:-}" != inside ]; then
    # Root inside a new user + network namespace: nothing on the machine changes.
    MIRRORLINK_NETNS=inside exec unshare -Urn "$0" "$BUILD" "$@"
fi

OUT=$(mktemp -d)
trap 'kill $PHONE $CAR 2>/dev/null || true' EXIT
ip link set lo up
ip link add mlphone type veth peer name mlcar
unshare -n sleep 300 &
CAR=$!
sleep 0.3
ip link set mlcar netns "$CAR"

"$PHONE_BIN" --network mlphone > "$OUT/phone.log" 2>&1 &
PHONE=$!
sleep 0.5

status=0
nsenter -t "$CAR" -n sh -c "ip link set lo up && ip link set mlcar up && \
    exec python3 '$HERE/fake_ml_hu.py' --interface mlcar --dhcp --screenshot '$OUT/screen.png' $*" || status=$?

sleep 0.3
echo "--- phone side log ($OUT/phone.log)"
cat "$OUT/phone.log"
echo "--- screenshot: $OUT/screen.png"
exit $status
