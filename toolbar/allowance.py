"""Read recurring Codex limits without opening a Skydive session."""
from datetime import datetime
import json
import math
from pathlib import Path
import shutil
import subprocess
import threading
import time

from gi.repository import GLib


def windows(result):
    buckets = result.get("rateLimitsByLimitId")
    limits = buckets.get("codex") if buckets else result.get("rateLimits")
    rows = []
    for slot in ("primary", "secondary"):
        window = (limits or {}).get(slot) or {}
        used = window.get("usedPercent")
        minutes = window.get("windowDurationMins")
        reset = window.get("resetsAt")
        if type(used) not in (int, float) or not math.isfinite(used) or used < 0:
            continue
        if type(minutes) is not int or minutes <= 0:
            continue
        if type(reset) is not int or not 0 < reset < 253402214400:
            reset = None
        rows.append((minutes, max(0, 100 - used), reset))
    return sorted(rows)


def read_limits():
    exe = shutil.which("codex") or str(Path.home() / ".local/bin/codex")
    with subprocess.Popen([exe, "app-server"], cwd=Path.home(), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True) as proc:
        timer = threading.Timer(12, proc.kill)
        timer.start()
        try:
            def send(**data):
                print(json.dumps(data), file=proc.stdin, flush=True)

            send(id=1, method="initialize", params={"clientInfo": {"name": "skydive_tray", "version": "1"}})
            for line in proc.stdout:
                reply = json.loads(line)
                if reply.get("id") == 1:
                    if "error" in reply:
                        break
                    send(method="initialized")
                    send(id=2, method="account/rateLimits/read", params={})
                elif reply.get("id") == 2:
                    return windows(reply.get("result") or {})
            return []
        finally:
            timer.cancel()
            proc.terminate()
            try:
                proc.wait(timeout=1)
            except subprocess.TimeoutExpired:
                proc.kill()


def tint(left):
    # Blue through half, then amber at one fifth, then red.
    stops = [(50, (16, 121, 240)), (20, (237, 143, 12)), (0, (214, 26, 45))]
    for (high, a), (low, b) in zip(stops, stops[1:]):
        if left >= low:
            t = max(0, (high - left) / (high - low))
            return tuple((x + (y - x) * t) / 255 for x, y in zip(a, b))


def draw_ring(cr, rows):
    cr.set_line_width(3.5)
    step = math.tau / max(1, len(rows))
    gap = .22 if len(rows) > 1 else 0
    for i, (_, left, _) in enumerate(rows or [(0, 0, None)]):
        start = -math.pi / 2 + step * i + gap / 2
        end = start + step - gap
        cr.set_source_rgb(.80, .84, .89)
        cr.arc(0, 0, 11.5, start, end)
        cr.stroke()
        if left:
            cr.set_source_rgb(*tint(left))
            cr.arc(0, 0, 11.5, start, start + (end - start) * left / 100)
            cr.stroke()
        elif rows:
            # Distinguish exhaustion from missing data.
            cr.set_source_rgb(*tint(0))
            cr.arc(0, 0, 11.5, start, start + .12)
            cr.stroke()


def summary(rows, checked):
    if not rows:
        return "Codex allowance unavailable"
    lines = ["Codex allowance · checked " + datetime.fromtimestamp(checked).strftime("%H:%M")]
    for i, (minutes, left, reset) in enumerate(rows):
        period = {10080: "Weekly", 1440: "Daily"}.get(minutes)
        period = period or (f"{minutes // 60}h" if minutes % 60 == 0 else f"{minutes} min")
        side = ("Right · " if i == 0 else "Left · ") if len(rows) == 2 else ""
        renewal = datetime.fromtimestamp(reset).strftime(" · renews %a %d %b %H:%M") if reset else ""
        lines.append(f"{side}{period} · {left:g}% left{renewal}")
    return "\n".join(lines)


class Allowance:
    def __init__(self, bar):
        self.bar = bar
        self.rows = []
        self.checked = 0
        self.timer = None
        self.busy = self.pending = False
        self.refresh()

    def connected(self):
        if self.timer is None:
            self.timer = GLib.timeout_add_seconds(300, self.periodic)
        self.tooltip()

    def periodic(self):
        self.refresh()
        return True

    def disconnected(self):
        if self.timer is not None:
            GLib.source_remove(self.timer)
            self.timer = None
        self.refresh(after_close=True)

    def refresh(self, after_close=False):
        if self.busy:
            self.pending |= after_close
            return
        self.busy = True
        self.tooltip()
        threading.Thread(target=self.fetch, daemon=True).start()

    def fetch(self):
        try:
            rows = read_limits()
        except (OSError, ValueError, TypeError, AttributeError, OverflowError, subprocess.SubprocessError):
            rows = []
        GLib.idle_add(self.finish, rows)

    def finish(self, rows):
        self.rows, self.checked, self.busy = rows, time.time(), False
        self.bar.art.queue_draw()
        self.tooltip()
        if self.pending:
            self.pending = False
            self.refresh()

    def tooltip(self):
        action = "Disconnect and stop sharing" if self.bar.tray.child else "Click to refresh allowance"
        detail = "Checking Codex allowance…" if self.busy else summary(self.rows, self.checked)
        self.bar.stop.set_tooltip_text(action + "\n" + detail)
