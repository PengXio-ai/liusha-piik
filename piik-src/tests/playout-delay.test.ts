import { afterEach, describe, expect, it, vi } from "vitest";

import {
  SCREEN_SHARE_JITTER_BUFFER_TARGET_MS,
  tunePlayoutDelay,
} from "../src/client/webrtc/playout-delay.ts";

/**
 * These tests pin the *degradation order*, not the WebRTC behaviour underneath
 * it. What matters is that the code asks before it sets, and that a missing
 * property is reported rather than thrown. A regression here would mean a
 * connection failing to start on an engine that lacks the property, which is the
 * exact failure the probe exists to prevent.
 *
 * The globals are installed by the test rather than assumed: the environment
 * that runs these has no `RTCRtpReceiver` at all, which is itself one of the
 * cases the guard has to survive.
 */

const installed: string[] = [];

function installGlobal(name: string, value: unknown): void {
  Object.defineProperty(globalThis, name, {
    value,
    writable: true,
    configurable: true,
  });
  installed.push(name);
}

function fakeConstructor(properties: string[]): unknown {
  // A real function, not an object literal: the guard checks `typeof ctor ===
  // "function"` before touching `.prototype`, so an object literal would take
  // the "no such interface" branch and the test would pass for the wrong reason.
  const ctor = function FakeInterface(): void {};
  for (const property of properties) {
    Object.defineProperty(ctor.prototype, property, {
      value: undefined,
      writable: true,
      configurable: true,
    });
  }
  return ctor;
}

afterEach(() => {
  while (installed.length > 0) {
    Reflect.deleteProperty(globalThis, installed.pop()!);
  }
});

describe("tunePlayoutDelay", () => {
  it("sets the receiver target when the engine exposes it", () => {
    installGlobal("RTCRtpReceiver", fakeConstructor(["jitterBufferTarget"]));
    const receiver = {} as RTCRtpReceiver;
    expect(tunePlayoutDelay(receiver, null)).toBe("receiver");
    expect(
      (receiver as RTCRtpReceiver & { jitterBufferTarget?: number })
        .jitterBufferTarget,
    ).toBe(SCREEN_SHARE_JITTER_BUFFER_TARGET_MS);
  });

  it("falls back to the element hint when the receiver has no target", () => {
    // The constructor exists but lacks the property: an older engine.
    installGlobal("RTCRtpReceiver", fakeConstructor([]));
    installGlobal("HTMLVideoElement", fakeConstructor(["playoutDelayHint"]));
    const element = {} as HTMLVideoElement;
    expect(tunePlayoutDelay({} as RTCRtpReceiver, element)).toBe("element");
    // Seconds, not milliseconds: this API is the older non-standard one and it
    // never adopted the millisecond unit.
    expect(
      (element as HTMLVideoElement & { playoutDelayHint?: number })
        .playoutDelayHint,
    ).toBe(SCREEN_SHARE_JITTER_BUFFER_TARGET_MS / 1_000);
  });

  it("reports unsupported when neither knob exists", () => {
    installGlobal("RTCRtpReceiver", fakeConstructor([]));
    installGlobal("HTMLVideoElement", fakeConstructor([]));
    expect(
      tunePlayoutDelay({} as RTCRtpReceiver, {} as HTMLVideoElement),
    ).toBe("unsupported");
  });

  it("survives an engine with no RTCRtpReceiver binding at all", () => {
    // Dereferencing `.prototype` on a missing global would throw a
    // ReferenceError and take down the caller. This is the case that made the
    // guard necessary in the first place.
    expect(tunePlayoutDelay({} as RTCRtpReceiver, null)).toBe("unsupported");
  });

  it("never assigns onto an engine that lacks the property", () => {
    // An engine without the property would accept the assignment as an expando
    // and silently change nothing, which is why the guard probes the prototype.
    installGlobal("RTCRtpReceiver", fakeConstructor([]));
    const set = vi.fn();
    const probe = new Proxy({} as RTCRtpReceiver, {
      set: (target, key, value) => {
        set(key, value);
        return Reflect.set(target, key, value);
      },
    });
    expect(tunePlayoutDelay(probe, null)).toBe("unsupported");
    expect(set).not.toHaveBeenCalled();
  });

  it("ignores a nonsensical target rather than writing it", () => {
    installGlobal("RTCRtpReceiver", fakeConstructor(["jitterBufferTarget"]));
    expect(tunePlayoutDelay({} as RTCRtpReceiver, null, 0)).toBe(
      "unsupported",
    );
    expect(tunePlayoutDelay({} as RTCRtpReceiver, null, Number.NaN)).toBe(
      "unsupported",
    );
  });
});