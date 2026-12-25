#!/usr/bin/env python3
"""KDE tray for a single private Skydive worker."""
import argparse
import fcntl
import gettext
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
NAME = "skydive-niri-toolbar"
ICON = str(ROOT / "toolbar/parachute.png")
_ = gettext.translation("skydive-niri", ROOT / "locale", fallback=True).gettext
STATUS = {
    "permission": _("Waiting for desktop permission…"),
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


def other_session():
    helper = str(ROOT / "native/desktop/skydive-native")
    for exe in Path("/proc").glob("[0-9]*/exe"):
        try:
            if os.readlink(exe).removesuffix(" (deleted)") == helper:
                return True
        except OSError:
            pass
    return False


def launch(bun="bun", grant=None):
    fds, extra = (), {}
    if grant:
        fds, streams = grant
        extra = dict(SDN_TRAY_FDS=",".join(map(str, fds)), SDN_TRAY_STREAMS=streams)
    return subprocess.Popen(
        [bun, "toolbar/voice.ts"], cwd=ROOT, start_new_session=True,
        env=dict(os.environ, SDN_EXTERNAL_BAR="1", **extra),
        pass_fds=fds, bufsize=0,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)


class Tray:
    def __init__(self, spawn=launch, busy=other_session, config=None):
        self.spawn, self.busy = spawn, busy
        self.child = self.state = self.deadline = None
        self.bar = self.idle_request = None
        self.working = False
        self.heartbeat = 0.
        self.access = None
        self.authorizing = False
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

        self.info = item("Skydive Toolbar")
        self.visible = Gtk.CheckMenuItem.new_with_label("Show floating bar")
        self.visible.set_active(True)
        self.visible.connect("toggled", lambda b: self.bar and self.bar.set_visible(b.get_active()))
        self.menu.append(self.visible)
        self.enabled = Gtk.CheckMenuItem.new_with_label("Enable sessions")
        self.enabled.set_active(True)
        self.enabled.connect("toggled", self.toggle_enabled)
        self.menu.append(self.enabled)
        self.menu.append(Gtk.SeparatorMenuItem())
        self.connect_item = item("Connect to Skydive · text", lambda: self.start(False))
        self.start_item = item("Start voice", self.start)
        self.mic = item(_("Mute microphone"), lambda: self.send("mic"))
        self.stop_item = item(_("Stop session"), self.stop)
        self.menu.append(Gtk.SeparatorMenuItem())
        self.config = config or Path(GLib.get_user_config_dir()) / "skydive-niri"
        self.warning_info = item("")
        self.menu.append(Gtk.SeparatorMenuItem())
        item(_("Quit"), self.quit)
        self.menu.show_all()
        self.warning_info.hide()
        self.icon = Indicator.Indicator.new(NAME, ICON, Indicator.IndicatorCategory.APPLICATION_STATUS)
        self.icon.set_menu(self.menu)
        self.show("busy" if busy() else "idle")
        self.icon.set_status(Indicator.IndicatorStatus.ACTIVE)
        self.timer = GLib.timeout_add(250, self.tick)

    def toggle_enabled(self, button):
        if not button.get_active():
            if self.access:
                self.access.forget()
            if self.child:
                self.stop()
            else:
                self.show("disabled")
        elif not self.child:
            self.check_at = 0
            self.show("busy" if self.busy() else "idle")

    def show(self, state):
        if not self.child and not self.enabled.get_active():
            state = "disabled"
        if state == self.state:
            return
        self.state = state
        label = STATUS[state]
        self.info.set_label(label)
        self.icon.set_title("Skydive Toolbar — " + label)
        icon = {"disabled": "system-shutdown", "streaming": "media-record", "muted": "microphone-sensitivity-muted",
                "waiting": "dialog-warning", "failed": "dialog-error",
                "opening": "network-connect"}.get(state, ICON)
        self.icon.set_icon_full(icon, label)
        self.start_item.set_sensitive(not self.child and state not in ("busy", "disabled", "opening", "permission"))
        self.connect_item.set_sensitive(self.start_item.get_sensitive())
        if not self.child:
            self.warning_info.hide()
        self.mic.set_sensitive(state in ("muted", "streaming", "waiting"))
        self.mic.set_label(_("Unmute microphone") if state == "muted" else _("Mute microphone"))
        self.stop_item.set_sensitive(bool(self.child) and state != "closing")

    def prepare_access(self):
        if self.child or self.quitting or not self.enabled.get_active() or self.busy():
            return False
        from desktop_access import DesktopAccess
        access = DesktopAccess(self.stop)
        if not access.supported():
            return False
        self.access = access
        self.authorizing = True
        self.show("permission")
        try:
            access.prepare()
            self.show("idle")
            if access.token:
                self.info.set_label(_("Idle · desktop approved until quit"))
            else:
                self.info.set_label(_("Desktop permission needed on each connection"))
        except (OSError, GLib.Error):
            self.show("idle")
            self.info.set_label(_("Desktop access not granted · retry on connect"))
        finally:
            self.authorizing = False
        return False

    def start(self, mic=True):
        if self.authorizing:
            return
        if self.bar and self.bar.dictation.busy:
            return
        if self.child or self.quitting or not self.enabled.get_active():
            return
        if self.busy():
            self.show("busy")
            return
        try:
            if self.access:
                self.authorizing = True
                self.show("permission")
                with self.access.worker() as grant:
                    if self.quitting or not self.enabled.get_active():
                        raise OSError("Cancelled")
                    self.child = self.spawn(grant=grant)
            else:
                self.child = self.spawn()
        except (OSError, GLib.Error):
            self.show("failed")
            return
        finally:
            self.authorizing = False
        os.set_blocking(self.child.stdout.fileno(), False)
        self.buffer = b""
        self.last = time.monotonic()
        self.heartbeat = self.last
        self.working = False
        self.idle_request = None
        self.visible.set_active(True)
        self.show("opening")
        self.send("start" if mic else "text-start")

    def send(self, command):
        if command == "mic" and self.bar and self.bar.dictation.busy:
            return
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
        if self.bar:
            self.bar.dictation.disarm()
        if self.child and not self.deadline:
            self.send("stop")
            self.closing()

    def quit(self):
        if self.bar:
            self.bar.dictation.cancel()
        self.quitting = True
        if self.access:
            self.access.forget()
        if self.child:
            self.stop()
        else:
            GLib.idle_add(Gtk.main_quit) if self.authorizing else Gtk.main_quit()

    def tick(self):
        if self.authorizing:
            return True
        p = self.child
        if not p:
            if time.monotonic() < self.check_at:
                return True
            self.check_at = time.monotonic() + 3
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
            elif line in (b"working", b"available"):
                busy = line == b"working"
                if busy or self.working != busy:
                    self.idle_request = None
                    if self.bar:
                        self.bar.activity()
                self.working = busy
                self.heartbeat = now
            elif line in (b"speech", b"idle-cancelled") and self.bar:
                self.bar.activity()
            elif line in (b"submitted", b"send-failed") and self.bar:
                self.bar.result(line == b"submitted")
            elif line == b"vad-unavailable":
                self.warning_info.set_label("Speech detection unavailable")
                self.warning_info.show()
            elif line in (b"muted", b"streaming", b"waiting"):
                self.last = now
                if self.state != line.decode():
                    self.idle_request = None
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
            if self.access:
                self.access.close()
            self.child = self.deadline = None
            if self.bar and self.bar.allowance and not self.quitting:
                self.bar.allowance.disconnected()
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
    GLib.set_application_name("Skydive Toolbar")
    parser = argparse.ArgumentParser()
    parser.add_argument("--bun", default="bun")
    args = parser.parse_args()
    from bar import Bar
    tray = Tray(spawn=lambda **kw: launch(args.bun, **kw))
    tray.bar = Bar(tray)
    tray.bar.monitor_allowance()
    for sig in (signal.SIGINT, signal.SIGTERM):
        add_signal(GLib.PRIORITY_DEFAULT, sig, tray.quit)
    GLib.idle_add(tray.prepare_access)
    Gtk.main()
