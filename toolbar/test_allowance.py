"""Offline fixtures. No account, audio or desktop connection."""
from unittest.mock import Mock, patch
import unittest
import cairo
from allowance import Allowance, draw_ring, summary, tint, windows


class Tests(unittest.TestCase):
    def test_limits(self):
        weekly = dict(usedPercent=88, windowDurationMins=10080, resetsAt=1800000000)
        short = dict(usedPercent=10, windowDurationMins=300)
        data = dict(rateLimits=dict(primary=weekly), rateLimitResetCredits=dict(availableCount=5))
        self.assertEqual(windows(data), [(10080, 12, 1800000000)])
        data["rateLimitsByLimitId"] = dict(other=dict(primary=weekly))
        self.assertEqual(windows(data), [])
        data["rateLimitsByLimitId"]["codex"] = dict(primary=weekly, secondary=short)
        rows = windows(data)
        self.assertEqual(rows, [(300, 90, None), (10080, 12, 1800000000)])
        self.assertIn("Right · 5h · 90% left", summary(rows, 100))
        self.assertIn("Left · Weekly · 12% left", summary(rows, 100))
        self.assertNotIn("credit", summary(rows, 100))
        self.assertEqual(windows(dict(rateLimits=dict(primary=dict(usedPercent=-1,windowDurationMins=10)))), [])

    def test_remaining_arc_clockwise(self):
        surface = cairo.ImageSurface(cairo.FORMAT_ARGB32, 34, 40)
        ctx = cairo.Context(surface)
        ctx.translate(17, 20)
        draw_ring(ctx, [(10080, 12, None)])
        pixels = bytes(surface.get_data())
        def coloured(x):
            offset = (9 * 34 + x) * 4
            rgb = pixels[offset:offset + 3]
            return max(rgb) - min(rgb) > 60
        self.assertTrue(coloured(21))
        self.assertFalse(coloured(12))

    def test_ring(self):
        self.assertEqual(tint(50), tint(100))
        self.assertGreater(tint(10)[0], tint(10)[2])
        for levels in ([], [0], [12], [50], [100], [15, 90]):
            surface = cairo.ImageSurface(cairo.FORMAT_ARGB32, 34, 40)
            ctx = cairo.Context(surface)
            ctx.translate(17, 20)
            draw_ring(ctx, [(60, x, None) for x in levels])
            pixels = bytes(surface.get_data())
            self.assertTrue(any(pixels))
            for y in range(14, 26):
                self.assertFalse(any(pixels[(34*y+11)*4:(34*y+23)*4]))

    @patch("allowance.GLib")
    @patch("allowance.threading.Thread")
    def test_polling(self, thread, glib):
        bar = Mock()
        bar.tray.child = None
        meter = Allowance(bar)
        self.assertEqual(thread.call_count, 1)
        meter.finish([])
        glib.timeout_add_seconds.assert_not_called()
        bar.tray.child = True
        meter.connected()
        meter.connected()
        glib.timeout_add_seconds.assert_called_once_with(300, meter.periodic)
        self.assertTrue(meter.periodic())
        self.assertEqual(thread.call_count, 2)
        bar.tray.child = None
        meter.disconnected()
        glib.source_remove.assert_called_once()
        self.assertEqual(thread.call_count, 2)
        meter.finish([])
        self.assertEqual(thread.call_count, 3)
        meter.finish([])
        self.assertIsNone(meter.timer)
        meter.refresh()
        self.assertEqual(thread.call_count, 4)


if __name__ == "__main__":
    unittest.main()
