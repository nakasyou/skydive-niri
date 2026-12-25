"""Offline rotation and release tests. Run with dbus-run-session."""
import os
import unittest
from unittest.mock import Mock
from desktop_access import DesktopAccess, V


class AccessTests(unittest.TestCase):
    def setUp(self):
        self.access = a = DesktopAccess(Mock())
        a._close = Mock()
        self.requests = []
        self.number = 0

        def respond(interface, method, args=(), **options):
            self.requests.append((method, {k: v.unpack() for k, v in options.items()}))
            if method == "CreateSession":
                return V("a{sv}", {"session_handle": V("s", "/test")})
            if method == "Start":
                self.number += 1
                return V("a{sv}", {"devices": V("u", 3), "restore_token": V("s", str(self.number)),
                                    "streams": V("a(ua{sv})", [(7, {"size": V("(ii)", (800, 600))})])})
        a._request = respond
        a._fd = Mock(side_effect=lambda *_: os.open(os.devnull, os.O_RDONLY))

    def test_rotation(self):
        a = self.access
        a.prepare()
        self.assertIsNone(a.session)
        a._fd.assert_not_called()
        for _ in range(2):
            with a.worker() as (fds, streams):
                self.assertNotIn("restore_token", streams)
                self.assertEqual(len(fds), 2)
            for fd in fds:
                self.assertRaises(OSError, os.fstat, fd)
            a.close()
        devices = [opts for method, opts in self.requests if method == "SelectDevices"]
        self.assertEqual([d["persist_mode"] for d in devices], [1, 1, 1])
        self.assertEqual([d.get("restore_token") for d in devices], [None, "1", "2"])
        self.assertEqual(a._close.call_count, 3)
        a.forget()
        self.assertIsNone(a.token)

    def test_revoked(self):
        a = self.access
        a.open()
        a._lost(None, None, "/test")
        a.revoked.assert_called_once()
        self.assertIsNone(a.session)
        self.assertIsNone(a.token)

    def test_decline(self):
        a = self.access
        a.prepare()
        a._request = Mock(side_effect=OSError())
        self.assertRaises(OSError, a.prepare)
        self.assertIsNone(a.token)
        a._fd.assert_not_called()

    def test_partial_failure(self):
        a = self.access
        fd = os.open(os.devnull, os.O_RDONLY)
        a._fd.side_effect = [fd, OSError()]
        with self.assertRaises(OSError), a.worker():
            self.fail()
        self.assertRaises(OSError, os.fstat, fd)
        self.assertIsNone(a.session)


if __name__ == "__main__":
    unittest.main()
