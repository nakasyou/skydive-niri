import { check, decode, object, offerBody, openChannel, requestClose, SessionState } from "../src/protocol";
import { readFileSync } from "node:fs";
import { homedir } from "node:os";
import { join } from "node:path";
import { RTCPeerConnection, RTCRtpCodecParameters } from "werift";

interface CodexAuth {
  tokens?: {
    access_token?: string;
    account_id?: string;
  };
}

function loadCodexAuth() {
  const authPath = join(process.env.CODEX_HOME || join(homedir(), ".codex"), "auth.json");
  const raw = JSON.parse(readFileSync(authPath, "utf8")) as CodexAuth;
  const accessToken = raw.tokens?.access_token;
  const accountId = raw.tokens?.account_id;
  if (!accessToken) {
    throw new Error(`No tokens.access_token found in ${authPath}`);
  }
  return { accessToken, accountId };
}

async function main() {
  const { accessToken, accountId } = loadCodexAuth();
  console.log("[1] Loaded Codex auth.json", {
    hasAccessToken: Boolean(accessToken),
    accountId: accountId ? `${accountId.slice(0, 8)}...` : undefined,
  });

  const baseHeaders: Record<string, string> = {
    Authorization: `Bearer ${accessToken}`,
    "User-Agent": "Skydive/1.0 (macOS) SkydiveEvents/1",
    "OAI-Client-Version": "26.1217.1002610",
    "X-Skydive-Preview": "1",
  };
  if (accountId) {
    baseHeaders["ChatGPT-Account-ID"] = accountId;
  }

  // Step 1: Check usage endpoint
  console.log("[2] Checking https://chatgpt.com/backend-api/wham/usage ...");
  const usageRes = await fetch("https://chatgpt.com/backend-api/wham/usage", {
    headers: baseHeaders,
  });
  console.log("    usage status:", usageRes.status, usageRes.statusText);

  // Step 2: Create WebRTC PeerConnection with Audio (Opus), Video (H264), and DataChannel
  const pc = new RTCPeerConnection({
    iceServers: [{ urls: "stun:stun.l.google.com:19302" }],
    codecs: {
      audio: [
        new RTCRtpCodecParameters({
          mimeType: "audio/opus",
          clockRate: 48000,
          channels: 2,
        }),
      ],
      video: [
        new RTCRtpCodecParameters({
          mimeType: "video/H264",
          clockRate: 90000,
          rtcpFeedback: [
            { type: "nack" },
            { type: "nack", parameter: "pli" },
            { type: "ccm", parameter: "fir" },
          ],
          parameters:
            "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f",
        }),
      ],
    },
  });

  try {
    pc.addTransceiver("audio", { direction: "sendrecv" });
    pc.addTransceiver("video", { direction: "sendonly" });

    const dc = openChannel(pc);
    const state = new SessionState();
    const ready = Promise.withResolvers<void>();
    void ready.promise.catch(() => {});
    dc.stateChanged.subscribe(status => {
      if (status === "closed") ready.reject(new Error("DataChannel closed"));
    });
    dc.onMessage.subscribe(data => {
      try {
        const message = decode(data);
        if (message.type === "session.created") {
          state.created(object(message.session), undefined, 0);
          ready.resolve();
        } else if (message.type === "error" || message.type === "session.closed") {
          ready.reject(new Error(message.type));
        }
      } catch (error) { ready.reject(error); }
    });

    pc.iceConnectionStateChange.subscribe((state) => {
      console.log("[ICE] state:", state);
    });
    pc.connectionStateChange.subscribe((state) => {
      console.log("[PC] state:", state);
    });

    const offer = await pc.createOffer();
    await pc.setLocalDescription(offer);

    // Wait briefly for ICE gathering
    await new Promise<void>((resolve) => {
      if (pc.iceGatheringState === "complete") return resolve();
      const timer = setTimeout(resolve, 2000);
      pc.iceGatheringStateChange.subscribe((s) => {
        if (s === "complete") {
          clearTimeout(timer);
          resolve();
        }
      });
    });

    const localSdp = pc.localDescription?.sdp ?? offer.sdp;
    console.log("[3] Created local SDP offer (" + localSdp.length + " bytes)");

    // Step 3: Exchange SDP with https://chatgpt.com/realtime/sd
    const connectUrl = "https://chatgpt.com/realtime/sd";
    console.log("[4] POST", connectUrl, "(Content-Type: application/json) ...");
    const res = await fetch(connectUrl, {
      method: "POST",
      headers: {
        ...baseHeaders,
        "Content-Type": "application/json",
      },
      signal: AbortSignal.timeout(20_000),
      body: offerBody({ type: "skydive", computer: { platform: "macos" } }, localSdp),
    });
    check(res.ok, `Session request failed: HTTP ${res.status}`);
    const sdp = state.answer(await res.json());
    const timeout = setTimeout(() => ready.reject(new Error("session.created timed out")), 15_000);
    try {
      await pc.setRemoteDescription({ type: "answer", sdp });
      await ready.promise;
      console.log("[session] Session ID verified");
      const request = state.closing();
      if (request) await requestClose(dc, request);
    } finally {
      clearTimeout(timeout);
      state.closed();
    }
  } finally {
    await pc.close();
  }
}

if (import.meta.main) main().catch((err) => {
  console.error("Error:", err);
  process.exit(1);
});
