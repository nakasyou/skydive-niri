"""Private D-Bus test peer. The only source is a synthetic PipeWire test pattern."""
import os
import socket
import sys
from pathlib import Path
from gi.repository import Gio, GLib

runtime = os.environ["SDN_TEST_DIR"]
assert runtime == os.environ["HOME"] == os.environ["PIPEWIRE_RUNTIME_DIR"]
assert os.environ["DBUS_SESSION_BUS_ADDRESS"].startswith("unix:path=" + runtime + "/")
node = int(sys.argv[1])
path = "/org/freedesktop/portal/desktop"
session = path + "/session/mock/one"
bus = Gio.bus_get_sync(Gio.BusType.SESSION)
V = GLib.Variant
requests = 0
modifiers = []
loop = GLib.MainLoop()


def method(conn, sender, obj, interface, name, args, call):
    global requests, session
    print(name, flush=True)
    if name == "ConnectToEIS" and requests <= 12:
        return call.return_dbus_error("org.freedesktop.DBus.Error.NotSupported", "No EIS")
    if name in ("ConnectToEIS", "OpenPipeWireRemote"):
        with socket.socket(socket.AF_UNIX) as stream:
            stream.connect(runtime + ("/pipewire-0" if name == "OpenPipeWireRemote" else "/test-eis"))
            fds = Gio.UnixFDList.new()
            index = fds.append(stream.fileno())
            return call.return_value_with_unix_fd_list(V("(h)", (index,)), fds)
    if name.startswith("Notify") or name == "Close":
        if name == "NotifyKeyboardKeycode":
            key, pressed = args.unpack()[2:]
            if key in (29, 42):
                modifiers.append((key, pressed))
                if (key, pressed) == (42, 0):
                    def acknowledge():
                        Path(runtime, "shift-ack").touch()
                        call.return_value(V("()", ()))
                        return False
                    GLib.timeout_add(100, acknowledge)
                    return
                if (key, pressed) == (29, 0):
                    assert Path(runtime, "shift-ack").exists()
                return call.return_value(V("()", ()))
            assert key == 30
            if pressed:
                GLib.timeout_add(120, lambda: call.return_value(V("()", ())) or False)
                return
            Path(runtime, "key-released").touch()
        if name == "NotifyPointerMotionAbsolute":
            assert Path(runtime, "key-released").exists()
            assert modifiers == [(42, 1), (29, 1), (42, 0), (29, 0)]
            if args.unpack()[2:] == (node, 200.0, 150.0):
                # Let PipeWire deliver the injected motion before the D-Bus reply.
                Path(runtime, "cursor-echo").touch()
                GLib.timeout_add(150, lambda: call.return_value(V("()", ())) or False)
                return
            assert args.unpack()[2:] == (node, 123.0, 234.0)
            Path(runtime, "cursor-moved").touch()
            GLib.timeout_add(550, lambda: bus.emit_signal(sender, session,
                "org.freedesktop.portal.Session", "Closed", V("(a{sv})", ({},))) and False)
        return call.return_value(V("()", ()))
    data = {}
    if name == "CreateSession":
        session = path + "/session/" + sender[1:].replace(".", "_") + "/" + args.unpack()[0]["session_handle_token"]
        register("Session", {}, {"Close": ("", "")})
        data["session_handle"] = V("s", session)
    else:
        assert args.unpack()[0] == session
    if name == "Start":
        data["devices"] = V("u", 3)
        screen = {"mapping_id": V("s", "fixture-display"), "size": V("(ii)", (640, 360)), "position": V("(ii)", (0, 0))}
        data["streams"] = V("a(ua{sv})", [(node, screen)])
    requests += 1
    handle = path + "/request/" + sender[1:].replace(".", "_") + "/" + args.unpack()[-1]["handle_token"]
    call.return_value(V("(o)", (handle,)))
    code = int(name == "Start" and requests == 4)
    bus.emit_signal(sender, handle, "org.freedesktop.portal.Request",
                    "Response", V("(ua{sv})", (code, data)))


def register(suffix, props, methods):
    xml = '<node><interface name="org.freedesktop.portal.' + suffix + '">'
    for name in props:
        xml += f'<property name="{name}" type="u" access="read"/>'
    for name, (inputs, output) in methods.items():
        xml += f'<method name="{name}">'
        for arg in inputs.split():
            xml += f'<arg direction="in" type="{arg}"/>'
        if output:
            xml += f'<arg direction="out" type="{output}"/>'
        xml += "</method>"
    info = Gio.DBusNodeInfo.new_for_xml(xml + "</interface></node>")
    bus.register_object(session if suffix == "Session" else path, info.interfaces[0],
                        method, lambda *args: V("u", props[args[-1]]), None)


register("RemoteDesktop", {"version": 2, "AvailableDeviceTypes": 3}, {
    "CreateSession": ("a{sv}", "o"), "SelectDevices": ("o a{sv}", "o"),
    "Start": ("o s a{sv}", "o"), "ConnectToEIS": ("o a{sv}", "h"),
    "NotifyPointerMotionAbsolute": ("o a{sv} u d d", ""),
    "NotifyKeyboardKeycode": ("o a{sv} i u", ""),
    "NotifyPointerButton": ("o a{sv} i u", "")})
register("ScreenCast", {"version": 4, "AvailableSourceTypes": 1, "AvailableCursorModes": 5}, {
    "SelectSources": ("o a{sv}", "o"), "OpenPipeWireRemote": ("o a{sv}", "h")})
register("Session", {}, {"Close": ("", "")})
Gio.bus_own_name_on_connection(bus, "org.freedesktop.portal.Desktop", Gio.BusNameOwnerFlags.NONE,
                               lambda *_: print("ready", flush=True), None)
loop.run()
