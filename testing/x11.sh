#!/bin/bash
set -eu
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY SDN_OUTPUT
dir=$(mktemp -d)
"${XVFB:-Xvfb}" -displayfd 1 -screen 0 800x600x24 -nolisten tcp "$@" > "$dir/display" &
pid=$!
demo=
cleanup() {
  if test -n "$demo"; then kill "$demo" 2>/dev/null || true; fi
  kill "$pid" 2>/dev/null || true
}
trap cleanup EXIT
for i in $(seq 1 80); do test -s "$dir/display" && break; sleep 0.05; done
read -r num < "$dir/display"
[[ "$num" =~ ^[0-9]+$ ]] && kill -0 "$pid" || exit 1
export DISPLAY=":$num" XDG_SESSION_TYPE=x11 GTK_IM_MODULE=gtk-im-context-simple SDN_TEST_DIR="$num"
for arg in --repl test; do
  if HOME=/nonexistent "$SDN_BUILD/skydive-linux" --input libei "$arg" 2>"$dir/error"; then exit 1; fi
  grep -q 'input.*unavailable' "$dir/error"
done
"$SDN_BUILD/integration-test" x11

# The actual GTK window belongs to the client, including in the offline demo.
HOME="$dir" "$SDN_BUILD/skydive-linux" --overlay-demo --overlay x11 &
demo=$!
window=$(timeout 4 xdotool search --sync --onlyvisible --name '^sdn-controls$' | head -1)
test -n "$window" && test "$(xdotool getwindowpid "$window")" = "$demo" || exit 1
kill -INT "$demo"
wait "$demo"
demo=
