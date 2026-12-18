/**
 * Tunes the receive-side playout delay of a screen share.
 *
 * Exists because the receive path never asked for a low latency budget. Every
 * `RTCPeerConnection` in this client is built with no jitter-buffer hint at all;
 * the browser then runs its adaptive default, which is tuned for a viewer
 * watching a stream, not for a person driving the machine on the other end. On a
 * clean link that default was measured in the hundreds of milliseconds, and it
 * was the single largest term in the end-to-end delay — larger than encode,
 * transport and render combined.
 *
 * Two mechanisms, in order of preference:
 *
 * - `RTCRtpReceiver.jitterBufferTarget` is the standards-track knob. It is a
 *   hard ceiling in milliseconds, so the buffer can still grow a little to hide
 *   jitter but cannot park a frame for a quarter of a second.
 * - `HTMLVideoElement.playoutDelayHint` is the older, non-standard equivalent,
 *   in seconds. It only exists on the element, so a caller that has not attached
 *   the stream yet cannot use it.
 *
 * Neither is guaranteed to exist. WebView engines lag the browser they are
 * derived from, so this probes rather than assumes, and a missing property is
 * reported rather than thrown: a speculative latency win is not worth failing a
 * connection that would otherwise work at the default delay.
 */

/**
 * Milliseconds of jitter buffer to ask for on a screen share.
 *
 * Screen sharing is the case where latency beats smoothness: the viewer is
 * usually looking at something the sharer is actively operating, and a frame
 * that arrives late is worth less than a frame that arrives now. 60 ms covers a
 * few frames of network jitter at 30 fps without letting the buffer park a
 * picture, which is what the adaptive default does when it mistakes a quiet
 * moment for a slow link.
 *
 * This is deliberately not zero. A zero target makes every late packet a
 * decode-order problem, which on H.264 means waiting for an IDR that the sender
 * only produces once a second.
 */
export const SCREEN_SHARE_JITTER_BUFFER_TARGET_MS = 60;

/** How the tuning was applied, for logging and for tests to assert on. */
export type PlayoutDelayTuning = "receiver" | "element" | "unsupported";

type ReceiverWithTarget = RTCRtpReceiver & { jitterBufferTarget?: number };
type ElementWithHint = HTMLVideoElement & { playoutDelayHint?: number };

/**
 * Applies the low-latency playout target to a freshly received track.
 *
 * Returns which mechanism took effect so the caller can log it once. A result
 * of `"unsupported"` is not an error: it means this engine offers neither knob
 * and the connection should proceed on the default buffer.
 */
export function tunePlayoutDelay(
  receiver: RTCRtpReceiver | null | undefined,
  element: HTMLVideoElement | null | undefined,
  targetMs: number = SCREEN_SHARE_JITTER_BUFFER_TARGET_MS,
): PlayoutDelayTuning {
  if (!Number.isFinite(targetMs) || targetMs <= 0) {
    return "unsupported";
  }
  // Probe the prototype, not the instance: an engine that has the property
  // defines it there, and an engine that lacks it would silently accept the
  // assignment as an expando and change nothing.
  //
  // The constructor itself is guarded too. `RTCRtpReceiver` is a WebRTC global,
  // and a WebView built without that feature (or a test environment that never
  // installed it) has no binding at all — dereferencing `.prototype` there
  // throws a ReferenceError, which would take down the caller that only wanted
  // to shave a few milliseconds off playback.
  if (receiver && hasOnPrototype("RTCRtpReceiver", "jitterBufferTarget")) {
    (receiver as ReceiverWithTarget).jitterBufferTarget = targetMs;
    return "receiver";
  }
  if (element && hasOnPrototype("HTMLVideoElement", "playoutDelayHint")) {
    (element as ElementWithHint).playoutDelayHint = targetMs / 1_000;
    return "element";
  }
  return "unsupported";
}

/**
 * Reports whether a global Web IDL interface exists and carries `property`.
 *
 * Split out so the guard reads as one statement per mechanism, and so the
 * "constructor may not exist at all" case is handled in exactly one place.
 */
function hasOnPrototype(globalName: string, property: string): boolean {
  const ctor = (globalThis as Record<string, unknown>)[globalName];
  if (typeof ctor !== "function") {
    return false;
  }
  const prototype = (ctor as { prototype?: object }).prototype;
  return prototype !== undefined && prototype !== null && property in prototype;
}