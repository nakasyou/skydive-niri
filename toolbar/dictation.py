"""Pause after speaking or click again to finish a local draft."""
from endpoint import capture_clip
import json
import platform
import shutil
import os
from pathlib import Path
import subprocess
import sys
import threading
from gi.repository import Gtk, GLib, Gdk

ROOT = Path(__file__).resolve().parents[1]

def selection():
    override = os.environ.get("SKYDIVE_DICTATION_PYTHON")
    if override:
        return override, "SKYDIVE_DICTATION_PYTHON override"
    standard = Path.home() / ".local/share/skydive-niri/dictation/bin/python"
    if standard.is_file():
        return str(standard), "user dictation environment"
    local = ROOT / ".lab/dictation-env/bin/python"
    if local.is_file():
        return str(local), "checkout dictation environment"
    return sys.executable, "tray interpreter"


def interpreter():
    return selection()[0]


def probe():
    python, source = selection()
    info = {"pw-record": "ready" if shutil.which("pw-record") else "missing"}
    try:
        run = subprocess.run([python, "-I", str(ROOT / "toolbar/check_dictation.py")],
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, check=True, timeout=15)
        info.update(json.loads(run.stdout))
    except (OSError, ValueError, subprocess.SubprocessError):
        info["Python"] = "interpreter or check failed"
    ok = all(info.get(k) == "ready" for k in ("pw-record","NumPy","faster-whisper","Whisper base"))
    return ok, source, info


def diagnostics(source, info):
    try:
        release = platform.freedesktop_os_release()
    except OSError:
        release = {}
    distro = release.get("ID", "Linux") + " " + release.get("VERSION_ID","")
    details = "\n".join(f"{name}: {value}" for name,value in info.items())
    return (f"Skydive floating bar · local dictation · {distro} · {platform.machine()}\n"
            f"Desktop session: {os.environ.get('XDG_SESSION_TYPE','unknown')}\n"
            f"Tray Python: {platform.python_version()} · Engine selection: {source}\n"
            f"{details}\n\n"
            "Local English dictation needs PipeWire pw-record, NumPy and faster-whisper "
            "with the Systran/faster-whisper-base model cached for this user (CPU int8). "
            "Use a compatible user virtual environment. The tray looks for "
            "~/.local/share/skydive-niri/dictation/bin/python before its checkout "
            "environment and tray Python. SKYDIVE_DICTATION_PYTHON overrides all three. "
            "Update or unset a stale override in the desktop launcher environment, "
            "then quit and reopen the tray. No Skydive account or history changes required. "
            "Verify offline with the selected Python and -I toolbar/check_dictation.py.")


class Dictation:
    def __init__(self, bar):
        self.bar = bar
        self.button = Gtk.Button()
        self.button.set_focus_on_click(False)
        self.button.connect("clicked", self.toggle)
        self.delay = 0
        self.armed = False
        self.endpoint = False
        self.options = Gtk.Menu()
        group = None
        for seconds, label in [(0,"Keep as draft"), (2,"Send after 2 seconds of silence"),
                               (5,"Send after 5 seconds of silence")]:
            option = Gtk.RadioMenuItem.new_with_label(group, label)
            group = option.get_group()
            option.set_active(seconds == 0)
            option.connect("toggled", self.select, seconds)
            self.options.append(option)
        self.options.show_all()
        self.button.connect("button-press-event",self.menu)
        self.checked = False
        self.dialog = None
        self.proc = None
        self.busy = False
        self.notice = ""
        self.cancelled = False
        self.icon(False)
        bar.connect("hide", lambda *_: self.cancel())

    def select(self, option, seconds):
        if option.get_active():
            self.disarm()
            self.delay = seconds
            self.icon(bool(self.proc))

    def menu(self, button, event):
        if event.button != 3:
            return False
        self.disarm()
        self.options.popup_at_pointer(event)
        return True

    def disarm(self, *_):
        if self.armed:
            self.armed = False
            self.notice = "Draft only"
            self.bar.activity()

    def countdown(self, left):
        if self.armed and self.proc:
            self.notice = f"Send in {left}s" if left else "Dictating"

    def icon(self, recording):
        name = "media-playback-stop-symbolic" if recording else "audio-input-microphone-symbolic"
        self.button.set_image(Gtk.Image.new_from_icon_name(name, Gtk.IconSize.BUTTON))
        self.button.set_name("recording" if recording else "dictate")
        mode = f"Send after {self.delay}s silence" if self.delay else "Keep as draft"
        self.button.set_tooltip_text("Click to finish as draft" if recording else f"Local dictation · {mode} · Right-click for options")

    def cancel(self):
        self.disarm()
        if self.busy:
            self.cancelled = True
            if self.proc:
                self.proc.terminate()

    def toggle(self, *_):
        if self.proc:
            self.disarm()
            self.proc.terminate()
            self.button.set_sensitive(False)
            return
        if self.busy or self.bar.tray.state in ("streaming","waiting","opening","closing"):
            return
        if self.dialog:
            self.dialog.present()
            return
        self.cancelled = False
        self.bar.activity()
        self.endpoint = False
        self.armed = bool(self.delay and not self.bar.entry.get_text())
        if not self.checked:
            self.check(True)
            return
        self.record()

    def check(self, record=False):
        self.busy = True
        self.notice = "Checking…"
        def run():
            GLib.idle_add(self.checked_result, record, *probe())
        threading.Thread(target=run, daemon=True).start()

    def checked_result(self, record, ok, source, info):
        self.busy = False
        self.notice = ""
        self.checked = ok
        if self.cancelled:
            return
        if not ok:
            self.armed = False
            self.setup(source, info)
        elif record and self.bar.tray.state not in ("streaming","waiting","opening","closing"):
            self.record()
        else:
            self.message("Ready")

    def setup(self, source, info):
        report = diagnostics(source, info)
        dialog = self.dialog = Gtk.MessageDialog(
            title="Skydive", message_type=Gtk.MessageType.INFO,
            buttons=Gtk.ButtonsType.NONE, text="Set up local dictation")
        dialog.set_keep_above(True)
        issues = [f"{k} · {v}" for k,v in info.items() if v not in ("ready","unchecked") and
                  (k != "Python" or not v[0].isdigit())]
        dialog.format_secondary_text("\n".join(issues) + "\n\n"
            "1. Install PipeWire’s recording tools and a Python environment with faster-whisper and NumPy.\n"
            "2. Cache the Whisper base model once while online.\n"
            "3. Check the interpreter settings below, then retry.\n\n"
            "Retry only checks setup. It won’t open the microphone.")
        details = Gtk.Expander(label="Settings and diagnostic report")
        label = Gtk.Label(label=report, selectable=True, wrap=True, xalign=0)
        label.set_max_width_chars(54)
        details.add(label)
        dialog.get_content_area().pack_start(details,False,False,8)
        dialog.add_button("Close",Gtk.ResponseType.CLOSE)
        copy = dialog.add_button("Copy diagnostics for AI",1)
        dialog.add_button("Retry",2)
        def respond(widget, response):
            if response == 1:
                clipboard = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
                clipboard.set_text(report,-1)
                clipboard.store()
                copy.set_label("Copied")
                return
            self.dialog = None
            widget.destroy()
            if response == 2:
                self.check()
        dialog.connect("response",respond)
        dialog.show_all()

    def record(self):
        try:
            self.proc = subprocess.Popen(["pw-record","--raw","--rate","16000","--channels","1",
                                          "--format","s16","-"], stdout=subprocess.PIPE,
                                         stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
        except OSError:
            self.armed = False
            self.checked = False
            self.message("Mic failed")
            return
        self.busy = True
        self.icon(True)
        self.notice = "Dictating"
        self.bar.activity()
        threading.Thread(target=self.capture, args=(self.proc,), daemon=True).start()

    def capture(self, proc):
        try:
            def progress(left):
                if left == 0:
                    self.endpoint = True
                GLib.idle_add(self.countdown, left)
            audio = capture_clip(proc, seconds=self.delay if self.armed else 1.2, progress=progress)
            GLib.idle_add(self.processing)
            if self.cancelled or not audio:
                GLib.idle_add(self.done, "", "No audio")
                return
            result = subprocess.run([interpreter(), "-I", str(ROOT / "toolbar/transcribe.py")],
                                    input=audio, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                    check=True, timeout=45)
            GLib.idle_add(self.done, result.stdout.decode().strip(), "No speech")
        except (OSError, subprocess.SubprocessError, UnicodeError):
            GLib.idle_add(self.done, "", "STT failed")

    def processing(self):
        self.proc = None
        self.button.set_sensitive(False)
        self.notice = "Transcribing…"

    def message(self, text):
        self.notice = text
        def clear():
            if not self.busy:
                self.notice = ""
        GLib.timeout_add(2500, clear)

    def done(self, text, error):
        auto = self.armed and self.endpoint
        self.armed = False
        self.proc = None
        self.busy = False
        self.icon(False)
        self.notice = ""
        self.bar.activity()
        if self.cancelled:
            return
        if not text:
            if error == "STT failed":
                self.checked = False
            self.message(error)
            return
        entry = self.bar.entry
        draft = entry.get_text()
        combined = draft + (" " if draft and not draft[-1].isspace() else "") + text
        entry.set_text(combined)
        entry.set_position(-1)
        if len(combined) > entry.get_max_length():
            self.message("Draft full")
        entry.grab_focus()
        if (auto and not draft and entry.get_text() == text and self.bar.get_visible()
                and self.bar.tray.state in ("idle","ended","muted","failed")
                and not self.bar.tray.deadline):
            self.bar.submit(entry)
