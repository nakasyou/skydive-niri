"""Per-mode idle limits. Zero disables automatic disconnect for that mode."""
import json
import math
import time
from gi.repository import Gtk

BUTTON_FACE = (0.73, 0.78, 0.84)  # muted steel blue
PRESETS = ((5, 15, 30, 60), (60, 120, 300, 600))
DEFAULTS = (15, 300)
NOTICE = ("Idle disconnects can save allowance.\n"
          "Saved history may miss context when you reconnect.\n"
          "For ongoing work, choose a longer timer or Off.")


def duration(seconds):
    if not seconds:
        return "Off"
    minutes, remainder = divmod(seconds, 60)
    if not minutes:
        return f"{remainder}s"
    return f"{minutes}m {remainder}s" if remainder else f"{minutes}m"


class Clock(Gtk.Button):
    def __init__(self, bar):
        super().__init__()
        self.bar = bar
        self.path = bar.path.with_name("idle-timers.json")
        self.notice = ""
        self.until = 0
        self.limits = list(DEFAULTS)
        self.saved = list(DEFAULTS)
        try:
            data = json.loads(self.path.read_text())
            limits, saved = data["seconds"], data["last_enabled"]
            if (len(limits) == len(saved) == 2 and isinstance(limits, list) and isinstance(saved, list)
                    and all(type(n) is int and 0 <= n <= 86400 for n in limits + saved)
                    and all(saved)):
                self.limits, self.saved = limits, saved
        except (OSError, ValueError, KeyError, TypeError):
            pass
        self.set_focus_on_click(False)
        self.art = Gtk.DrawingArea()
        self.art.set_size_request(105, 40)
        self.art.connect("draw", self.paint)
        self.add(self.art)
        self.connect("clicked", self.cycle)
        self.connect("button-press-event", self.options)
        self.refresh()

    def refresh(self):
        self.description = "Text " + duration(self.limits[0]) + " · Voice " + duration(self.limits[1])
        self.set_tooltip_text(self.description + "\nClick to cycle · Right-click to set idle limits\n\n" + NOTICE)
        self.get_accessible().set_name("Idle timeout · " + self.description)
        self.art.queue_draw()

    def apply(self, text, voice):
        self.limits = [text, voice]
        self.saved = [n or previous for n, previous in zip(self.limits, self.saved)]
        self.refresh()
        self.notice = { (True, True): "Text + voice", (True, False): "Text only",
                        (False, True): "Voice only", (False, False): "Timers off"
                      }[bool(text), bool(voice)]
        self.until = time.monotonic() + 2.5
        self.bar.activity()
        try:
            self.path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            tmp = self.path.with_suffix(".tmp")
            tmp.write_text(json.dumps(dict(seconds=self.limits, last_enabled=self.saved)))
            tmp.replace(self.path)
        except OSError:
            self.notice = "Timers not saved"

    def cycle(self, *_):
        text, voice = self.limits
        if voice:
            self.apply(0, 0)
        elif text:
            self.apply(text, self.saved[1])
        else:
            self.apply(self.saved[0], 0)

    def set_limit(self, index, value):
        values = self.limits.copy()
        values[index] = value
        self.apply(*values)

    def custom(self, index):
        dialog = Gtk.Dialog(title=("Text" if index == 0 else "Voice") + " idle timeout")
        dialog.set_keep_above(True)
        dialog.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Save", Gtk.ResponseType.OK)
        dialog.set_default_response(Gtk.ResponseType.OK)
        box = dialog.get_content_area()
        box.set_border_width(16)
        box.set_spacing(8)
        box.add(Gtk.Label(label="Disconnect after this many idle seconds"))
        seconds = Gtk.SpinButton.new_with_range(1, 86400, 1)
        seconds.set_numeric(True)
        seconds.set_value(self.saved[index])
        seconds.set_activates_default(True)
        box.add(seconds)
        def finish(_, response):
            if response == Gtk.ResponseType.OK:
                seconds.update()
                self.set_limit(index, seconds.get_value_as_int())
            dialog.destroy()
        dialog.connect("response", finish)
        dialog.show_all()
        seconds.grab_focus()
        seconds.select_region(0, -1)

    def options(self, _, event):
        if event.button != 3:
            return False
        self.menu = Gtk.Menu()
        for i, name in enumerate(("Text idle timeout", "Voice idle timeout")):
            parent = Gtk.MenuItem.new_with_label(name + " · " + duration(self.limits[i]))
            submenu = Gtk.Menu()
            parent.set_submenu(submenu)
            self.menu.append(parent)
            for n in (*PRESETS[i], 0):
                item = Gtk.MenuItem.new_with_label(("✓  " if n == self.limits[i] else "    ") + duration(n))
                item.connect("activate", lambda _, k=i, value=n: self.set_limit(k, value))
                submenu.append(item)
            custom = Gtk.MenuItem.new_with_label("Custom seconds…")
            custom.connect("activate", lambda _, k=i: self.custom(k))
            submenu.append(custom)
        self.menu.append(Gtk.SeparatorMenuItem())
        reset = Gtk.MenuItem.new_with_label("Restore defaults · 15s / 5m")
        reset.connect("activate", lambda _: self.apply(*DEFAULTS))
        self.menu.append(reset)
        self.menu.append(Gtk.SeparatorMenuItem())
        note = Gtk.MenuItem.new_with_label(NOTICE)
        note.set_sensitive(False)
        self.menu.append(note)
        self.menu.show_all()
        self.menu.popup_at_pointer(event)
        return True

    def paint(self, widget, cr):
        # Draw both values inside the same fixed button, independent of label length.
        cr.select_font_face("Sans", 0, 1)
        cr.set_font_size(10)
        values = [duration(n) if len(duration(n)) <= 6 else f"{n}s" for n in self.limits]
        shift = min(9, 40 - max(cr.text_extents(text).x_advance for text in values))
        for name, value, text, y in zip(("Text", "Mic"), self.limits, values, (17, 30)):
            cr.set_source_rgb(.72, .79, .86)
            cr.move_to(4 + shift, y)
            cr.show_text(name)
            cr.set_source_rgb(*((.33, .9, .98) if value else (.63, .66, .7)))
            cr.move_to(32 + shift, y)
            cr.show_text(text)
        cr.translate(widget.get_allocated_width()-17, widget.get_allocated_height()/2)
        cr.set_source_rgb(*BUTTON_FACE)
        cr.arc(0, 0, 14, 0, math.tau)
        cr.fill()
        cr.set_source_rgb(.06, .08, .11)
        cr.set_line_width(1.7)
        cr.set_line_cap(1)
        cr.arc(0, 0, 8, 0, math.tau)
        cr.stroke()
        cr.move_to(0, -5)
        cr.line_to(0, 0)
        cr.line_to(4, 2)
        cr.stroke()
        if not any(self.limits):
            cr.move_to(-8, 8)
            cr.line_to(8, -8)
            cr.stroke()
