from pathlib import Path
import tempfile
import subprocess
import time
import sys
from unittest.mock import patch

from skydive import Tray, GLib, Gtk

fake = """
import sys
assert input() == 'start'
if sys.argv[1] == 'fail': sys.exit(1)
print('streaming', flush=True)
for command in sys.stdin:
    if command.strip() == 'stop':
        if sys.argv[1] == 'hang': continue
        sys.exit(0)
    print('muted', flush=True)
"""
children = []
modes = iter(["fail", "ok", "hang", "ok", "ok", "ok"])


def spawn():
    p = subprocess.Popen([sys.executable, "-c", fake, next(modes)], start_new_session=True,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
    children.append(p)
    return p


busy = True
# No real status notifier or fallback icon on the test desktop.
prefs = tempfile.TemporaryDirectory()
preference = Path(prefs.name)
with patch("skydive.Indicator"):
    tray = Tray(spawn, lambda: busy, preference)

def wait(state):
    end = time.monotonic() + 9
    while tray.state != state:
        assert time.monotonic() < end, (state, tray.state)
        GLib.MainContext.default().iteration(False)
        time.sleep(.01)

tray.start()
assert not children and not tray.start_item.get_sensitive()
busy = False
wait("idle")
tray.enabled.set_active(False)
tray.start()
assert tray.state == "disabled" and not children and not tray.start_item.get_sensitive()
tray.enabled.set_active(True)
tray.start_item.activate()
wait("failed")
assert tray.start_item.get_sensitive()
tray.start_item.activate()
tray.start()
wait("streaming")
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
tray.stop()
wait("failed")
assert children[-1].returncode == -9

for _ in range(2):
    tray.start_item.activate()
    wait("streaming")
    tray.stop_item.activate()
    wait("ended")
tray.start()
wait("streaming")
GLib.idle_add(tray.quit)
Gtk.main()
assert all(p.poll() is not None for p in children) and tray.child is None
prefs.cleanup()
print("Busy guard, retry, double start, mute, stop, timeout and quit passed")
