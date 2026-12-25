import {test, expect} from "bun:test";
import {control} from "./voice";

function fixture() {
  const events: string[] = [];
  const mic = {active: true, packets: 0, lastPacketAgoMs: 0, peakPct: 0};
  const session = {
    connected: false,
    busy: false,
    sendText(text: string) { events.push(text); },
    async connect(on = false) { events.push("connect " + on); this.connected = true; },
    getMicStatus() { return mic; },
    toggleMic() { mic.active = !mic.active; },
    async close() { events.push("close"); this.connected = false; },
  };
  const worker = control(session, s => events.push(s), n => events.push("exit " + n));
  return {session, worker, events, mic};
}

test("packet-based status, mute and idempotent stop", async () => {
  const {worker, events, mic} = fixture();
  await worker.start();
  worker.mic();
  mic.packets = 1;
  worker.mic();
  await worker.stop();
  await worker.stop();
  worker.mic();
  expect(events).toEqual(["connect true", "available", "waiting", "available", "muted", "available", "streaming", "closing", "close", "exit 0"]);
});

test("startup failure closes without retry", async () => {
  const {session, worker, events} = fixture();
  session.connect = async () => { throw Error("offline"); };
  await worker.start();
  expect(events).toEqual(["closing", "close", "exit 1"]);
});

test("stop during opening cannot revive the session", async () => {
  const {session, worker, events} = fixture();
  const gate = Promise.withResolvers<void>();
  session.connect = () => gate.promise;
  const start = worker.start();
  await Promise.resolve();
  await worker.stop();
  gate.resolve();
  await start;
  expect(events).toEqual(["closing", "close", "exit 0"]);
});

test("disconnection closes the worker", async () => {
  const {session, worker, events} = fixture();
  await worker.start();
  session.connected = false;
  await Bun.sleep(650);
  expect(events.slice(-3)).toEqual(["closing", "close", "exit 0"]);
});

test("text-only start and idle recheck protect long work", async () => {
  const {worker, session, events, mic} = fixture();
  mic.active=false;
  worker.text("hello");
  await worker.start(false);
  expect(events[0]).toBe("connect false");
  expect(events).toContain("submitted");
  session.busy=true;
  worker.idleStop();
  expect(session.connected).toBe(true);
  session.busy=false;
  mic.active=true;
  worker.idleStop();
  expect(session.connected).toBe(true);
  mic.active=false;
  worker.idleStop();
  expect(session.connected).toBe(false);
});

test("voice timeout rechecks speech, active work and microphone state", async () => {
  const {session, worker, events, mic} = fixture();
  await worker.start();
  worker.idleStop(true, true);
  session.busy=true;
  worker.idleStop(true);
  session.busy=false;
  mic.active=false;
  worker.idleStop(true);
  expect(events.filter(s => s === "idle-cancelled")).toHaveLength(3);
  expect(session.connected).toBe(true);
  mic.active=true;
  worker.idleStop(true);
  expect(session.connected).toBe(false);
});
