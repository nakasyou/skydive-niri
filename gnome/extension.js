import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import St from 'gi://St';
import Pango from 'gi://Pango';
import PangoCairo from 'gi://PangoCairo';
import Cairo from 'cairo';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension, gettext as _} from 'resource:///org/gnome/shell/extensions/extension.js';
import {parseScene} from './scene.js';

const name = 'org.gnome.Shell.Extensions.SdnControls';
const path = '/org/gnome/Shell/Extensions/SdnControls';
const xml = '<node><interface name="' + name + '">' +
    '<method name="Command"><arg type="s" direction="in"/><arg type="s" direction="out"/></method>' +
    '<signal name="Event"><arg type="s"/></signal></interface></node>';
const utf8 = hex => new TextDecoder().decode(Uint8Array.from(hex.match(/../g) ?? [], b => parseInt(b, 16)));
const hex = text => Array.from(new TextEncoder().encode(text), b => b.toString(16).padStart(2, '0')).join('');
const pill = 'background-color: rgba(20,23,32,0.96); color: white; padding: 10px; border-radius: 18px; spacing: 12px;';

function color(cr, value) {
    const [r, g, b, a = 1] = value.slice(1).match(/../g).map(c => parseInt(c, 16) / 255);
    cr.setSourceRGBA(r, g, b, a);
}

function paint(cr, scene, w, h) {
    if (!scene) return;
    cr.save();
    cr.scale(w / scene.width, h / scene.height);
    for (const c of scene.canvases) {
        color(cr, '#191e2ce8');
        cr.rectangle(c.x, c.y, c.width, c.height);
        cr.fill();
    }
    for (const s of scene.shapes) {
        cr.save();
        if (s.canvas) {
            const c = scene.canvases.find(item => item.id === s.canvas);
            cr.translate(c.x, c.y);
            cr.rectangle(0, 0, c.width, c.height);
            cr.clip();
        }
        const [{x, y}, end] = s.points;
        cr.setLineWidth(s.width);
        cr.setLineCap(Cairo.LineCap.ROUND);
        if (s.text) {
            const layout = PangoCairo.create_layout(cr);
            layout.set_font_description(Pango.FontDescription.from_string('Sans ' + (s.size ?? 16) + 'px'));
            layout.set_text(s.text, -1);
            const [width, height] = layout.get_pixel_size();
            const [padX, padY] = s.kind === 'platter' ? [6, 4] : [2, 2];
            color(cr, s.fill);
            cr.rectangle(x - padX, y - padY, width + 2 * padX, height + 2 * padY);
            cr.fill();
            color(cr, s.stroke);
            cr.moveTo(x, y);
            PangoCairo.show_layout(cr, layout);
        } else {
            if (['arc', 'circle'].includes(s.kind)) {
                const rad = Math.PI / 180;
                if (s.end < s.start) cr.arcNegative(x, y, s.radius, s.start * rad, s.end * rad);
                else cr.arc(x, y, s.radius, s.start * rad, s.end * rad);
            } else if (['line', 'polyline', 'eraser'].includes(s.kind)) {
                cr.moveTo(x, y);
                for (const p of s.points) cr.lineTo(p.x, p.y);
            } else cr.rectangle(x, y, end.x - x, end.y - y);
            if (s.kind === 'eraser') cr.setOperator(Cairo.Operator.CLEAR);
            else {
                color(cr, s.fill);
                cr.fillPreserve();
                color(cr, s.stroke);
            }
            cr.stroke();
        }
        cr.restore();
    }
    cr.restore();
}

export default class SdnControls extends Extension {
    enable() {
        this.service = Gio.DBusExportedObject.wrapJSObject(xml, this);
        this.service.export(Gio.DBus.session, path);
        this.bus = Gio.bus_own_name_on_connection(Gio.DBus.session, name, Gio.BusNameOwnerFlags.NONE, null, null);
        this.changed = Main.layoutManager.connect('monitors-changed', () => this.stop());
    }

    disable() {
        Main.layoutManager.disconnect(this.changed);
        this.stop();
        this.service.unexport();
        Gio.bus_unown_name(this.bus);
    }

    notifyClient(message) {
        if (this.owner)
            Gio.DBus.session.emit_signal(this.owner, path, name, 'Event', new GLib.Variant('(s)', [message]));
    }

    stop() {
        if (!this.owner) return;
        this.notifyClient('ui_close');
        this.owner = null;
        Gio.bus_unwatch_name(this.watch);
        this.finishReview();
        for (const actor of [this.area, this.bar, this.review]) {
            if (actor) {
                Main.layoutManager.removeChrome(actor);
                actor.destroy();
            }
        }
        this.area = this.bar = this.review = this.scene = null;
        this.taskTitle = '';
    }

    updateBar() {
        this.entry.hint_text = this.taskTitle || (this.mic ? _('Speak or type…') : _('Ask Skydive'));
        this.micButton.label = this.mic ? _('Mic on') : _('Mic off');
    }

    open(sender, [width, height, x, y]) {
        const m = Main.layoutManager.monitors.find(o =>
            o.x === x && o.y === y && o.width === width && o.height === height);
        if (!m || this.owner) throw Error('Monitor unavailable or already in use');
        this.owner = sender;
        this.watch = Gio.bus_watch_name_on_connection(Gio.DBus.session, sender, 0, null, () => this.stop());
        this.monitor = m;
        this.pointer = null;
        this.angle = 0;
        this.mic = false;
        this.taskTitle = '';
        this.area = new St.DrawingArea({x, y, width, height, reactive: false});
        this.area.connect('repaint', area => {
            const cr = area.get_context();
            try {
                paint(cr, this.scene, width, height);
                if (this.pointer) {
                    cr.translate(...this.pointer);
                    cr.rotate(this.angle);
                    cr.moveTo(0, 0); cr.lineTo(6, 24); cr.lineTo(12, 13); cr.lineTo(24, 8);
                    cr.closePath();
                    color(cr, '#4199ff'); cr.fillPreserve();
                    color(cr, '#ffffff'); cr.setLineWidth(2); cr.stroke();
                }
            } finally { cr.$dispose(); }
        });
        Main.layoutManager.addTopChrome(this.area, {affectsInputRegion: false});
        const w = Math.min(560, width);
        this.bar = new St.BoxLayout({x: x + (width - w) / 2, y: y + 40, width: w, style: pill, reactive: true});
        this.entry = new St.Entry({x_expand: true, can_focus: true});
        this.entry.clutter_text.connect('activate', () => {
            const text = this.entry.get_text();
            const size = new TextEncoder().encode(text.replace(/^[ \t\r\n\f\v]+|[ \t\r\n\f\v]+$/g, '')).length;
            if (!size || size > 8192) {
                Main.notify('Skydive', _('Input must be 1–8192 UTF-8 bytes'));
                return;
            }
            if (text) this.notifyClient('ui_text ' + hex(text));
            this.entry.set_text('');
        });
        this.bar.add_child(this.entry);
        this.micButton = new St.Button({can_focus: true});
        this.updateBar();
        this.micButton.connect('clicked', () => this.notifyClient('ui_mic ' + Number(!this.mic)));
        this.bar.add_child(this.micButton);
        const close = new St.Button({label: _('Stop'), can_focus: true});
        close.connect('clicked', () => this.stop());
        this.bar.add_child(close);
        Main.layoutManager.addTopChrome(this.bar);
        this.review = new St.BoxLayout({style: pill, visible: false, reactive: true});
        this.accept = new St.Button({can_focus: true});
        this.accept.connect('clicked', () => this.finishReview('ok'));
        const cancel = new St.Button({label: _('Cancel'), can_focus: true});
        cancel.connect('clicked', () => this.finishReview('cancel'));
        this.review.add_child(this.accept);
        this.review.add_child(cancel);
        Main.layoutManager.addTopChrome(this.review);
        return 'ui_ready 1';
    }

    finishReview(outcome) {
        if (this.timer) GLib.Source.remove(this.timer);
        this.timer = 0;
        this.review?.hide();
        if (outcome) this.notifyClient('ui_confirm_' + outcome);
    }

    command(sender, line) {
        const [op, ...args] = line.split(' ');
        if (op === 'open') return this.open(sender, args.map(Number));
        if (sender !== this.owner) throw Error('No active session');
        const [a, b, ms, label] = args;
        switch (op) {
        case 'scene': {
            const scene = parseScene(line.slice(7 + a.length));
            if (!scene) return 'scene ' + a + ' err';
            this.scene = scene;
            this.area.queue_repaint();
            return 'scene ' + a + ' ok';
        }
        case 'task_hex': case 'task_clear':
            this.taskTitle = op === 'task_hex' ? utf8(a) : '';
            this.updateBar();
            break;
        case 'mic_state':
            this.mic = a === '1';
            this.updateBar();
            break;
        case 'move': case 'click': this.pointer = [+a, +b]; break;
        case 'hide': this.pointer = null; break;
        case 'angle': this.angle = Number(a) * Math.PI / 180; break;
        case 'confirm_cancel': this.finishReview(); break;
        case 'confirm_hex': {
            this.finishReview();
            this.pointer = [+a, +b];
            this.accept.label = utf8(label);
            const m = this.monitor;
            this.review.set_position(m.x + Math.max(0, Math.min(+a, m.width - 360)),
                m.y + Math.max(0, Math.min(+b + 20, m.height - 80)));
            this.review.show();
            this.timer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, Math.max(1, Math.min(+ms, 10000)), () => {
                this.timer = 0;
                this.finishReview(this.review.mapped && !Main.overview.visible && !Main.sessionMode.isLocked ? 'elapsed' : 'cancel');
                return GLib.SOURCE_REMOVE;
            });
            break;
        }
        }
        this.area.queue_repaint();
        return '';
    }

    CommandAsync([line], invocation) {
        const sender = invocation.get_sender();
        try {
            if (line.length > 1048576) throw Error('Command too large');
            invocation.return_value(new GLib.Variant('(s)', [this.command(sender, line)]));
        } catch (e) {
            if (sender === this.owner) this.stop();
            invocation.return_dbus_error(name + '.Error', e.message);
        }
    }
}
