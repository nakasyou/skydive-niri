"""Run with dbus-run-session -- python3 -B tray/test_controls.py. No Skydive worker."""
from pathlib import Path
import tempfile
import subprocess
import sys
import time
from types import SimpleNamespace
from unittest.mock import patch

from skydive import Tray, GLib, Gtk, choices, logical_size, PRESETS

fake = """
import sys
assert input() == 'start'
if sys.argv[1] == 'fail': sys.exit(1)
print('streaming', flush=True)
for command in sys.stdin:
    if command.strip() == 'stop':
        if sys.argv[1] == 'hang': continue
        sys.exit(0)
    if command.strip() in ('auto', 'review'):
        print('review-sent', flush=True)
    elif command.strip() == 'cancel':
        print('review-cancelled', flush=True)
    else:
        print('muted', flush=True)
"""
children = []
modes = iter(["fail", "ok", "hang", "ok", "ok", "ok"])
scales = []


def spawn(scale):
    scales.append(scale)
    p = subprocess.Popen([sys.executable, "-c", fake, next(modes)], start_new_session=True,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
    children.append(p)
    return p


def display(*sizes):
    return SimpleNamespace(
        __gtype__=SimpleNamespace(name="GdkWaylandDisplay"),
        get_n_monitors=lambda: len(sizes),
        get_monitor=lambda i: SimpleNamespace(get_geometry=lambda: SimpleNamespace(
            width=sizes[i][0], height=sizes[i][1])),
    )


assert logical_size(None) is None
assert logical_size(display()) is None
assert logical_size(display((1920, 1080), (2560, 1440))) is None
assert logical_size(display((5297, 1490))) == (5297, 1490)
assert list(choices(None)) == [0.25, 0.375, 0.5, 0.625, 0.75]
wide = choices((5297, 1490))
for scale, dims in [(0.25, "1324×372"), (0.375, "1986×558"), (0.5, "2648×746"),
                    (0.625, "3310×932"), (0.75, "3840×1080")]:
    assert dims in wide[scale]
assert "746×2648" in choices((1490, 5297))[0.5]
assert "1× (1278×718)" in choices((1279, 719))[1.0]
assert list(choices((1080, 1920))) == [1.0]
assert list(choices((1440, 2560))) == [0.25, 0.625, 0.75, 1.0]
assert "1920×1080" in choices((3840, 2160))[0.5]
assert "1280×800" in choices((2560, 1600))[0.25]
assert "1440×360" in choices((4000, 1000))[0.25]
for size in [(3840, 2160), (4096, 3072), (4000, 4000), (2160, 7680), (7680, 2160),
             (3840, 1080), (1921, 1080), (1920, 1080), (3841, 1080), (3840, 1081)]:
    dims = [tuple(map(int, value.split("(")[1][:-1].split("×"))) for value in choices(size).values()]
    assert len(dims) == len(set(dims)) > 0
    for w, h in dims:
        assert w <= size[0] and h <= size[1] and max(w, h) <= 3840 and w*h <= 3840*1080
        assert not (w%2 or h%2) and abs(w*size[1] - h*size[0]) <= 3*max(size)

busy = True
# No real status notifier or fallback icon on the test desktop.
geometry = patch("skydive.logical_size", return_value=None).start()
prefs = tempfile.TemporaryDirectory()
preference = Path(prefs.name) / "auto-review"
with patch("skydive.Indicator"):
    tray = Tray(spawn, lambda: busy, preference)
assert not tray.auto.get_active() and not tray.review.get_sensitive()

def review_label(label):
    end = time.monotonic() + 3
    while tray.review_info.get_label() != label or not tray.review_info.get_visible():
        assert time.monotonic() < end
        GLib.MainContext.default().iteration(False)
        time.sleep(.01)


def wait(state):
    end = time.monotonic() + 9
    while tray.state != state:
        assert time.monotonic() < end, (state, tray.state)
        GLib.MainContext.default().iteration(False)
        time.sleep(.01)

tray.presets[0.625].activate()
for size in [(1024, 768), (1280, 720), (1920, 1080), None]:
    geometry.return_value = size
    tray.refresh_modes()
    scale = 1.0 if size else 0.625
    assert tray.presets[scale].get_active()
    assert [n for n, b in tray.presets.items() if b.get_visible()] == list(choices(size))
    assert tray.presets[scale].get_sensitive() == (size is None)
    if size:
        assert f"{size[0]}×{size[1]}" in tray.detail.get_label()
        assert tray.presets[scale].get_label() == "Native"
tray.presets[0.25].activate()
tray.start()
assert not children and not tray.start_item.get_sensitive()
busy = False
wait("idle")
tray.enabled.set_active(False)
tray.start()
assert tray.state == "disabled" and not children and not tray.start_item.get_sensitive()
assert tray.presets[0.375].get_label() == "Medium"
tray.enabled.set_active(True)
tray.start_item.activate()
wait("failed")
assert tray.start_item.get_sensitive() and scales == [0.25]
tray.presets[0.5].activate()
tray.start_item.activate()
tray.start()
wait("streaming")
assert tray.review.get_sensitive() and not tray.review_info.get_visible()
tray.review.activate()
review_label("Review requested")
assert not preference.exists()
tray.review_info.hide()
tray.auto.set_active(True)
review_label("Review requested")
assert preference.is_file()
assert len(children) == 2 and scales == [0.25, 0.5]
tray.presets[0.625].activate()
assert tray.active_scale == 0.5 and tray.presets[0.625].get_active()
tray.mic.activate()
wait("muted")
tray.enabled.set_active(False)
tray.stop()
wait("disabled")
assert tray.child is None and children[-1].poll() == 0
tray.enabled.set_active(True)
assert tray.state == "idle" and tray.child is None
tray.start_item.activate()
wait("streaming")
review_label("Review requested")
tray.auto.set_active(False)
review_label("Review cancelled")
assert not preference.exists()
tray.stop()
wait("failed")
assert children[-1].returncode == -9
for scale in (0.375, 0.75):
    tray.presets[scale].activate()
    tray.start_item.activate()
    wait("streaming")
    assert tray.active_scale == scale and scales[-1] == scale
    tray.stop_item.activate()
    wait("ended")
tray.presets[0.25].activate()
tray.start()
wait("streaming")
assert scales == [0.25, 0.5, 0.625, 0.375, 0.75, 0.25]
GLib.idle_add(tray.quit)
Gtk.main()
assert all(p.poll() is not None for p in children) and tray.child is None
prefs.cleanup()
print("Busy guard, retry, double start, mute, stop, timeout and quit passed")
