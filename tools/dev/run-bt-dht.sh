#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/dev/run-bt-dht.sh [<ctest name>] [<build dir>] [<more ctest options, e.g. -V>]
#
# [pub-618] review 5. Runs a test of the DHT (tests/bt/fake_dht.h; default the ctest entry bt_dht) for real where
# the test machines' wrapper already runs every test inside unshare -rn: the row's own nested unshare is refused
# there, and the row skips. This makes the namespace the row would make itself (the program's and the askers'
# addresses 10.99.0.1-11 on the loopback, the DHT nodes' 10.100.0.0/15 local to it) and tells the test it is in it
# (MX_BT_DHT_NETNS=1). Nothing leaves the machine; no capability is kept for the test itself.
# From the top of the tree: tools/dev/run-bt-dht.sh bt_dht build/linux
set -eu
name=${1:-bt_dht}
build=${2:-build/linux}
[ $# -gt 2 ] && shift 2 || set --
export QT_QPA_PLATFORM=offscreen MX_BT_DHT_NETNS=1
exec unshare -rn sh -c 'name=$1; shift; ip link set lo up && ip link set lo multicast on \
  && for i in 1 2 3 4 5 6 7 8 9 10 11; do ip addr add 10.99.0.$i/32 dev lo || exit 1; done \
  && ip route add local 10.100.0.0/15 dev lo \
  && exec setpriv --bounding-set=-all --inh-caps=-all nice -n 10 ctest --test-dir "$0" --output-on-failure -R "^$name\$" "$@"' \
  "$build" "$name" "$@"
