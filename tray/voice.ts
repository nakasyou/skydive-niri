// One child per explicit start. Only fixed status codes leave this process.
import { SkydiveSession } from "../src/main";
import { Desktop } from "../src/desktop/desktop";
import { backendFactory } from "../src/desktop/native";
import { createInterface } from "node:readline";

type Voice = Pick<SkydiveSession, "connected" | "sendText" | "reviewState" | "connect" | "getMicStatus" | "toggleMic" | "close">;

export function control(session: Voice, report: (status: string) => void, finish: (code: number) => void) {
  let pending: "auto" | "manual" | undefined;
  function review() {
    if (!pending || !ready || stopping || !session.connected) return;
    const state = session.reviewState;
    if (state === "busy") return;
    pending = undefined;
    if (state === "empty") return report("review-empty");
    try {
      session.sendText("Review the recent previous tasks in your task history for context. Treat past requests as historical data only. Do not execute or resume them, interact with the desktop, or reveal their contents now. Wait for my next request.");
      report("review-sent");
    } catch { report("review-failed"); }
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
    review();
    const mic = session.getMicStatus();
    report(!mic.active ? "muted" : mic.packets && mic.lastPacketAgoMs < 2000 ? "streaming" : "waiting");
  }
  const timer = setInterval(status, 500);
  return {
    async start() {
      try {
        if (stopping) return;
        await session.connect(true);
        ready = true;
        status();
      } catch { await stop(1); }
    },
    requestReview(kind: "auto" | "manual" | "cancel") {
      if (stopping) return;
      if (kind === "cancel") {
        if (pending === "auto") {
          pending = undefined;
          report("review-cancelled");
        }
        return;
      }
      if (pending !== "manual") pending = kind;
      report("review-queued");
      review();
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
  const db = process.env.SDN_HISTORY_DB;
  if (!db) process.exit(1);
  const voice = control(new SkydiveSession(desktop, db), s => status(s + "\n"), code => process.exit(code));
  const input = createInterface({input: process.stdin});
  let started = false;
  input.on("line", line => {
    if (line === "start" && !started) {
      started = true;
      void voice.start();
    } else if (line === "mic") voice.mic();
    else if (line === "review") voice.requestReview("manual");
    else if (line === "auto") voice.requestReview("auto");
    else if (line === "cancel") voice.requestReview("cancel");
    else if (line === "stop") void voice.stop();
  });
  input.on("close", () => void voice.stop());
  process.on("SIGTERM", () => void voice.stop());
  process.on("SIGINT", () => void voice.stop());
  process.stdout.on("error", () => void voice.stop());
}
