/**
 * The scripts injected into the room's Web component at document start.
 *
 * They live here, out of the page component, for two reasons:
 *
 * 1. Identity. `javaScriptOnDocumentStart` is diffed by the array's contents on
 *    every build, and a template literal written inline is a fresh string only
 *    when the source text changes — which is fine — but keeping them as module
 *    constants makes it provable that they never change between builds, so the
 *    Web node is never re-created because of them.
 * 2. Order. The platform runs these in lexicographic order of name, not in
 *    array order (web.d.ts, javaScriptOnDocumentStart). The names are therefore
 *    prefixed `PI_` and carry a step number, so what runs first is readable from
 *    the identifiers rather than from the array.
 *
 * Every script is wrapped in try/catch and marks its own global: a page that
 * refuses an injection keeps working with the feature it stands for missing.
 */

/**
 * PI_1_HIDE_BROWSER_CAPTURE
 *
 * ArkWeb implements getDisplayMedia with WebCaptureMode.HOME_SCREEN only: there
 * is no way for a page to ask for a single window, and no way to show a chooser.
 * Leaving the API in place made the Web UI advertise a "Browser" capture tab
 * that silently recorded the entire home screen, while the native path below can
 * capture one window or one app instead.
 *
 * Publishing the capability as absent makes the UI fall back to the native
 * picker, which is the only path that can share a single window.
 *
 * The script runs on every origin this Web component loads, not only on the
 * device-owned room. Scoping it to the loopback origin was the defect that made
 * site mode unusable on the phone: a site's page has an https origin, the guard
 * returned early, the browser capture tab stayed in the picker, and the native
 * onScreenCaptureRequest denies every request — so sharing could not start at
 * all. Removing the guard is correct rather than merely simpler:
 *
 * - The script is only ever injected into this App's own Web component. External
 *   links are handed to the system browser by onLoadIntercept, and scriptRules
 *   is '*' because there is no page inside this component where whole-screen
 *   capture would be honoured.
 * - Any page that still reached getDisplayMedia would be denied, so advertising
 *   the capability can only mislead the user. Hiding it is always the truthful
 *   answer regardless of origin.
 *
 * A "mark first, check the mark later" variant does not work either: the Web
 * component runs these scripts in lexicographic order, not array order, so the
 * order they are listed in says nothing about the order they run in.
 */
export const PI_1_HIDE_BROWSER_CAPTURE: string = `(function () {
  try {
    var hide = function (holder) {
      if (!holder) return;
      try {
        if (typeof holder.getDisplayMedia !== 'function') return;
        Object.defineProperty(holder, 'getDisplayMedia', {
          value: undefined, configurable: true, writable: true
        });
      } catch (error) { /* Non-configurable holder: leave it, the UI stays usable. */ }
    };
    hide(window.MediaDevices && window.MediaDevices.prototype);
    hide(navigator.mediaDevices);
    window.__piikBrowserCaptureHidden = true;
    console.info('piik: whole-screen browser capture hidden, native picker is the sharing path');
  } catch (error) { /* The page keeps its browser tab; nothing else breaks. */ }
})();`;

/**
 * PI_2_SEED_CLIENT_LAUNCH
 *
 * Marks the document as App-hosted before any page script runs, and reports the
 * facts that decide whether a share can start at all.
 *
 * The page enables its native path from the launch fragment `#piik-client=1`,
 * but takeClientLaunchBootstrap() deletes that key and `piik-client-port` from
 * the address bar as soon as it has parsed them (src/client/lib/session.ts,
 * replaceState). Anything that reloads the document afterwards — a retry, a
 * pull-to-refresh, a service worker update — therefore arrives with a clean URL
 * and falls back to localStorage; if that was never written the session counts
 * as an ordinary browser. In that state openCaptureSourcePicker() takes its
 * `!isClientActivated()` branch and publishes `{kind:"browser"}`, while the
 * browser tab has already been removed by PI_1 above — so the picker opens with
 * no source at all and the tap reads as dead. That is the "tapping share does
 * nothing" report. Writing the flag here, on the origin being loaded and ahead
 * of the page's own scripts, makes it independent of the fragment.
 *
 * The probe is here because a phone in the field is not attached to a debugger:
 * it prints one line that the App mirrors into its settings panel, so a
 * screenshot answers what a hilog session otherwise would.
 *   ls        the launch flag as the page will read it
 *   hash      whether the fragment survived to this document
 *   dm        typeof getDisplayMedia — "undefined" proves the hide script ran
 *   loopback  which control ports answered, i.e. whether an https page was
 *             allowed to reach 127.0.0.1
 *
 * The port sweep is ordered, not exhaustive. It used to fire ten fetches at
 * once against 39721..39730 on every single launch; nine of them could only
 * ever fail, and each failure still cost a CORS preflight plus a connection
 * reset — measured on device as nine "subresource load failed" lines per start
 * and a visible burst of work right after the page became interactive. The
 * first port in the list is the one this App instance is actually talking to,
 * so a healthy launch now stops after one request. The remaining ports are
 * tried only when the first one misses, which is exactly the case the probe
 * exists to explain.
 */
export const PI_2_SEED_CLIENT_LAUNCH: string = `(function () {
  try {
    try { window.localStorage.setItem('piik:client-launch:v1', '1'); } catch (error) { }
    if (window.__piikClientProbe) return;
    window.__piikClientProbe = true;
    var report = function (text) {
      try { console.info('piik-probe: ' + text); } catch (error) { }
    };
    var probe = function (port) {
      return fetch('http://127.0.0.1:' + port + '/health', {
        mode: 'cors', cache: 'no-store', targetAddressSpace: 'loopback'
      }).then(function (response) { return response.ok ? port : -1; })
        .catch(function () { return -1; });
    };
    setTimeout(function () {
      var stored = '-';
      try { stored = window.localStorage.getItem('piik:client-launch:v1') || '-'; }
      catch (error) { stored = 'blocked'; }
      var media = navigator.mediaDevices;
      report('ls=' + stored + ' hash=' + (window.location.hash || '-') +
        ' dm=' + (typeof (media && media.getDisplayMedia)));
      // 本实例正在用的端口排在首位：命中就停，不再扫剩下的九个。
      var ports = [];
      var known = -1;
      try {
        var match = /piik-client-port=(\d+)/.exec(window.location.search || '');
        if (match) { known = parseInt(match[1], 10); }
      } catch (error) { known = -1; }
      if (known > 0) { ports.push(known); }
      for (var port = 39721; port <= 39730; port++) {
        if (port !== known) { ports.push(port); }
      }
      var open = [];
      var attempt = function (index) {
        if (index >= ports.length) {
          report('loopback=' + (open.length > 0 ? open.join(',') : 'none'));
          return;
        }
        probe(ports[index]).then(function (hit) {
          if (hit > 0) {
            open.push(hit);
            // 命中的那个就是本实例在用的端口，答案已经完整，不必再问剩下的。
            // 早先这里漏了这一步：列表虽然按优先级排好了，循环却一路走到底，
            // 结果仍然是九个必然失败的请求。
            report('loopback=' + open.join(','));
            return;
          }
          attempt(index + 1);
        });
      };
      attempt(0);
    }, 2500);
  } catch (error) { }
})();`;

/**
 * PI_3_REPORT_PAGE_SCROLL
 *
 * Reports page scrolling to the host, so the bottom bar can hide while the page
 * moves and return when it stops.
 *
 * `Web.onScroll` is not enough on its own: it only fires for *global* document
 * scrolling, and the room's layout scrolls either the document or an inner
 * container depending on the breakpoint. Listening in the capture phase on the
 * document catches both without knowing which one is active, and a capture
 * listener survives the page replacing its own subtree — which a per-element
 * listener does not.
 *
 * Both axes count: a page that scrolls sideways is a page the user is reading,
 * and the bar should behave the same either way.
 */
export const PI_3_REPORT_PAGE_SCROLL: string = `(function () {
  try {
    if (window.__piikScrollReport) return;
    window.__piikScrollReport = true;
    var last = 0;
    var settleTimer = 0;
    var post = function (moving) {
      try { console.info('piik-scroll:' + (moving ? '1' : '0')); } catch (error) { }
    };
    // A page that has stopped scrolling still has to say so, because there may be
    // no further scroll event to carry that news.
    var settle = function () {
      if (last === 0) return;
      if (Date.now() - last >= 220) {
        last = 0;
        post(false);
        if (settleTimer !== 0) {
          clearInterval(settleTimer);
          settleTimer = 0;
        }
      }
    };
    var onScroll = function () {
      var now = Date.now();
      // Throttled to the bar's own animation budget: every scroll event would
      // cross the bridge hundreds of times a second during a flick, and the only
      // thing the host does with it is restart the same timer.
      if (now - last < 80) return;
      last = now;
      post(true);
      // Armed on the first scroll of a gesture and disarmed once the page has
      // gone quiet. This used to be one setInterval for the life of the page:
      // four wake-ups a second in the webview's event loop, forever, to compare
      // two numbers that only matter while something is actually moving. On a
      // page that sits still for an hour that is ~14,000 pointless timer
      // callbacks, and each one competes with the room's own work.
      if (settleTimer === 0) {
        settleTimer = setInterval(settle, 220);
      }
    };
    document.addEventListener('scroll', onScroll, { capture: true, passive: true });
  } catch (error) { }
})();`;

/**
 * PI_4_STAGE_FOLLOWS_PICTURE
 *
 * Gives the stage the picture's own shape instead of a fixed 16:9.
 *
 * The client's CSS pins the stage to 16:9. That was right while every share was
 * the whole panel; a window share is encoded at the window's rectangle, so a
 * correct picture gets letterboxed into a 1.78 frame and reads as black bars.
 *
 * This changes only the FRAME's aspect. It does not stretch the picture, it does
 * not force it to fill, and it does not touch object-fit: the viewer's own
 * contain/cover/fill setting keeps working, and the stage simply stops being a
 * shape the source does not have. A 808x640 window therefore gets an 808:640
 * frame, and there is nothing left to letterbox into.
 *
 * Theater and fullscreen are excluded, because there the stage is meant to be
 * the whole viewport.
 */
export const PI_4_STAGE_FOLLOWS_PICTURE: string = `(function () {
  try {
    if (window.__piikStageAspect) return;
    window.__piikStageAspect = true;
    var css = '.lr-tv-screen,.lr-tv-screen.has-entry{aspect-ratio:var(--stage-aspect,16/9)}'
      + '.lr-room.is-theater .lr-tv-screen,.lr-room.is-theater .lr-tv-screen.has-entry,'
      + '.lr-tv-screen:fullscreen{aspect-ratio:auto}';
    var install = function () {
      if (document.getElementById('piik-stage-aspect')) return;
      var style = document.createElement('style');
      style.id = 'piik-stage-aspect';
      style.textContent = css;
      (document.head || document.documentElement).appendChild(style);
    };
    // Small integer pair, so the property only changes when the picture does.
    var ratio = function (width, height) {
      var a = Math.round(width), b = Math.round(height), t;
      while (b) { t = a % b; a = b; b = t; }
      if (!a) return '';
      return (Math.round(width) / a) + ' / ' + (Math.round(height) / a);
    };
    var refresh = function () {
      install();
      var videos = document.querySelectorAll('video');
      for (var i = 0; i < videos.length; i++) {
        var video = videos[i];
        var width = video.videoWidth, height = video.videoHeight;
        if (!width || !height) continue;
        var rotation = video.dataset && video.dataset.pictureRotation;
        if (rotation === '90' || rotation === '270') { var swap = width; width = height; height = swap; }
        var value = ratio(width, height);
        if (!value) continue;
        var stage = video.closest('.lr-tv-screen');
        if (stage && stage.style.getPropertyValue('--stage-aspect') !== value) {
          stage.style.setProperty('--stage-aspect', value);
          console.info('piik: stage aspect ' + value);
        }
      }
    };
    install();
    // The room is a single-page app: neither the video nor the stage exists when
    // this runs, and both are replaced when the source changes. Observing the
    // tree catches both without polling every frame.
    document.addEventListener('loadedmetadata', refresh, true);
    if (document.documentElement) {
      new MutationObserver(refresh).observe(document.documentElement, { childList: true, subtree: true });
    } else {
      document.addEventListener('DOMContentLoaded', refresh, { once: true });
    }
    refresh();
  } catch (error) { /* A refused injection leaves the 16:9 stage, which still plays. */ }
})();`;

/**
 * PI_5_REPORT_TRANSPORT_STATS
 *
 * Reports the link's own numbers once a second: available outgoing bandwidth,
 * round-trip time, loss and jitter.
 *
 * The page's WebRTC stack is the only place these exist, and wrapping the
 * constructor is the only way to reach a peer connection the page never exposes.
 * A Proxy rather than a subclass or a hand-built wrapper, because it keeps
 * everything the page might check — the prototype, the name, the static members
 * and instanceof — pointing at the real constructor, so a site that feature-
 * detects its own API sees no difference. Construction is still the real one;
 * the trap only keeps a reference.
 *
 * Every step is inside a try: a page that refuses the wrap keeps working with an
 * unmeasured link, and the panel says "—" rather than inventing a number.
 */
export const PI_5_REPORT_TRANSPORT_STATS: string = `(function () {
  try {
    if (window.__piikTransportStats) return;
    window.__piikTransportStats = true;
    var Native = window.RTCPeerConnection;
    if (typeof Native !== 'function' || typeof Proxy !== 'function') return;
    var peers = [];
    var Wrapped = new Proxy(Native, {
      construct: function (target, args) {
        var peer = Reflect.construct(target, args);
        try {
          peers.push(peer);
          // A room has one connection; the cap only stops a page that creates
          // and drops connections from growing the list without bound.
          while (peers.length > 4) { peers.shift(); }
        } catch (error) { }
        return peer;
      }
    });
    window.RTCPeerConnection = Wrapped;
    var post = function (payload) {
      try { console.info('piik-stat:' + JSON.stringify(payload)); } catch (error) { }
    };
    var sample = function () {
      for (var i = 0; i < peers.length; i++) {
        (function (peer) {
          try {
            peer.getStats().then(function (report) {
              var out = { bwe: 0, rtt: 0, loss: 0, jitter: 0, fps: 0 };
              report.forEach(function (entry) {
                if (entry.type === 'candidate-pair' && entry.state === 'succeeded') {
                  if (entry.availableOutgoingBitrate) { out.bwe = entry.availableOutgoingBitrate; }
                  if (entry.currentRoundTripTime) { out.rtt = entry.currentRoundTripTime * 1000; }
                }
                if (entry.type === 'outbound-rtp' && entry.kind === 'video' && entry.framesPerSecond) {
                  out.fps = entry.framesPerSecond;
                }
                if (entry.type === 'remote-inbound-rtp' && entry.kind === 'video') {
                  if (typeof entry.fractionLost === 'number') { out.loss = entry.fractionLost * 100; }
                  if (typeof entry.jitter === 'number') { out.jitter = entry.jitter * 1000; }
                }
              });
              post(out);
            }).catch(function () { });
          } catch (error) { }
        })(peers[i]);
      }
    };
    // Armed only while a share is running is not possible from here: the page
    // does not tell us. One report a second with an empty list costs nothing,
    // and getStats on an idle connection is cheap.
    setInterval(sample, 1000);
  } catch (error) { }
})();`;

/** Console prefixes the scripts above report under; parsed in onConsole. */
export const PROBE_PREFIX: string = 'piik-probe:';
export const SCROLL_PREFIX: string = 'piik-scroll:';
export const STATS_PREFIX: string = 'piik-stat:';

/** The verdict for a probe that found nothing wrong. */
export const PROBE_OK: string = '页面侧自检正常。';

/**
 * The array handed to `javaScriptOnDocumentStart`.
 *
 * Module-level, so its identity is stable across builds: the Web node must not
 * be re-created (which would drop the room's session) because an array literal
 * was rebuilt.
 */
export interface PiikInjectedScript {
  script: string;
  scriptRules: string[];
}

export const PAGE_SCRIPTS: PiikInjectedScript[] = [
  { script: PI_1_HIDE_BROWSER_CAPTURE, scriptRules: ['*'] },
  { script: PI_2_SEED_CLIENT_LAUNCH, scriptRules: ['*'] },
  { script: PI_3_REPORT_PAGE_SCROLL, scriptRules: ['*'] },
  { script: PI_4_STAGE_FOLLOWS_PICTURE, scriptRules: ['*'] },
  { script: PI_5_REPORT_TRANSPORT_STATS, scriptRules: ['*'] }
];