import type { RTCDataChannel, RTCPeerConnection } from "werift";

export const KiB = 1024;
export const MiB = 1024 * KiB;
export const MAX_EVENT = 64 * KiB;
export const CHANNEL_ID = 0;
export type Fields = Record<string, unknown>;
export type Message = Fields & { type: string };

export function check(ok: unknown, message: string): asserts ok {
  if (!ok) throw new Error(message);
}

export function object(value: unknown): Fields {
  check(value && typeof value === "object" && !Array.isArray(value), "Expected an object");
  return value as Fields;
}

export function identifier(value: unknown): string {
  check(typeof value === "string" && value.length > 0 && value.length <= 512 && !value.includes("\0"), "Invalid identifier");
  return value;
}

export function integer(value: unknown, min = 0): number {
  check(typeof value === "number" && Number.isSafeInteger(value) && value >= min, "Invalid integer");
  return value;
}

export function event(type: string, fields: Fields = {}): Message {
  return { ...fields, type, event_id: crypto.randomUUID() };
}

export function encode(data: Fields, max = MAX_EVENT): string {
  const json = JSON.stringify(data);
  check(Buffer.byteLength(json) <= max, "Message exceeds byte limit");
  return json;
}

export function decode(data: string | Buffer): Message {
  check(Buffer.byteLength(data) <= MAX_EVENT, "Oversized event");
  const json = typeof data === "string" ? data : new TextDecoder("utf-8", { fatal: true }).decode(data);
  const message = object(JSON.parse(json));
  check(typeof message.type === "string" && message.type, "Missing event type");
  return message as Message;
}

export function openChannel(pc: Pick<RTCPeerConnection, "createDataChannel">) {
  return pc.createDataChannel("", { negotiated: true, id: CHANNEL_ID, ordered: true });
}

export function offerBody(session: Fields, sdp: string) {
  if (session.state_snapshot) encode(object(session.state_snapshot), 7 * MiB);
  encode(session, 8 * MiB);
  return encode({ session, transport: { type: "webrtc", dcid: CHANNEL_ID, sdp } }, 10 * MiB);
}

export function parseAnswer(value: unknown) {
  const answer = object(value);
  const transport = object(answer.transport);
  check(transport.type === "webrtc" && typeof transport.sdp === "string" && transport.sdp.trim(),
    "Invalid WebRTC answer");
  return { id: identifier(object(answer.session).id), sdp: transport.sdp };
}

export function selectedDot(payload: unknown) {
  const selection = object(object(payload).selection);
  if (selection.available === true) return identifier(selection.aeon_id ?? selection.aeonId);
}

// Wait for the protocol reply, not just the local SCTP queue to empty.
export async function requestClose(dc: RTCDataChannel, message: Message) {
  if (dc.readyState !== "open") return;
  const done = Promise.withResolvers<void>();
  const listener = dc.onMessage.subscribe(data => {
    try { if (decode(data).type === "session.closed") done.resolve(); } catch { /* already closing */ }
  });
  const state = dc.stateChanged.subscribe(status => { if (status === "closed") done.resolve(); });
  const timeout = setTimeout(() => done.resolve(), 1000);
  try {
    dc.send(encode(message));
    await done.promise;
  } finally {
    clearTimeout(timeout);
    listener.unSubscribe();
    state.unSubscribe();
  }
}

type InputKind = "user" | "commandResult" | "reviewResult";
type PendingCommand = {
  controller: AbortController;
  type: string;
  turn: number;
  denialsAtStart: number;
  capture?: number;
  readyOrder?: number;
  blockedByReview?: boolean;
};
export const cleanupCommands: ReadonlySet<string> = new Set(["confirm.cancel", "release"]);
export const contextIndependentCommands: ReadonlySet<string> =
  new Set([...cleanupCommands, "annotations.clear", "canvas.list"]);
const historyKeys = ["id", "number", "resume", "retention_days", "remaining_items", "last_item_sequence"];

export class SessionState {
  private answerId?: string;
  private phase: "opening" | "ready" | "closing" | "closed" = "opening";
  private turn = 0;
  private inputs = new Map<string, { kind: InputKind; turn: number }>();
  private acceptedUserIds = new Set<string>();
  private nextBatch = 1;
  private terminal = new Map<string, number>();
  private cancelled = new Set<string>();
  private pending = new Map<string, PendingCommand>();
  private nextReady = 0;
  private safetyChecks = new Set<string>();
  private safetyGate?: PromiseWithResolvers<boolean>;
  private denials = 0;

  get busy() { return !!(this.pending.size || this.safetyChecks.size || this.inputs.size); }
  get ready() { return this.phase === "ready"; }

  answer(value: unknown) {
    check(this.phase === "opening" && !this.answerId, "Unexpected answer");
    const answer = parseAnswer(value);
    this.answerId = answer.id;
    return answer.sdp;
  }

  created(session: Fields, expected: Fields | undefined, revision: number) {
    check(this.phase === "opening" && this.answerId, "Unexpected session.created");
    check(session.id === this.answerId, "Session ID mismatch");
    check(session.state_revision === revision, "Restored state revision mismatch");
    if (expected) {
      const history = object(session.history);
      check(historyKeys.every(k => k === "last_item_sequence"
        ? (history[k] ?? null) === (expected[k] ?? null)
        : expected[k] != null && history[k] === expected[k]), "Restored history mismatch");
    } else check(session.history == null, "Unexpected history");
    this.phase = "ready";
    return this.answerId;
  }

  submit(text: string, send: (message: Message) => void) {
    check(this.ready, "Session is not ready");
    const size = Buffer.byteLength(text);
    check(size >= 1 && size <= 8192, "Input must be 1–8192 UTF-8 bytes");
    const message = event("input.text.append", { text, source: "typed" });
    const id = identifier(message.event_id);
    message.submission_id = id;
    this.track(message, "user", this.turn + 1, send);
    this.turn++;
    return id;
  }

  private track(message: Message, kind: InputKind, turn: number, send: (message: Message) => void) {
    const id = identifier(message.event_id);
    this.inputs.set(id, { kind, turn });
    try { send(message); } catch (e) { this.inputs.delete(id); throw e; }
  }

  result(id: string, result: { status: string; output?: Fields }, review: boolean,
         heldModifiers: string[], send: (message: Message) => void) {
    check(this.ready, "Session is not ready");
    const message = event("computer.command.results", {
      results: [{ command_id: id, ...result }], held_modifiers: heldModifiers,
    });
    if (review || result.status !== "succeeded" || result.output != null)
      this.track(message, review ? "reviewResult" : "commandResult", this.terminal.get(id) ?? this.turn, send);
    else send(message);
  }

  get awaitingContext() {
    for (const { kind } of this.inputs.values()) if (kind !== "commandResult") return true;
    return false;
  }

  receipt(message: Fields) {
    const id = identifier(message.client_event_id);
    const kind = this.inputs.get(id)?.kind ?? (this.acceptedUserIds.has(id) ? "user" : undefined);
    check(this.ready && kind && message.delivery === "inference_transport" &&
      (kind === "user" ? message.submission_id === id : message.submission_id == null), "Invalid input receipt");
    // Validate repeated user receipts, but report only the first acceptance.
    if (!this.inputs.delete(id)) return;
    if (kind === "user") this.acceptedUserIds.add(id);
    return kind;
  }

  rejectInput(message: Fields) {
    if (typeof message.client_event_id !== "string") return;
    const input = this.inputs.get(message.client_event_id);
    this.inputs.delete(message.client_event_id);
    // Consume late result errors without interrupting a newer turn. User
    // errors still need to dismiss their own task, even after another submit.
    if (input && (input.kind === "user" || input.turn === this.turn)) return input.kind;
  }

  // Register cancellation on receipt, even while a previously queued batch is running.
  batch(message: Fields, incomplete = false) {
    check(this.ready && Array.isArray(message.updates), "Invalid command batch");
    const seq = integer(message.batch_seq, 1);
    check(seq === this.nextBatch, "Command batch gap or duplicate");
    check(!incomplete, "Command inside an incomplete Skydive state edit");
    const batchCapture = message.input_video_capture_ntp_ms == null ? undefined : integer(message.input_video_capture_ntp_ms);
    check(this.pending.size + message.updates.length <= 4096, "Desktop queue full");
    const updates = message.updates.map(value => {
      const u = object(value);
      check(["ready", "begin", "delta", "cancelled"].includes(String(u.op)), "Invalid command update");
      const id = identifier(u.command_id);
      const type = u.op === "ready" ? object(u.command).type : u.command_type;
      if (u.op === "ready" || type != null)
        check(identifier(type).startsWith("computer."), "Invalid command prefix");
      const capture = u.input_video_capture_ntp_ms == null ? batchCapture : integer(u.input_video_capture_ntp_ms);
      return { id, update: u, capture };
    });
    this.nextBatch = seq + 1;
    // Only the first ready update fixes a command's position in the execution
    // queue. A preview can arrive earlier, or never become executable at all.
    let cancelFrom = Infinity;
    const cancelReview = (entry: PendingCommand) => {
      if (entry.type !== "confirm") return;
      if (entry.readyOrder != null) cancelFrom = Math.min(cancelFrom, entry.readyOrder);
      entry.controller.abort("review_cancelled");
    };
    for (const item of updates) {
      const { id, update: u } = item;
      const pending = this.pending.get(id);
      if (u.op === "cancelled") {
        if (pending) cancelReview(pending);
        this.cancelled.add(id);
        pending?.controller.abort("cancelled");
        this.pending.delete(id);
        continue;
      }
      if (pending?.readyOrder != null || this.terminal.has(id) || !this.active(id)) continue;
      const command = u.op === "ready" ? object(u.command) : undefined;
      const type = String(command?.type ?? u.command_type ?? "").replace(/^computer\./, "");
      const entry: PendingCommand = pending ?? {
        controller: new AbortController(), type, turn: this.turn, denialsAtStart: this.denials,
      };
      // Snapshot the first reference on receipt. A later stamp cannot
      // retroactively authorize an earlier preview waiting in the queue.
      entry.capture ??= item.capture;
      item.capture = entry.capture;
      if (type) entry.type = type;
      if (command) {
        entry.readyOrder = this.nextReady++;
        if (entry.blockedByReview && !contextIndependentCommands.has(type)) entry.controller.abort("safety_blocked");
        // A previously aborted preview may resolve to an explicit release.
        if (cleanupCommands.has(type) && entry.controller.signal.aborted) entry.controller = new AbortController();
        if (type === "confirm.cancel") this.pending.forEach(cancelReview);
      }
      this.pending.set(id, entry);
    }
    if (cancelFrom !== Infinity) this.interrupt("review_cancelled", cancelFrom);
    return updates;
  }

  signal(id: string) { return this.pending.get(id)?.controller.signal; }
  previewBlocked(id: string) { return this.pending.get(id)?.blockedByReview; }
  finish(id: string) { this.pending.delete(id); }
  interrupt(reason: string, fromReady = 0, matches?: (type: string) => boolean) {
    // A safety denial prevented the prompt from opening. Independent ready
    // commands still check for denials since their first update arrived.
    const exempt = reason === "safety_blocked" ? contextIndependentCommands : cleanupCommands;
    for (const entry of this.pending.values()) {
      if (matches && !matches(entry.type)) continue;
      if (entry.readyOrder != null && entry.readyOrder < fromReady) continue;
      // A preview can omit or change its type. Suppress it now and apply
      // the review block to the final command when it becomes ready.
      if (reason === "safety_blocked" && entry.readyOrder == null) {
        entry.blockedByReview = true;
        continue;
      }
      if (reason !== "closed" && entry.readyOrder != null && exempt.has(entry.type)) continue;
      entry.capture = undefined;
      entry.controller.abort(reason);
    }
  }

  safetyDenied(id: string) { return this.pending.get(id)?.denialsAtStart !== this.denials; }
  get safetyPending() { return this.safetyChecks.size > 0; }

  safety(message: Message) {
    const id = identifier(message.check_id);
    if (message.type === "computer.safety.started") {
      check(!this.safetyChecks.has(id), "Duplicate safety check");
      this.safetyChecks.add(id);
      return;
    }
    check(this.safetyChecks.delete(id), "Unknown safety check");
    const allowed = message.outcome === "allowed";
    if (!allowed) this.denials++;
    if (allowed && this.safetyChecks.size) return;
    // Deny all current waiters immediately. Later commands still have to
    // wait for any remaining checks, but do not inherit this denial.
    this.safetyGate?.resolve(allowed);
    this.safetyGate = undefined;
  }

  // Checks that start while a command is waiting share the same gate.
  async permission() {
    if (this.safetyChecks.size) this.safetyGate ??= Promise.withResolvers<boolean>();
    const allowed = await (this.safetyGate?.promise ?? true);
    return this.ready && allowed;
  }

  active(id: string) { return this.ready && !this.cancelled.has(id); }
  claim(id: string) {
    if (!this.active(id) || this.terminal.has(id)) return false;
    // The queue can finish a command after a newer submission interrupted it.
    this.terminal.set(id, this.pending.get(id)?.turn ?? this.turn);
    return true;
  }

  closing() {
    if (!this.ready) return;
    this.phase = "closing";
    this.interrupt("closed");
    return event("session.close");
  }

  closed() {
    this.phase = "closed";
    this.interrupt("closed");
    this.pending.clear();
    this.inputs.clear();
    this.acceptedUserIds.clear();
    this.cancelled.clear();
    this.terminal.clear();
    this.safetyGate?.resolve(false);
    this.safetyGate = undefined;
    this.safetyChecks.clear();
  }
}
