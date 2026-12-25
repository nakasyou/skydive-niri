"""Local end-of-utterance detection for 16 kHz mono signed 16-bit PCM."""
import ctypes as c
import os
import select
import subprocess
import time

FRAME = 640  # 20 ms at 16 kHz
MAX_SECONDS = 60


class Pause:
    def __init__(self, seconds=1.2):
        self.frames = round(seconds * 50)
        self.voiced = 0
        self.quiet = 0
        self.started = False

    def feed(self, speech):
        if speech:
            self.voiced += 1
            self.quiet = 0
            if self.voiced >= 4:
                self.started = True
        else:
            self.voiced = 0
            self.quiet += 1
        return self.started and self.quiet >= self.frames


class WebRTC:
    def __init__(self):
        lib = self.lib = c.CDLL("libwebrtc-audio-processing-2.so.1")
        lib.WebRtcVad_Create.restype = c.c_void_p
        lib.WebRtcVad_Init.argtypes = [c.c_void_p]
        lib.WebRtcVad_set_mode.argtypes = [c.c_void_p, c.c_int]
        lib.WebRtcVad_Process.argtypes = [c.c_void_p, c.c_int, c.c_char_p, c.c_size_t]
        lib.WebRtcVad_Free.argtypes = [c.c_void_p]
        lib.WebRtcVad_Free.restype = None
        self.handle = lib.WebRtcVad_Create()
        if not self.handle:
            raise OSError("VAD unavailable")
        if lib.WebRtcVad_Init(self.handle) or lib.WebRtcVad_set_mode(self.handle, 2):
            self.close()
            raise OSError("VAD initialization failed")

    def __call__(self, frame):
        return self.lib.WebRtcVad_Process(self.handle, 16000, frame, FRAME // 2) == 1

    def close(self):
        self.lib.WebRtcVad_Free(self.handle)


def capture_clip(proc, detector=WebRTC, seconds=1.2, progress=None):
    pause = Pause(seconds)
    last = None
    audio = bytearray()
    deadline = time.monotonic() + MAX_SECONDS
    offset = 0
    vad = None
    try:
        try:
            vad = detector()
        except (OSError, AttributeError):
            pass  # Manual stop and the hard duration limit remain available.
        while len(audio) < 32000 * MAX_SECONDS:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([proc.stdout], [], [], left)[0]:
                break
            data = os.read(proc.stdout.fileno(), 4096)
            if not data:
                break
            audio.extend(data)
            while vad and offset + FRAME <= len(audio):
                frame = bytes(audio[offset:offset + FRAME])
                offset += FRAME
                finished = pause.feed(vad(frame))
                if progress and pause.started:
                    left = (pause.frames - pause.quiet + 49) // 50 if pause.quiet >= 10 else None
                    if left != last:
                        progress(left)
                        last = left
                if finished:
                    return bytes(audio[:offset])
        return bytes(audio[:32000 * MAX_SECONDS])
    finally:
        if vad:
            vad.close()
        proc.terminate()
        proc.stdout.close()
        try:
            proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
