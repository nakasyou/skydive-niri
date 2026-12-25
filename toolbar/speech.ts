import {dlopen, ptr} from "bun:ffi";

// Classify 20 ms of 48 kHz stereo PCM at a time, without keeping recordings.
export function detector() {
  const api = dlopen("libwebrtc-audio-processing-2.so.1", {
    WebRtcVad_Create: {args: [], returns: "ptr"},
    WebRtcVad_Init: {args: ["ptr"], returns: "int"},
    WebRtcVad_set_mode: {args: ["ptr", "int"], returns: "int"},
    WebRtcVad_Process: {args: ["ptr","int","ptr","usize"], returns: "int"},
    WebRtcVad_Free: {args: ["ptr"], returns: "void"},
  });
  const vad = api.symbols, handle = vad.WebRtcVad_Create();
  if (!handle || vad.WebRtcVad_Init(handle) || vad.WebRtcVad_set_mode(handle, 2)) throw Error("VAD unavailable");
  const samples = new Int16Array(960);
  let i=0, consecutive=0, tail=Buffer.alloc(0);
  return {
    feed(chunk: Buffer) {
      const data = tail.length ? Buffer.concat([tail,chunk]) : chunk;
      let speech = false;
      for (let n=0; n+3<data.length; n+=4) {
        samples[i++] = (data.readInt16LE(n)+data.readInt16LE(n+2)) >> 1;
        if (i === samples.length) {
          i=0;
          consecutive = vad.WebRtcVad_Process(handle,48000,ptr(samples),samples.length) === 1 ? consecutive+1 : 0;
          if (consecutive >= 4) speech=true;
        }
      }
      tail = Buffer.from(data.subarray(data.length - data.length%4));
      return speech;
    },
    close() { vad.WebRtcVad_Free(handle); api.close(); }
  };
}
