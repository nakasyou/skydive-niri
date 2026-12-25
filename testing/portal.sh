#!/bin/bash
set -eu
if [ "$#" -eq 0 ]; then
  unset DISPLAY WAYLAND_DISPLAY SWAYSOCK PIPEWIRE_REMOTE XAUTHORITY PIPEWIRE_CONFIG_DIR
  export XDG_RUNTIME_DIR=$(mktemp -d)
  export PIPEWIRE_RUNTIME_DIR="$XDG_RUNTIME_DIR" HOME="$XDG_RUNTIME_DIR" XDG_CONFIG_HOME="$XDG_RUNTIME_DIR" XDG_STATE_HOME="$XDG_RUNTIME_DIR" XDG_SESSION_ID=sdn-test
  export WAYLAND_DISPLAY="$XDG_RUNTIME_DIR/missing" SDN_TEST_DIR="$XDG_RUNTIME_DIR"
  dbus-daemon --session --nofork --address="unix:path=$XDG_RUNTIME_DIR/test-bus" &
  bus=$!
  trap 'kill "$bus" 2>/dev/null || true' EXIT
  for i in $(seq 1 60); do test -S "$XDG_RUNTIME_DIR/test-bus" && break; sleep 0.03; done
  export DBUS_SESSION_BUS_ADDRESS="unix:path=$XDG_RUNTIME_DIR/test-bus"
  bash "$0" inner
  exit
fi
test "$HOME" = "$SDN_TEST_DIR" && test "$PIPEWIRE_RUNTIME_DIR" = "$SDN_TEST_DIR" || exit 1
test "$DBUS_SESSION_BUS_ADDRESS" = "unix:path=$SDN_TEST_DIR/test-bus" || exit 1
pipewire > "$XDG_RUNTIME_DIR/pw.log" 2>&1 &
trap 'kill $(jobs -p) 2>/dev/null || true' EXIT
sleep 0.3
"$SDN_BUILD/test-source" &
for i in $(seq 1 80); do
  source_id=$(pw-link -oI | awk '/mock-screen/{print $1; exit}')
  test -n "$source_id" && break
  sleep 0.05
done
node=$(pw-cli list-objects Node | awk '/id [0-9]+,/{id=int($2)} /node.name = "mock-screen"/{print id}')
test -n "$node" && test -n "$source_id" || exit 1
"$SDN_BUILD/test-eis" &
python3 testing/portal.py "$node" >"$XDG_RUNTIME_DIR/mock.log" &
for i in $(seq 1 50); do
  grep -qs ready "$XDG_RUNTIME_DIR/mock.log" && break
  sleep 0.04
done
(
  for i in $(seq 1 200); do
    sink=$(pw-link -iI | awk 'NR==1 {print $1}')
    if test -n "$sink" && ! pw-link -l | grep -q 'integration-test:input'; then
        pw-link "$source_id" "$sink" || true
    fi
    sleep 0.05
  done
) &
"$SDN_BUILD/integration-test" portal || { cat "$XDG_RUNTIME_DIR/mock.log"; exit 1; }
