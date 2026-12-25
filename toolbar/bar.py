"""Persistent local composer. The worker owns all remote activity."""
import base64
import math
import time
import gi
gi.require_version("GtkLayerShell", "0.1")
from dictation import Dictation
from timeouts import Clock, BUTTON_FACE
from allowance import Allowance, draw_ring
from gi.repository import GtkLayerShell as Layer, Gtk, Gdk, GLib

IDLE = 15

def warmth(seconds):
    return min(1., max(0., (seconds - IDLE) / 45))

def colour(heat):
    keys = [(0., (16,20,27)), (1/3, (244,165,18)), (2/3, (255,94,14)), (1., (235,26,39))]
    for (a, left), (b, right) in zip(keys, keys[1:]):
        if heat <= b:
            return tuple((x+(y-x)*(heat-a)/(b-a))/255 for x,y in zip(left,right))

class Bar(Gtk.Window):
    def __init__(self, tray):
        super().__init__(title="Skydive")
        self.tray = tray
        self.path = tray.config / "bar-position"
        self.drag = None
        self.heat = 0.
        self.frame = self.last = time.monotonic()
        self.awaiting = None
        self.set_decorated(False)
        self.set_resizable(False)
        self.set_keep_above(True)
        self.set_visual(self.get_screen().get_rgba_visual())
        self.set_name("skydive")
        Layer.init_for_window(self)
        Layer.set_namespace(self,"skydive-bar")
        Layer.set_layer(self,Layer.Layer.OVERLAY)
        Layer.set_keyboard_mode(self,Layer.KeyboardMode.ON_DEMAND)
        for edge in (Layer.Edge.TOP,Layer.Edge.RIGHT):
            Layer.set_anchor(self,edge,True)
        Layer.set_exclusive_zone(self,-1)
        css = Gtk.CssProvider()
        css.load_from_data(b"""
        #skydive { background: transparent; }
        #shell {background: #101926; border-radius: 27px; border: 1px solid #405267; padding: 4px 7px;}
        #shell entry, #shell button { background:transparent; border:0; box-shadow:none; color:#eef5ff; padding:0 5px; min-width:24px; min-height:34px;}
        #shell entry {font: 14px sans-serif; caret-color:#68e4ff;}
        #shell button {padding:0;}
        #shell button:hover {background:#2a3b51; border-radius:18px;}
        #shell #dictate {color:#81d8fb; min-width:30px;}
        #shell #recording {background:#b02439; color:white; min-width:30px; border-radius:16px;}
        #shell #hot {background:#175363; color:#69edff; border-radius:18px;}
        #shell label {font: 12px sans-serif; color:#a1bed7;}
        #shell #warning {color:#ff985e;}
        #shell #live {color:#57dfeb;}
        """)
        Gtk.StyleContext.add_provider_for_screen(self.get_screen(),css,800)
        box=Gtk.Box(spacing=1)
        box.set_name("shell")
        self.add(box)
        grip=Gtk.EventBox()
        grip.add(Gtk.Label(label=" ⠿ "))
        grip.set_tooltip_text("Drag to move · Right-click for opacity")
        self.opacity_path=self.path.with_name("bar-half-opacity")
        self.grip_menu=Gtk.Menu()
        self.half_opacity=Gtk.CheckMenuItem.new_with_label("50% opacity")
        self.half_opacity.set_active(self.opacity_path.is_file())
        box.set_opacity(.5 if self.half_opacity.get_active() else 1.)
        self.half_opacity.connect("toggled",self.change_opacity)
        self.grip_menu.append(self.half_opacity)
        self.grip_menu.attach_to_widget(grip,None)
        self.grip_menu.show_all()
        grip.add_events(Gdk.EventMask.BUTTON_PRESS_MASK | Gdk.EventMask.BUTTON_RELEASE_MASK | Gdk.EventMask.POINTER_MOTION_MASK)
        grip.connect("button-press-event",self.press)
        grip.connect("motion-notify-event",self.motion)
        grip.connect("button-release-event",self.release)
        box.pack_start(grip,False,False,0)
        self.dictation=Dictation(self)
        box.pack_start(self.dictation.button,False,False,0)
        self.mic=Gtk.Button()
        self.mic.set_focus_on_click(False)
        self.mic.connect("clicked",self.toggle)
        self.mic.connect("button-press-event",self.mic_press)
        self.mic_art=Gtk.DrawingArea()
        self.mic_art.set_size_request(34,40)
        self.mic_art.connect("draw",self.draw_mic)
        self.mic.add(self.mic_art)
        self.entry=Gtk.Entry()
        self.entry.set_placeholder_text("Ask Skydive…")
        self.entry.set_max_length(680)
        self.entry.connect("changed",self.dictation.disarm)
        self.connect("key-press-event", self.escape)
        self.entry.connect("activate",self.submit)
        self.entry.connect("changed",lambda *_: self.activity())
        box.pack_start(self.entry,True,True,0)
        self.entry.set_width_chars(32)
        self.send_button=Gtk.Button()
        self.send_button.set_focus_on_click(False)
        self.send_button.connect("clicked",lambda *_: self.submit(self.entry))
        self.send_art=Gtk.DrawingArea()
        self.send_art.set_size_request(34,40)
        self.send_art.connect("draw",self.draw_send)
        self.send_button.add(self.send_art)
        box.pack_start(self.send_button,False,False,0)
        self.status=""
        self.send_failed=False
        self.indicator=("idle",0.,None)
        self.clock=Clock(self)
        box.pack_start(self.clock,False,False,0)
        box.pack_start(self.mic,False,False,0)
        self.allowance=None
        self.stop=Gtk.Button()
        self.stop.set_tooltip_text("Disconnect and stop sharing")
        self.stop.set_focus_on_click(False)
        self.stop.connect("clicked",self.stop_or_refresh)
        self.art=Gtk.DrawingArea()
        self.art.set_size_request(34,40)
        self.art.connect("draw",self.draw_stop)
        self.stop.add(self.art)
        box.pack_start(self.stop,False,False,0)
        self.connect("delete-event",lambda *_: self.hide_on_delete())
        self.monitor=Gdk.Display.get_default().get_monitor(0)
        # On a single output let KWin choose the current Wayland output.
        # Pinning a removed wl_output prevents remapping after monitor sleep.
        self.pinned=self.get_display().get_n_monitors()>1
        if self.pinned:
            Layer.set_monitor(self,self.monitor)
        self.remapping=False
        self.display_timer=None
        self.display_handler=self.get_screen().connect("monitors-changed",self.display_changed)
        self.connect("destroy",self.disconnect_display)
        self.connect("hide",self.on_hide)
        self.show_all()
        self.set_focus(None)
        # Keep saved coordinates relative to the original full-width bar.
        self.full_width=self.get_preferred_width()[1]
        self.full_entry=self.entry.get_preferred_width()[1]
        self.compact_entry=min(self.full_entry,self.entry.create_pango_layout("Ask…").get_pixel_size()[0]+22)
        self.entry.set_width_chars(1)
        self.entry.set_max_width_chars(1)
        self.expanded=False
        self.animation=None
        self.set_prompt_width(self.compact_entry)
        self.entry.connect("notify::has-focus",self.sync_prompt)
        self.entry.connect("changed",self.sync_prompt)
        try:
            x,y=map(int,self.path.read_text().split())
        except (OSError,ValueError):
            x,y=(self.monitor.get_geometry().width-self.full_width)//2,20
        self.place(x,y)
        self.previous=None
        self.update()
        self.timer=GLib.timeout_add(50,self.update)

    def on_hide(self,*_):
        if not self.remapping:
            self.tray.visible.set_active(False)

    def disconnect_display(self,*_):
        self.get_screen().disconnect(self.display_handler)
        if self.display_timer:
            GLib.source_remove(self.display_timer)
            self.display_timer=None

    def display_changed(self,*_):
        if self.display_timer:
            GLib.source_remove(self.display_timer)
        self.display_timer=GLib.timeout_add(250,self.restore_display)

    def restore_display(self):
        self.display_timer=None
        display=self.get_display()
        if not display.get_n_monitors():
            return False
        visible=self.get_visible()
        self.remapping=True
        try:
            if visible:
                self.hide()
            self.monitor=display.get_monitor(0)
            self.pinned=self.pinned or display.get_n_monitors()>1
            if self.pinned:
                Layer.set_monitor(self,self.monitor)
            self.place(self.x,self.y)
            if visible:
                self.show()
        finally:
            self.remapping=False
        return False

    def set_prompt_width(self,width):
        self.prompt_width=width
        self.entry.set_size_request(width,-1)
        if hasattr(self,"x"):
            self.position_right()

    def sync_prompt(self,*_):
        if self.drag:
            return
        expand=bool(self.entry.has_focus() or self.entry.get_text_length() or self.dictation.busy or self.dictation.notice)
        if expand==self.expanded:
            return
        self.expanded=expand
        if self.animation is not None:
            self.remove_tick_callback(self.animation)
            self.animation=None
        start=self.prompt_width
        end=self.full_entry if expand else self.compact_entry
        if not self.get_mapped() or not self.get_settings().get_property("gtk-enable-animations"):
            self.set_prompt_width(end)
            return
        began=GLib.get_monotonic_time()
        def animate(widget,clock):
            t=min(1.,max(0.,(clock.get_frame_time()-began)/200000))
            self.set_prompt_width(round(start+(end-start)*t*t*(3-2*t)))
            if t>=1:
                self.animation=None
                return False
            return True
        self.animation=self.add_tick_callback(animate)

    def position_right(self):
        # Only shift the controls when expansion would cross the left screen edge.
        screen=self.monitor.get_geometry().width
        width=self.full_width-self.full_entry+self.prompt_width
        Layer.set_margin(self,Layer.Edge.RIGHT,max(0,screen-max(width,self.x+self.full_width)))

    def place(self,x,y):
        r=self.monitor.get_geometry()
        self.x=max(self.prompt_width-self.full_entry,min(int(x),r.width-self.full_width))
        self.y=max(0,min(int(y),r.height-56))
        self.position_right()
        Layer.set_margin(self,Layer.Edge.TOP,self.y)

    def change_opacity(self,item):
        half=item.get_active()
        self.get_child().set_opacity(.5 if half else 1.)
        try:
            if half:
                self.opacity_path.parent.mkdir(mode=0o700,parents=True,exist_ok=True)
                self.opacity_path.touch(mode=0o600)
            else:
                self.opacity_path.unlink(missing_ok=True)
        except OSError:
            item.set_label("50% opacity (could not save)")
        else:
            item.set_label("50% opacity")

    def press(self,widget,event):
        if event.button==3:
            self.grip_menu.popup_at_pointer(event)
            return True
        if event.button==1:
            self.drag=(event.x,event.y)
        return True

    def motion(self,widget,event):
        if self.drag:
            self.place(self.x+event.x-self.drag[0],self.y+event.y-self.drag[1])
        return True

    def release(self,widget=None,event=None):
        if event and event.button!=1:
            return False
        self.drag=None
        try:
            self.path.parent.mkdir(mode=0o700,parents=True,exist_ok=True)
            self.path.write_text(f"{self.x} {self.y}")
        except OSError:
            pass
        return True

    def draw_mic(self,widget,cr):
        live=self.tray.state in ("streaming","waiting")
        cr.translate(widget.get_allocated_width()/2,widget.get_allocated_height()/2)
        cr.set_source_rgb(*BUTTON_FACE)
        cr.arc(0,0,14,0,math.tau)
        cr.fill()
        cr.set_source_rgb(*((0,.48,.58) if live else (.06,.08,.11)))
        cr.set_line_cap(1)
        cr.set_line_width(6)
        cr.move_to(0,-6)
        cr.line_to(0,0)
        cr.stroke()
        cr.set_line_width(1.7)
        cr.arc(0,0,5.7,0,math.pi)
        cr.move_to(0,6)
        cr.line_to(0,9)
        cr.move_to(-3,9)
        cr.line_to(3,9)
        cr.stroke()
        if not live:
            cr.set_source_rgb(*BUTTON_FACE)
            cr.set_line_width(4)
            cr.move_to(-7,-7)
            cr.line_to(7,7)
            cr.stroke_preserve()
            cr.set_source_rgb(.06,.08,.11)
            cr.set_line_width(1.8)
            cr.stroke()

    def draw_send(self,widget,cr):
        cr.translate(widget.get_allocated_width()/2,widget.get_allocated_height()/2)
        mode, blue, count = self.indicator
        fade = tuple(a+(b-a)*blue for a,b in zip(BUTTON_FACE,(.05,.48,1.)))
        edge = {"error":(.94,.12,.19), "pending":(.98,.63,.08),
                "disabled":(.48,.53,.60)}.get(mode, fade)
        if blue and mode=="live":
            cr.set_source_rgba(.1,.56,1,.24*blue)
            cr.arc(0,0,16.5,0,math.tau)
            cr.fill()
        cr.set_source_rgb(*edge)
        cr.arc(0,0,14,0,math.tau)
        cr.fill()
        cr.set_source_rgb(*BUTTON_FACE)
        cr.arc(0,0,10.5,0,math.tau)
        cr.fill()
        cr.set_source_rgb(.06,.08,.11)
        cr.set_line_width(2.6)
        cr.set_line_cap(1)
        cr.set_line_join(1)
        cr.move_to(-2.5,-5.5)
        cr.line_to(3,0)
        cr.line_to(-2.5,5.5)
        cr.stroke()
        badge=count or ("!" if mode=="error" else None)
        if badge:
            cr.set_source_rgb(*((.83,.05,.12) if not count else (.03,.32,.75)))
            cr.arc(9,-10,7,0,math.tau)
            cr.fill()
            cr.set_source_rgb(1,1,1)
            cr.select_font_face("sans-serif",0,1)
            cr.set_font_size(11)
            cr.move_to(9-cr.text_extents(badge).width/2,-6)
            cr.show_text(badge)

    def update_send(self,label,mode,blue):
        notice=self.dictation.notice
        count=notice[8:-1] if notice.startswith("Send in ") else None
        if self.allowance and any(left==0 and (not reset or reset>time.time())
                                  for _,left,reset in self.allowance.rows):
            mode="error"
            label+=" · Codex allowance exhausted"
        if self.send_failed:
            mode="error"
            label+=" · Send failed"
        if notice and notice not in label:
            label+=" · "+notice
        if notice in ("STT failed","Draft full") or label=="Timers not saved":
            mode="error"
        if self.status!=label:
            self.status=label
            self.send_button.set_tooltip_text("Send (Enter) · "+label)
            self.send_button.get_accessible().set_name("Send · "+label)
        placeholder=notice or ("Ask Skydive…" if self.expanded else "Ask…")
        if self.entry.get_placeholder_text()!=placeholder:
            self.entry.set_placeholder_text(placeholder)
        indicator=(mode,round(blue,3),count)
        if self.indicator!=indicator:
            self.indicator=indicator
            self.send_art.queue_draw()

    def monitor_allowance(self):
        self.allowance=Allowance(self)
        self.stop.set_sensitive(True)

    def stop_or_refresh(self,*_):
        if self.tray.child:
            self.tray.stop()
        elif self.allowance:
            self.allowance.refresh()

    def draw_stop(self,widget,cr):
        cr.translate(widget.get_allocated_width()/2,widget.get_allocated_height()/2)
        rgb=colour(self.heat)
        for radius in range(20,14,-1):
            cr.set_source_rgba(*rgb,self.heat*.15)
            cr.arc(0,0,radius,0,math.tau)
            cr.fill()
        cr.set_source_rgb(*BUTTON_FACE)
        cr.arc(0,0,14,0,math.tau)
        cr.fill()
        if self.allowance:
            draw_ring(cr,self.allowance.rows)
        cr.set_source_rgb(*rgb)
        cr.rectangle(-6,-6,12,12)
        cr.fill()

    def activity(self):
        self.last=time.monotonic()
        self.tray.idle_request=None

    def escape(self, widget, event):
        if event.keyval == Gdk.KEY_Escape and self.dictation.armed:
            self.dictation.disarm()
            return True
        if event.keyval == Gdk.KEY_Escape and self.entry.has_focus():
            self.set_focus(None)
            return True
        return False

    def mic_press(self,widget,event):
        if event.button!=3:
            return False
        # GTK also emits double/triple press events for rapid clicks.
        t=self.tray
        if (event.type==Gdk.EventType.BUTTON_PRESS and t.child and not t.deadline
                and t.state in ("streaming","waiting","muted") and not self.dictation.busy):
            self.toggle()
        return True

    def toggle(self,*_):
        self.activity()
        if self.tray.child:
            self.tray.send("mic")
        else:
            self.tray.start()

    def submit(self,entry):
        text=entry.get_text()
        t=self.tray
        if t.state=="permission" or self.dictation.busy or not text.strip() or self.awaiting or t.deadline:
            return
        if not t.child:
            t.start(False)
        if not t.child:
            return
        self.activity()
        self.send_failed=False
        self.awaiting=text
        t.send("text "+base64.b64encode(text.encode()).decode())

    def result(self,accepted):
        self.send_failed=not accepted
        if accepted and self.entry.get_text()==self.awaiting:
            self.entry.set_text("")
        self.awaiting=None
        self.activity()

    def update(self):
        self.sync_prompt()
        t=self.tray
        now=time.monotonic()
        dt=now-self.frame
        self.frame=now
        live=t.state in ("muted","streaming","waiting")
        mic=t.state in ("streaming","waiting")
        if self.previous!=t.state:
            if t.state in ("ended","opening","disabled"):
                self.send_failed=False
            if t.state in ("closing","ended","failed","disabled","busy"):
                self.dictation.disarm()
            self.previous=t.state
            self.activity()
            self.mic_art.queue_draw()
            action="Mute" if mic else "Unmute"
            self.mic.set_tooltip_text(f"{action} microphone · Click or right-click" if live else "Start voice")
            self.mic.set_sensitive(live or t.start_item.get_sensitive())
            self.stop.set_sensitive(not t.deadline and bool(t.child or self.allowance))
            if self.allowance:
                if live:
                    self.allowance.connected()
                else:
                    self.allowance.tooltip()
            if not t.child:
                self.awaiting=None
        local=self.dictation
        self.mic.set_sensitive(not local.busy and (live or t.start_item.get_sensitive()))
        local.button.set_sensitive(bool(local.proc) or (not local.busy and not mic and not self.awaiting and t.state not in ("permission","opening","closing")))
        if local.busy and mic:
            local.cancel()
        if local.busy or (t.working and live):
            self.activity()
            self.last=now
        elapsed=max(0,now-self.last)
        target=0.
        label={"permission":"Permission…","busy":"Other session","disabled":"Disabled","failed":"Check session","opening":"Connecting…","closing":"Stopping…"}.get(t.state,"Offline")
        warning=False
        if live:
            if now-t.heartbeat>3:
                label="No response"
                warning=True
                target=1.
            elif local.busy:
                label=local.notice or "Dictating"
            elif t.working or self.awaiting:
                label="Mic · working" if mic else "Working"
            else:
                limit=self.clock.limits[int(mic)]
                target=warmth(elapsed)
                warning=elapsed>=IDLE
                remaining=max(0,math.ceil(limit-elapsed))
                if limit and elapsed>=limit:
                    label="Still sharing"
                    warning=True
                    if not t.idle_request:
                        t.idle_request=now
                        t.send("voice-idle-stop" if mic else "idle-stop")
                    elif now-t.idle_request>2:
                        target=1.
                        t.stop()
                elif limit and remaining<=15:
                    label=("Mic" if mic else "Sharing")+f" · {remaining}s"
                elif mic and t.state=="waiting":
                    label="Mic unavailable"
                elif warning:
                    label=("Mic" if mic else "Text")+f" idle · {int(elapsed)}s"
                else:
                    label="Listening" if mic else "Sharing"
        elif t.deadline and t.deadline-now<5:
            label="Still closing"
            warning=True
            target=1.
        mode="live" if live else "idle"
        blue=1. if live else 0.
        if label=="Still sharing" and t.idle_request and now-t.idle_request<1:
            mode,blue,label="idle",0.,"Stopping…"
        elif t.state in ("permission","opening","busy"):
            mode="pending"
        elif t.state=="disabled":
            mode="disabled"
        elif t.state=="failed" or label in ("No response","Still sharing","Still closing"):
            mode="error"
        elif live and not (local.busy or t.working or self.awaiting):
            limit=self.clock.limits[int(mic)]
            if limit:
                blue=min(1.,max(0.,(limit-elapsed)/min(15,limit)))
        if t.state=="waiting" and mode!="error":
            mode="error"
            label="Mic unavailable · "+label if label!="Mic unavailable" else label
        if now<self.clock.until and not warning and not local.busy and mode!="error":
            label=self.clock.notice
        self.update_send(label,mode,blue)
        heat=max(target,self.heat-dt/1.4) if target<self.heat else min(target,self.heat+dt*2)
        if heat!=self.heat:
            self.heat=heat
            self.art.queue_draw()
        return True
