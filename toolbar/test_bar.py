"""Offline GTK checks on a private D-Bus with simulated activity."""
from pathlib import Path
from unittest.mock import patch
import tempfile
import time
from skydive import Tray, GLib
from bar import Bar, warmth, colour

with tempfile.TemporaryDirectory() as temp, patch("skydive.Indicator"):
    t=Tray(lambda: None,lambda:False,Path(temp))
    GLib.source_remove(t.timer)
    b=t.bar=Bar(t)
    GLib.source_remove(b.timer)
    b.hide()
    sent=[]
    t.send=sent.append
    t.child=True
    t.show("muted")
    t.heartbeat=time.monotonic()
    b.update()
    b.entry.set_text("test draft")
    t.working=True
    for _ in range(40):
        b.last-=1
        b.update()
    assert sent==[] and b.status=="Working"
    t.working=False
    b.last-=7.5
    b.update()
    assert b.indicator[0]=="live" and .48<b.indicator[1]<.52
    b.activity()
    b.update()
    assert b.indicator[1]>.98
    b.last-=14.9
    b.dictation.busy=True
    b.update()
    assert time.monotonic()-b.last < .1 and not sent
    b.dictation.busy=False
    b.dictation.done("", "No speech")
    b.dictation.notice=""
    assert time.monotonic()-b.last < .1
    b.last-=14.8
    b.update()
    assert not sent
    b.last-=.3
    b.update()
    assert sent==["idle-stop"] and b.status=="Stopping…" and b.indicator[1]==0
    t.idle_request-=1.2
    b.update()
    assert b.status=="Still sharing" and b.indicator[0]=="error"
    t.idle_request-=3
    b.update()
    assert sent[-1]=="stop"
    t.deadline=None
    t.show("streaming")
    b.update()
    b.last-=61
    b.frame-=1
    b.update()
    assert b.heat==1 and colour(b.heat)[0]>.9
    b.activity()
    b.frame-=.2
    b.update()
    assert 0<b.heat<1
    b.frame-=1.5
    b.update()
    assert b.heat==0 and len(sent)==2
    t.heartbeat-=5
    b.update()
    assert b.status=="No response"
    t.child=None
    t.show("ended")
    b.update()
    assert b.entry.get_text()=="test draft" and b.status=="Offline"
    assert b.indicator==("idle",0.,None)
    with patch.object(b,"submit") as submit:
        b.send_button.clicked()
        submit.assert_called_once_with(b.entry)
    import cairo
    from unittest.mock import Mock
    surface=cairo.ImageSurface(cairo.FORMAT_ARGB32,34,40)
    widget=Mock()
    widget.get_allocated_width.return_value=34
    widget.get_allocated_height.return_value=40
    b.allowance=Mock(rows=[(10080,0,None)])
    b.update()
    assert b.indicator[0]=="error" and "allowance exhausted" in b.status
    b.draw_send(widget,cairo.Context(surface))
    b.allowance.rows=[]
    b.update()
    assert b.indicator[0]=="idle"
    b.allowance=None
    b.dictation.notice="Send in 2s"
    b.update()
    assert b.indicator[2]=="2"
    b.draw_send(widget,cairo.Context(surface))
    b.dictation.notice=""
    t.show("failed")
    b.update()
    assert b.indicator[0]=="error"
    t.show("ended")
    b.update()
    from gi.repository import Gdk
    from types import SimpleNamespace
    click=SimpleNamespace(button=3,type=Gdk.EventType.BUTTON_PRESS)
    with patch.object(t,"start") as start, patch.object(t,"send") as send:
        assert b.mic_press(b.mic,click)
        start.assert_not_called()
        t.child=True
        for state in ("opening","streaming","muted","closing"):
            t.show(state)
            assert b.mic_press(b.mic,click)
        click.type=Gdk.EventType.DOUBLE_BUTTON_PRESS
        t.show("streaming")
        b.mic_press(b.mic,click)
        click.button=1
        assert not b.mic_press(b.mic,click)
        assert send.call_count==2
        send.assert_called_with("mic")
        t.child=None
        t.show("ended")
    assert warmth(15)==0 and warmth(60)==1
    b.place(80,100)
    b.release()
    assert b.path.read_text()=="80 100"
    before=list(sent)
    with patch.object(b.entry,"grab_focus"):
        b.dictation.done("example", "")
    assert b.entry.get_text()=="test draft example" and sent==before and not t.child
    d=b.dictation
    assert d.delay==0
    d.options.get_children()[1].activate()
    assert d.delay==2
    with patch.object(b,"submit") as submit, patch.object(b,"get_visible",return_value=True):
        b.entry.set_text("")
        d.armed=d.endpoint=True
        d.done("test","")
        submit.assert_called_once_with(b.entry)
        submit.reset_mock()
        d.armed=d.endpoint=True
        b.entry.set_text("edited")
        assert not d.armed
        d.done("test","")
        submit.assert_not_called()
        d.options.get_children()[2].activate()
        assert d.delay==5
        b.entry.set_text("")
        d.armed=True
        d.endpoint=False
        d.done("manual","")
        submit.assert_not_called()
    from timeouts import Clock
    c=b.clock
    assert c.limits==[15,300]
    c.clicked()
    assert c.limits==[0,0]
    t.child=True
    t.heartbeat=time.monotonic()
    t.show("muted")
    b.update()
    b.last-=65
    b.frame-=1
    b.update()
    assert b.heat==1 and sent==before
    c.clicked()
    assert c.limits==[15,0]
    c.clicked()
    assert c.limits==[15,300]
    c.set_limit(0,0)
    c.set_limit(1,47)
    assert Clock(b).limits==[0,47]
    t.show("streaming")
    b.update()
    b.last-=46
    b.update()
    assert sent==before
    b.last-=2
    b.update()
    assert sent[-1]=="voice-idle-stop"
    b.activity()
    assert t.idle_request is None
    c.apply(5,60)
    assert Clock(b).limits==[5,60]
    b.destroy()
    print("Long task, timeout, stalled close, warning, cooldown, draft and position passed")
