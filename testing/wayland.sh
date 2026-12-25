#!/bin/bash
set -eu
ulimit -c 0
unset DISPLAY WAYLAND_DISPLAY SWAYSOCK XAUTHORITY I3SOCK SDN_AI_SEAT SDN_OUTPUT
export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
XDG_RUNTIME_DIR=$(mktemp -d)
export XDG_RUNTIME_DIR SDN_TEST_DIR="$XDG_RUNTIME_DIR"
export DBUS_SESSION_BUS_ADDRESS=unix:path=$XDG_RUNTIME_DIR/absent
export XDG_SESSION_TYPE=wayland XDG_SESSION_ID=sdn-test
xwayland=disable
if [ "${1:-}" = xwayland ]; then xwayland=force; fi
printf '%s\n' "xwayland $xwayland" 'output * mode 1280x720' 'seat seat0 fallback true' 'seat sdn-ai fallback false' > "$XDG_RUNTIME_DIR/config"
if [ "${1:-}" = "scaled" ]; then
    export WLR_HEADLESS_OUTPUTS=2 SDN_OUTPUT=HEADLESS-2
    printf '%s\n' 'output HEADLESS-1 pos 0 0' 'output HEADLESS-2 mode 2560x1440 scale 2 pos 1280 0' >> "$XDG_RUNTIME_DIR/config"
fi
sway -c "$XDG_RUNTIME_DIR/config" >"$XDG_RUNTIME_DIR/log" 2>&1 &
pid=$!
cleanup() {
    status=$?
    if [ "$status" -ne 0 ]; then tail -14 "$XDG_RUNTIME_DIR/log"; fi
    for job in $(jobs -p); do
        if [ "$job" != "$pid" ]; then kill "$job" 2>/dev/null || true; fi
    done
    kill "$pid" 2>/dev/null || true
}
trap cleanup EXIT
for i in $(seq 1 60); do test -S "$XDG_RUNTIME_DIR/wayland-1" && break; sleep 0.04; done
WAYLAND_DISPLAY=$(find "$XDG_RUNTIME_DIR" -name 'wayland-*' -type s -printf '%f' | head -1)
SWAYSOCK=$(find "$XDG_RUNTIME_DIR" -name 'sway-ipc*' -type s | head -1)
export WAYLAND_DISPLAY SWAYSOCK
test -n "$SWAYSOCK" && test -n "$WAYLAND_DISPLAY" || exit 1
if [ "$xwayland" = force ]; then
    swaymsg -q exec 'printenv DISPLAY > "$SDN_TEST_DIR/display"'
    for i in $(seq 1 80); do test -s "$SDN_TEST_DIR/display" && break; sleep 0.04; done
    read -r DISPLAY < "$SDN_TEST_DIR/display"
    test -n "$DISPLAY"
    export DISPLAY SDN_TEST_XWAYLAND=1
fi
"$SDN_BUILD/test-seat" &
if [ "${1:-}" = "scaled" ]; then
    swaymsg -q focus output HEADLESS-2
fi
export GDK_BACKEND=wayland
"$SDN_BUILD/test-target" Left > "$XDG_RUNTIME_DIR/Left" &
"$SDN_BUILD/test-target" Right > "$XDG_RUNTIME_DIR/Right" &
"$SDN_BUILD/integration-test" wayland
