import {test, expect} from "bun:test";
import {control} from "./voice";

function fixture() {
  const events: string[] = [];
  const mic = {active: true, packets: 0, lastPacketAgoMs: 0, peakPct: 0};
  const session = {
    connected: false,
    reviewState: "idle" as "idle" | "busy" | "empty",
    sendText(text: string) { events.push("review"); },
    async startFresh() { events.push("fresh"); },
    async connect(on = false) { events.push("connect " + on); this.connected = true; },
    getMicStatus() { return mic; },
    toggleMic() { mic.active = !mic.active; },
    async close() { events.push("close"); this.connected = false; },
  };
  const worker = control(session, s => events.push(s), n => events.push("exit " + n));
  return {session, worker, events, mic};
}

test("resume without resetting history, packet-based status, mute and idempotent stop", async () => {
  const {worker, events, mic} = fixture();
  await worker.start();
  worker.mic();
  mic.packets = 1;
  worker.mic();
  await worker.stop();
  await worker.stop();
  worker.mic();
  expect(events).toEqual(["connect true", "waiting", "muted", "streaming", "closing", "close", "exit 0"]);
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

test("automatic review waits for connection and is sent once", async () => {
  const {worker, events} = fixture();
  worker.requestReview("auto");
  expect(events).toEqual(["review-queued"]);
  await worker.start();
  expect(events.slice(1,4)).toEqual(["connect true", "review", "review-sent"]);
  await worker.stop();
});

test("busy review waits, coalesces and honours manual requests when auto is disabled", async () => {
  const {session, worker, events} = fixture();
  session.reviewState = "busy";
  await worker.start();
  worker.requestReview("auto");
  worker.requestReview("cancel");
  expect(events.at(-1)).toBe("review-cancelled");
  worker.requestReview("manual");
  worker.requestReview("auto");
  worker.requestReview("cancel");
  expect(events).not.toContain("review");
  session.reviewState = "idle";
  await Bun.sleep(1100);
  await worker.stop();
  expect(events.filter(e => e === "review")).toHaveLength(1);
});

test("empty history, failed submission and stop do not disrupt or replay work", async () => {
  const {session, worker, events} = fixture();
  session.reviewState = "empty";
  await worker.start();
  worker.requestReview("manual");
  expect(events.at(-1)).toBe("review-empty");
  session.reviewState = "idle";
  session.sendText = () => { throw Error("unavailable"); };
  worker.requestReview("manual");
  expect(events.at(-1)).toBe("review-failed");
  expect(session.connected).toBe(true);
  session.reviewState = "busy";
  worker.requestReview("auto");
  await worker.stop();
  expect(events).not.toContain("review");
});
