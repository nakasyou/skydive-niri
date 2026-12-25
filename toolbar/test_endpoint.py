"""Check pause handling with a fake recorder and no microphone or network."""
import subprocess
import sys
from endpoint import FRAME, Pause, capture_clip

gate = Pause()
assert not any(gate.feed(False) for _ in range(150))
assert not any(gate.feed(True) for _ in range(3))
assert not any(gate.feed(False) for _ in range(65))
assert not any(gate.feed(True) for _ in range(40))
assert not any(gate.feed(False) for _ in range(59))
assert not gate.feed(True)
assert not any(gate.feed(False) for _ in range(59))
assert gate.feed(False)

class Fake:
    def __call__(self, frame):
        return frame[0] != 0
    def close(self):
        pass

def recorder():
    return subprocess.Popen([sys.executable, "-c",
        "import sys,time; sys.stdout.buffer.write(bytes([1])*6400+bytes(64000)); time.sleep(0.5)"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)

proc = recorder()
assert len(capture_clip(proc, Fake)) == 70 * FRAME
assert proc.poll() is not None
proc = recorder()
proc.terminate()
assert capture_clip(proc) == b""
print("Leading silence, short gaps, continued speech, pause, manual stop and cleanup passed")

for delay in (2,5):
    gate = Pause(delay)
    for i in range(10):
        gate.feed(True)
    for i in range(50*delay-1):
        assert not gate.feed(False)
    assert not gate.feed(True)
    for i in range(50*delay-1):
        assert not gate.feed(False)
    assert gate.feed(False)
print("Two and five second silence and speech reset passed")
