"""Temporary XDG RemoteDesktop approval owned by the tray's D-Bus connection."""
from contextlib import contextmanager
import os
from uuid import uuid4

from gi.repository import Gio, GLib

DEST = "org.freedesktop.portal.Desktop"
PATH = "/org/freedesktop/portal/desktop"
RD = "org.freedesktop.portal.RemoteDesktop"
SC = "org.freedesktop.portal.ScreenCast"
SESSION = "org.freedesktop.portal.Session"
REQUEST = "org.freedesktop.portal.Request"
V = GLib.Variant


class DesktopAccess:
    def __init__(self, revoked):
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.revoked = revoked
        self.token = self.session = self.wait = None
        self.watch = 0

    def supported(self):
        try:
            result = self.bus.call_sync(DEST, PATH, "org.freedesktop.DBus.Properties", "Get",
                                        V("(ss)", (RD, "version")), None, 0, 3000, None)
            return result.unpack()[0] >= 2
        except GLib.Error:
            return False

    def _close(self, path, interface):
        try:
            self.bus.call_sync(DEST, path, interface, "Close", None, None, 0, 2000, None)
        except GLib.Error:
            pass  # Already gone on revocation or portal shutdown.

    def _request(self, interface, method, args=(), **options):
        loop = GLib.MainLoop()
        response = None
        def receive(bus, sender, path, iface, signal, params):
            nonlocal response
            if path == handle:
                response = params
                loop.quit()

        options["handle_token"] = V("s", "sdn_" + uuid4().hex)
        signature = ("o" if args else "") + ("s" if len(args) == 2 else "")
        data = V("(" + signature + "a{sv})", (*args, options))
        sub = self.bus.signal_subscribe(DEST, REQUEST, "Response", None, None, 0, receive)
        try:
            handle, = self.bus.call_sync(DEST, PATH, interface, method, data, None, 0, 5000, None).unpack()
            self.wait = loop
            timeout = GLib.timeout_source_new_seconds(120)
            timeout.set_callback(lambda *_: loop.quit())
            timeout.attach(None)
            try:
                loop.run()
            finally:
                timeout.destroy()
                self.wait = None
            if response is None:
                self._close(handle, REQUEST)
                raise OSError("Desktop request cancelled")
            if response.get_child_value(0).get_uint32():
                raise OSError("Desktop access declined")
            return response.get_child_value(1)
        finally:
            self.bus.signal_unsubscribe(sub)

    def _lost(self, bus, sender, path, *args):
        if path == self.session:
            self.forget()
            self.revoked()

    def close(self):
        if self.watch:
            self.bus.signal_unsubscribe(self.watch)
            self.watch = 0
        if self.session:
            path, self.session = self.session, None
            self._close(path, SESSION)

    def forget(self):
        self.token = None
        if self.wait:
            self.wait.quit()
        self.close()

    def open(self):
        opts = dict(types=V("u", 3), persist_mode=V("u", 1))
        if self.token:
            opts["restore_token"] = V("s", self.token)
            self.token = None  # single use, even across worker restarts
        created = self._request(RD, "CreateSession", session_handle_token=V("s", "sdn_" + uuid4().hex))
        self.session = created.unpack()["session_handle"]
        self.watch = self.bus.signal_subscribe(DEST, SESSION, "Closed", self.session, None, 0, self._lost)
        self._request(RD, "SelectDevices", (self.session,), **opts)
        self._request(SC, "SelectSources", (self.session,), types=V("u", 1), cursor_mode=V("u", 4))
        started = self._request(RD, "Start", (self.session, ""))
        result = started.unpack()
        if result.get("devices", 0) & 3 != 3 or len(result.get("streams", ())) != 1:
            raise OSError("Please allow keyboard, pointer and one monitor")
        self.token = result.get("restore_token")
        return started.lookup_value("streams", None).print_(True)

    def prepare(self):
        try:
            self.open()
        finally:
            self.close()

    def _fd(self, interface, method):
        result, files = self.bus.call_with_unix_fd_list_sync(
            DEST, PATH, interface, method, V("(oa{sv})", (self.session, {})),
            GLib.VariantType.new("(h)"), 0, 5000, None, None)
        return files.get(result.unpack()[0])

    @contextmanager
    def worker(self):
        fds = []
        try:
            streams = self.open()
            fds.append(self._fd(RD, "ConnectToEIS"))
            fds.append(self._fd(SC, "OpenPipeWireRemote"))
            yield tuple(fds), streams
        except BaseException:
            self.close()
            raise
        finally:
            for fd in fds:
                os.close(fd)
