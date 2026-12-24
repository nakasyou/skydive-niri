#!/usr/bin/env python3
"""KDE tray for a single private Skydive worker."""
import argparse
import fcntl
import gettext
import math
import os
from pathlib import Path
import signal
import subprocess
import time

import gi
gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, GLib, Gtk

try:
    from gi.repository import GLibUnix
    add_signal = GLibUnix.signal_add
except ImportError:
    add_signal = GLib.unix_signal_add

try:
    gi.require_version("AyatanaAppIndicator3", "0.1")
    from gi.repository import AyatanaAppIndicator3 as Indicator
except (ImportError, ValueError):
    gi.require_version("AppIndicator3", "0.1")
    from gi.repository import AppIndicator3 as Indicator

ROOT = Path(__file__).resolve().parents[1]
NAME = "skydive-niri-voice"
ICON = str(ROOT / "tray/parachute.png")
_ = gettext.translation("skydive-niri", ROOT / "locale", fallback=True).gettext
PRESETS = {
    0.25: _("Low"), 0.375: _("Medium"), 0.5: _("High"),
    0.625: _("Extra high"), 0.75: _("Max"), 1.0: _("Native"),
}
STATUS = {
    "disabled": _("Disabled · Bun off"),
    "idle": _("Idle · microphone off"),
    "busy": _("Another Skydive session is running"),
    "opening": _("Connecting…"),
    "waiting": _("Connected · no recent mic packets"),
    "streaming": _("Connected · mic streaming"),
    "muted": _("Connected · mic off"),
    "closing": _("Stopping…"),
    "failed": _("Session failed · retry Start voice"),
    "ended": _("Session ended · microphone off"),
}


def logical_size(display):
    # Wayland monitor geometry already includes rotation and fractional scaling.
    # XWayland may present a virtual desktop rather than the portal outputs.
    if not display or display.__gtype__.name != "GdkWaylandDisplay" or display.get_n_monitors() != 1:
        return None
    monitor = display.get_monitor(0)
    if monitor:
        rect = monitor.get_geometry()
        if rect.width >= 2 and rect.height >= 2:
            return rect.width, rect.height
    return None


def choices(size):
    if not size:
        return {scale: f"{label} · {scale:g}×" for scale, label in PRESETS.items() if scale < 1}

    edge = max(size)
    modes = {}
    pixels = 3840 * 1080
    upper = min(1, 3840 / edge, math.sqrt(pixels / math.prod(size)))
    lower = 1 if edge <= 1920 else max(1280 / edge, 360 / min(size))
    seen = set()
    for scale, label in PRESETS.items():
        if (lower >= 1 and upper == 1 and scale != 1) or (upper < 1 and scale == 1):
            continue
        factor = min(upper, max(scale, lower))
        # Match the encoder's nearest-even rounding, including half ties.
        w, h = (min(side & ~1, max(2, 2 * int(side * factor / 2 + 0.5))) for side in size)
        if w * h > pixels:
            if w >= h:
                h = (pixels // w) & ~1
            else:
                w = (pixels // h) & ~1
        if (w, h) in seen:
            continue
        seen.add((w, h))
        ratio = f"{scale:g}" if factor == scale else f"≈{factor:.4f}".rstrip("0")
        modes[scale] = f"{label} · {ratio}× ({w}×{h})"
    return modes


def other_session():
    helper = str(ROOT / "native/desktop/skydive-native")
    for exe in Path("/proc").glob("[0-9]*/exe"):
        try:
            if os.readlink(exe).removesuffix(" (deleted)") == helper:
                return True
        except OSError:
            pass
    return False


def launch(scale, bun="bun"):
    if scale not in PRESETS:
        raise ValueError("Invalid video scale")
    state = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local/state") / "skydive-niri"
    state.mkdir(mode=0o700, parents=True, exist_ok=True)
    db = state / "voice.sqlite3"
    return subprocess.Popen(
        [bun, "tray/voice.ts"], cwd=ROOT, start_new_session=True,
        env=dict(os.environ, SDN_HISTORY_DB=str(db), SDN_VIDEO_SCALE=str(scale)), bufsize=0,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)


REVIEW_STATUS = {
    b"review-queued": _("Review queued until idle"),
    b"review-sent": _("Review requested"),
    b"review-empty": _("No previous tasks"),
    b"review-failed": _("Review request failed"),
    b"review-cancelled": _("Review cancelled"),
}


class Tray:
    def __init__(self, spawn=launch, busy=other_session, preference=None):
        self.spawn, self.busy = spawn, busy
        self.child = self.state = self.deadline = None
        self.quitting = False
        self.check_at = 0
        self.menu = Gtk.Menu()

        def item(label, action=None):
            entry = Gtk.MenuItem.new_with_label(label)
            if action:
                entry.connect("activate", lambda _: action())
            else:
                entry.set_sensitive(False)
            self.menu.append(entry)
            return entry

        self.info = item("Skydive Voice")
        self.enabled = Gtk.CheckMenuItem.new_with_label(_("Enable voice sessions"))
        self.enabled.set_active(True)
        self.enabled.connect("toggled", self.toggle_enabled)
        self.menu.append(self.enabled)
        self.menu.append(Gtk.SeparatorMenuItem())
        self.detail = item(_("Resolution for next start"))
        self.preferred = 0.25
        self.modes = {}
        self.presets = {}
        group = None
        for scale in PRESETS:
            button = Gtk.RadioMenuItem.new_with_label(group, "")
            button.connect("toggled", self.select, scale)
            group = button.get_group()
            self.presets[scale] = button
            self.menu.append(button)
        self.presets[0.25].set_active(True)
        self.menu.append(Gtk.SeparatorMenuItem())
        self.start_item = item(_("Start voice"), self.start)
        self.mic = item(_("Mute microphone"), lambda: self.send("mic"))
        self.stop_item = item(_("Stop session"), self.stop)
        self.menu.append(Gtk.SeparatorMenuItem())
        self.preference = preference or Path(GLib.get_user_config_dir()) / "skydive-niri/auto-review"
        self.auto = Gtk.CheckMenuItem.new_with_label(_("Review previous tasks on startup"))
        self.auto.set_active(self.preference.is_file())
        self.auto.connect("toggled", self.toggle_review)
        self.menu.append(self.auto)
        self.review = item(_("Review previous tasks now"), lambda: self.send("review"))
        self.review_info = item("")
        self.menu.append(Gtk.SeparatorMenuItem())
        item(_("Quit"), self.quit)
        self.menu.show_all()
        self.review_info.hide()
        self.refresh_modes()
        self.icon = Indicator.Indicator.new(NAME, ICON, Indicator.IndicatorCategory.APPLICATION_STATUS)
        self.icon.set_menu(self.menu)
        self.show("busy" if busy() else "idle")
        self.icon.set_status(Indicator.IndicatorStatus.ACTIVE)
        self.timer = GLib.timeout_add(250, self.tick)

    def select(self, button, scale):
        if button.get_active():
            self.preferred = scale
            self.update_detail()

    def update_detail(self):
        for scale, label in self.modes.items():
            if self.presets[scale].get_active():
                self.detail.set_label(_("Next start") + " · " + label)
                break

    def toggle_review(self, button):
        enabled = button.get_active()
        try:
            if enabled:
                self.preference.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                self.preference.touch(mode=0o600)
            else:
                self.preference.unlink(missing_ok=True)
        except OSError:
            self.review_info.set_label(_("Could not save review preference"))
            self.review_info.show()
        self.send("auto" if enabled else "cancel")

    def toggle_enabled(self, button):
        if not button.get_active():
            if self.child:
                self.stop()
            else:
                self.show("disabled")
        elif not self.child:
            self.check_at = 0
            self.show("busy" if self.busy() else "idle")

    def refresh_modes(self):
        modes = choices(logical_size(Gdk.Display.get_default()))
        if modes == self.modes:
            return
        self.modes = modes
        # A temporarily smaller display must not erase the user's preference.
        preferred = self.preferred
        for scale, button in self.presets.items():
            button.set_visible(scale in modes)
            if scale in modes:
                button.set_label(PRESETS[scale])
                button.set_sensitive(len(modes) > 1)
        selected = max((key for key in modes if key <= preferred), default=min(modes))
        self.presets[selected].set_active(True)
        self.preferred = preferred
        self.update_detail()

    def show(self, state):
        if not self.child and not self.enabled.get_active():
            state = "disabled"
        if state == self.state:
            return
        self.state = state
        label = STATUS[state]
        if self.child:
            label += " · " + self.modes[self.active_scale]
        self.info.set_label(label)
        self.icon.set_title("Skydive Voice — " + label)
        icon = {"disabled": "system-shutdown", "streaming": "media-record", "muted": "microphone-sensitivity-muted",
                "waiting": "dialog-warning", "failed": "dialog-error",
                "opening": "network-connect"}.get(state, ICON)
        self.icon.set_icon_full(icon, label)
        self.start_item.set_sensitive(not self.child and state not in ("busy", "disabled"))
        self.review.set_sensitive(state in ("muted", "streaming", "waiting"))
        if not self.child:
            self.review_info.hide()
        self.mic.set_sensitive(state in ("muted", "streaming", "waiting"))
        self.mic.set_label(_("Unmute microphone") if state == "muted" else _("Mute microphone"))
        self.stop_item.set_sensitive(bool(self.child) and state != "closing")

    def start(self):
        if self.child or self.quitting or not self.enabled.get_active():
            return
        if self.busy():
            self.show("busy")
            return
        try:
            self.refresh_modes()
            self.active_scale = next(scale for scale, button in self.presets.items() if button.get_active())
            self.child = self.spawn(self.active_scale)
        except OSError:
            self.show("failed")
            return
        os.set_blocking(self.child.stdout.fileno(), False)
        self.buffer = b""
        self.last = time.monotonic()
        self.show("opening")
        self.send("start")
        if self.auto.get_active():
            self.send("auto")

    def send(self, command):
        if self.child and not self.deadline:
            try:
                self.child.stdin.write((command + "\n").encode())
            except OSError:
                self.closing()

    def closing(self):
        if not self.deadline:
            self.deadline = time.monotonic() + 6
            self.show("closing")

    def stop(self):
        if self.child and not self.deadline:
            self.send("stop")
            self.closing()

    def quit(self):
        self.quitting = True
        if self.child:
            self.stop()
        else:
            Gtk.main_quit()

    def tick(self):
        p = self.child
        if not p:
            if time.monotonic() < self.check_at:
                return True
            self.check_at = time.monotonic() + 3
            self.refresh_modes()
            if not self.enabled.get_active():
                return True
            if self.busy():
                self.show("busy")
            elif self.state == "busy":
                self.show("idle")
            return True
        now = time.monotonic()
        self.buffer += p.stdout.read(4096) or b""
        while b"\n" in self.buffer:
            line, self.buffer = self.buffer.split(b"\n", 1)
            if self.deadline:
                continue
            if line == b"closing":
                self.closing()
            elif line in REVIEW_STATUS:
                self.review_info.set_label(REVIEW_STATUS[line])
                self.review_info.show()
            elif line in (b"muted", b"streaming", b"waiting"):
                self.last = now
                self.show(line.decode())
        if self.state == "streaming" and now - self.last > 3:
            self.show("waiting")
        result = p.poll()
        if result is not None or (self.deadline and now > self.deadline):
            # Only our isolated process group. Reap stragglers after a crash or timeout.
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            if result is None:
                return True
            p.stdin.close()
            p.stdout.close()
            self.child = self.deadline = None
            self.refresh_modes()
            self.show("failed" if result else "ended")
            if self.quitting:
                Gtk.main_quit()
                return False
        return True


if __name__ == "__main__":
    os.umask(0o077)
    lock = open(Path(GLib.get_user_runtime_dir()) / (NAME + ".lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit
    GLib.set_application_name("Skydive Voice")
    parser = argparse.ArgumentParser()
    parser.add_argument("--bun", default="bun")
    args = parser.parse_args()
    tray = Tray(spawn=lambda scale: launch(scale, args.bun))
    for sig in (signal.SIGINT, signal.SIGTERM):
        add_signal(GLib.PRIORITY_DEFAULT, sig, tray.quit)
    Gtk.main()
