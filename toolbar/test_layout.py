"""Verify GTK allocations without connecting a voice worker."""
from pathlib import Path
from unittest.mock import patch
import tempfile
from skydive import Tray, GLib, Gtk
from bar import Bar, Layer

with tempfile.TemporaryDirectory() as d, patch("skydive.Indicator"):
    tray = Tray(busy=lambda: False, config=Path(d))
    bar = tray.bar = Bar(tray)
    GLib.source_remove(bar.timer)
    GLib.source_remove(tray.timer)
    def settle():
        loop=GLib.MainLoop()
        widths=[]
        def sample():
            widths.append(bar.get_allocated_width())
            return True
        source=GLib.timeout_add(15,sample)
        GLib.timeout_add(350,loop.quit)
        loop.run()
        GLib.source_remove(source)
        bar.update()
        return widths

    settle()
    compact=bar.get_allocated_width()
    right=Layer.get_margin(bar,Layer.Edge.RIGHT)
    assert compact<bar.full_width and bar.entry.get_placeholder_text()=="Ask…"
    bar.dictation.busy=True
    bar.update()
    widths=settle()
    print("Animation widths",sorted(set(widths)))
    assert bar.get_allocated_width()==bar.full_width
    if bar.get_settings().get_property("gtk-enable-animations"):
        assert any(compact<w<bar.full_width for w in widths)
    assert Layer.get_margin(bar,Layer.Edge.RIGHT)==right
    bar.entry.set_text("draft")
    bar.dictation.busy=False
    bar.update()
    assert bar.expanded
    bar.entry.set_text("")
    settle()
    assert bar.get_allocated_width()==compact
    bar.hide()
    with patch.object(bar.entry,"has_focus",return_value=True):
        bar.update()
        assert bar.expanded
    bar.update()
    assert not bar.expanded
    row = bar.get_child()
    def positions():
        width = row.get_preferred_width()[1]
        rect = row.get_allocation()
        rect.x, rect.y, rect.width, rect.height = 0, 0, width, 56
        row.size_allocate(rect)
        return tuple((width-w.get_allocation().x, w.get_allocation().width)
                            for w in (bar.send_button, bar.clock, bar.mic, bar.stop))
    expected = positions()
    assert row.get_opacity()==1 and not bar.half_opacity.get_active()
    bar.half_opacity.activate()
    assert abs(row.get_opacity()-.5)<.005 and bar.opacity_path.is_file()
    assert positions()==expected
    reopened=Bar(tray)
    GLib.source_remove(reopened.timer)
    assert reopened.half_opacity.get_active() and abs(reopened.get_child().get_opacity()-.5)<.005
    reopened.destroy()
    bar.half_opacity.activate()
    assert row.get_opacity()==1 and not bar.opacity_path.exists()
    assert positions()==expected
    print("Opacity toggle and restart passed")
    for _ in range(30):
        bar.clock.clicked()
        bar.update()
        assert positions() == expected, (expected, positions(), bar.status)
    for value in ("Offline", "Sharing · 15s", "Listening", "Transcribing…",
                  "Text idle · 86400s", "Mic unavailable", "Timers not saved", "x"*120):
        bar.entry.set_text("a long draft " * 30)
        bar.update_send(value,"error",0.)
        assert positions() == expected, (expected, positions(), value)
    assert all(w > 10 for _, w in expected)
    print("Stable toolbar and button positions", expected)
    tray.visible.set_active(True)
    settle()
    frames=[]
    bar.connect("map",lambda *_: bar.add_tick_callback(lambda *_: frames.append(True) or False))
    bar.entry.set_text("draft")
    bar.display_changed()
    bar.display_changed()
    settle()
    settle()
    assert frames==[True] and bar.get_mapped() and tray.visible.get_active()
    assert bar.entry.get_text()=="draft"
    tray.visible.set_active(False)
    bar.display_changed()
    settle()
    assert not bar.get_visible()
    tray.visible.set_active(True)
    settle()
    assert bar.get_mapped()
    print("Display remap, draft, hidden preference and reshow passed")
    bar.destroy()
