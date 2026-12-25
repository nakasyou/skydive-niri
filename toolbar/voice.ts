// One child per explicit start. Only fixed status codes leave this process.
import { SkydiveSession } from "../src/main";
import { Desktop } from "../src/desktop/desktop";
import { backendFactory } from "../src/desktop/native";
import { detector } from "./speech";
import { createInterface } from "node:readline";

type Voice = Pick<SkydiveSession, "connected" | "sendText" | "busy" | "connect" | "getMicStatus" | "toggleMic" | "close">;

export function control(session: Voice, report: (status: string) => void, finish: (code: number) => void) {
  let prompt = "";
  function submit() {
    if (!prompt || !ready || stopping || !session.connected || session.busy) return;
    const text = prompt;
    prompt = "";
    try { session.sendText(text); report("submitted"); }
    catch { report("send-failed"); }
  }
  let stopping = false, ready = false;
  const stop = async (code = 0) => {
    if (stopping) return;
    stopping = true;
    clearInterval(timer);
    report("closing");
    try { await session.close("tray disconnect"); }
    catch { code = 1; }
    finish(code);
  };
  function status() {
    if (stopping || !ready) return;
    if (!session.connected) return void stop();
    submit();
    report(session.busy || prompt ? "working" : "available");
    const mic = session.getMicStatus();
    report(!mic.active ? "muted" : mic.packets && mic.lastPacketAgoMs < 2000 ? "streaming" : "waiting");
  }
  const timer = setInterval(status, 500);
  return {
    async start(mic = true) {
      try {
        if (stopping) return;
        await session.connect(mic);
        ready = true;
        status();
      } catch { await stop(1); }
    },
    text(text: string) {
      if (!text.trim() || stopping || prompt) return report("send-failed");
      prompt = text;
      submit();
    },
    idleStop(voice = false, recentSpeech = false) {
      if (ready && !prompt && !recentSpeech && session.getMicStatus().active === voice &&
          !session.busy) void stop();
      else report("idle-cancelled");
    },
    mic() {
      if (!ready || stopping || !session.connected) return;
      session.toggleMic();
      status();
    },
    stop,
  };
}

if (import.meta.main) {
  // Keep model text and console output out of the tray status stream.
  const status = process.stdout.write.bind(process.stdout);
  process.stdout.write = () => true;
  console.log = console.error;
  const desktop = new Desktop(backendFactory({capture: "pipewire", input: "libei", overlay: "wayland"}));
  const session = new SkydiveSession(desktop);
  let last = -Infinity;
  try {
    const vad = detector();
    session.speechMonitor = chunk => {
      if (vad.feed(chunk) && performance.now()-last > 200) {
        last = performance.now();
        status("speech\n");
      }
    };
  } catch { status("vad-unavailable\n"); }
  const voice = control(session, s => status(s + "\n"), code => process.exit(code));
  const input = createInterface({input: process.stdin});
  let started = false;
  input.on("line", line => {
    if ((line === "start" || line === "text-start") && !started) {
      started = true;
      void voice.start(line === "start");
    } else if (line === "mic") voice.mic();
    else if (line === "idle-stop") voice.idleStop();
    else if (line === "voice-idle-stop") voice.idleStop(true, performance.now()-last < 750);
    else if (line.startsWith("text ")) voice.text(Buffer.from(line.slice(5), "base64").toString("utf8"));
    else if (line === "stop") void voice.stop();
  });
  input.on("close", () => void voice.stop());
  process.on("SIGTERM", () => void voice.stop());
  process.on("SIGINT", () => void voice.stop());
  process.stdout.on("error", () => void voice.stop());
}
