#pragma once
// Document-start fingerprinting countermeasures, injected in the default
// (embedder) world via WKUserScriptCreateWithSourceInWorld. Runs before
// any page script in every frame. Best-effort hardening only; must never
// throw. NOTE: verify the world named by WKUserScriptCreateWithSourceInWorld
// ("" in browser_window.cpp) is the PAGE's main world -- in an isolated
// world none of these overrides are visible to page scripts.
//
// The script is generated per window (buildPrivacyScript) because the two
// window kinds (media_policy.h) need opposite things:
//
//  strict window: WebRTC / getUserMedia / WebGL are removed outright, and
//    the remaining fingerprint surfaces (canvas readback, audio analyser,
//    voices, text metrics, gamepads) are neutralised.
//  media window: WebRTC / devices / WebGL are left working. Only the
//    GPU/driver strings are masked, small readbacks are noised, and
//    (optionally) ICE is forced to relay-only. Nothing the call sites
//    sniff (navigator.*, audio, layout) is touched, because "unsupported
//    browser" pages and broken calls cost more than the bits they hide.
//
// Design rules learned from the first version of this script:
//  * Never zero readbacks: all-zero pixels are a recognisable signature and
//    break QR codes / image editors. Add tiny deterministic noise seeded
//    per window instead: the same read always returns the same bytes (a
//    double-read check finds nothing), while two windows differ, so
//    windows cannot be linked by canvas hash.
//  * Never claim a different GPU (limits/extensions would contradict it).
//    Mask to the generic strings Safari-family WebKit already reports.
//  * Don't invent properties real WebKit lacks (deviceMemory, vendor ''):
//    an extra property is itself a fingerprint.
//  * Overridden functions report "[native code]" from toString().

#include <cstdint>
#include <string>

inline const char* kPrivacyScriptCommon = R"JS(
const define = (obj, prop, value) => {
  try { Object.defineProperty(obj, prop, { value, configurable: true, writable: true }); } catch (e) {}
};
const nav = navigator;

// ---- look native: toString() of our wrappers reports [native code] ----
const natives = new WeakMap();
const origFnToString = Function.prototype.toString;
const fakeFnToString = function toString() {
  const n = natives.get(this);
  return n !== undefined ? n : origFnToString.call(this);
};
natives.set(fakeFnToString, 'function toString() { [native code] }');
define(Function.prototype, 'toString', fakeFnToString);
const mark = (fn, name) => {
  try { natives.set(fn, 'function ' + (name || fn.name) + '() { [native code] }'); } catch (e) {}
  return fn;
};

// ---- deterministic per-window noise (never random: reads must repeat) ----
const hash = (i) => {
  let t = (CFG.seed ^ Math.imul(i + 1, 0x9E3779B1)) | 0;
  t = Math.imul(t ^ (t >>> 15), t | 1);
  t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
  return (t ^ (t >>> 14)) >>> 0;
};
// Roughly 1 pixel in 8 gets +-1 on one colour channel. Fully transparent
// pixels stay untouched so blank canvases stay blank.
const perturb = (data) => {
  for (let p = 0; p + 3 < data.length; p += 4) {
    if (data[p + 3] === 0) continue;
    const h = hash(p >> 2);
    if ((h & 7) !== 0) continue;
    const c = (h >>> 3) % 3;
    const v = data[p + c];
    data[p + c] = (h & 0x100) ? (v < 255 ? v + 1 : v - 1) : (v > 0 ? v - 1 : v + 1);
  }
};
// Fingerprint probes read small areas; video effects read whole frames
// every frame. Media windows only noise the small reads.
const SMALL = 256 * 256;

// ---- canvas readback ----
try {
  const C2D = CanvasRenderingContext2D.prototype;
  const origGetImageData = C2D.getImageData;
  const origToDataURL = HTMLCanvasElement.prototype.toDataURL;
  const origToBlob = HTMLCanvasElement.prototype.toBlob;
  const origGetContext = HTMLCanvasElement.prototype.getContext;
  // Noisy copy of `canvas`, or null when it cannot be copied (tainted,
  // too big, WebGL buffer already cleared): callers then use the original.
  const noisyCopy = (canvas) => {
    try {
      const w = canvas.width, h = canvas.height;
      if (!w || !h || w * h > 16777216) return null;
      // Media windows: only small canvases (fingerprint probes) are noised; large
      // ones are video-effect frames and a CPU readback here would stall them.
      if (CFG.media && w * h > SMALL) return null;
      const t = document.createElement('canvas');
      t.width = w; t.height = h;
      const tc = origGetContext.call(t, '2d');
      tc.drawImage(canvas, 0, 0);
      const img = origGetImageData.call(tc, 0, 0, w, h);
      perturb(img.data);
      tc.putImageData(img, 0, 0);
      return t;
    } catch (e) { return null; }
  };
  HTMLCanvasElement.prototype.toDataURL = mark(function toDataURL() {
    return origToDataURL.apply(noisyCopy(this) || this, arguments);
  });
  HTMLCanvasElement.prototype.toBlob = mark(function toBlob() {
    return origToBlob.apply(noisyCopy(this) || this, arguments);
  });
  C2D.getImageData = mark(function getImageData() {
    const out = origGetImageData.apply(this, arguments);
    try { if (!CFG.media || out.width * out.height <= SMALL) perturb(out.data); } catch (e) {}
    return out;
  });
} catch (e) {}
)JS";

inline const char* kPrivacyScriptStrict = R"JS(
if (!CFG.media) {
  // ---- WebGL: not available in strict windows ----
  try {
    const isGL = (t) => typeof t === 'string' && /^(experimental-)?webgl2?$/i.test(t);
    const wrap = (proto) => {
      if (!proto || !proto.getContext) return;
      const orig = proto.getContext;
      proto.getContext = mark(function getContext(type) {
        if (isGL(type)) return null;
        return orig.apply(this, arguments);
      });
    };
    wrap(HTMLCanvasElement.prototype);
    if (window.OffscreenCanvas) wrap(OffscreenCanvas.prototype);
    define(window, 'WebGLRenderingContext', undefined);
    define(window, 'WebGL2RenderingContext', undefined);
  } catch (e) {}
  // ---- WebRTC / capture: not available in strict windows ----
  try {
    define(window, 'RTCPeerConnection', undefined);
    define(window, 'webkitRTCPeerConnection', undefined);
    define(nav, 'mediaDevices', undefined);
  } catch (e) {}
  // ---- coarse, stable values (only ones real WebKit already has) ----
  try { define(nav, 'hardwareConcurrency', 4); } catch (e) {}
  try { define(nav, 'connection', undefined); } catch (e) {}
  if (nav.getBattery) {
    try {
      nav.getBattery = mark(function getBattery() {
        return Promise.resolve({ charging: true, chargingTime: 0, dischargingTime: Infinity, level: 1,
                                 addEventListener() {}, removeEventListener() {} });
      });
    } catch (e) {}
  }
  // ---- AudioContext analyser readback ----
  try {
    const AC = window.AudioContext || window.webkitAudioContext;
    if (AC && AC.prototype.createAnalyser) {
      const orig = AC.prototype.createAnalyser;
      AC.prototype.createAnalyser = mark(function createAnalyser() {
        const a = orig.apply(this, arguments);
        try {
          a.getFloatFrequencyData = mark(function getFloatFrequencyData() {});
          a.getByteFrequencyData = mark(function getByteFrequencyData(arr) { try { arr.fill(0); } catch (e) {} });
          a.getFloatTimeDomainData = mark(function getFloatTimeDomainData() {});
          a.getByteTimeDomainData = mark(function getByteTimeDomainData(arr) { try { arr.fill(128); } catch (e) {} });
        } catch (e) {}
        return a;
      });
    }
  } catch (e) {}
  // ---- installed voices leak ----
  try { if (window.speechSynthesis) window.speechSynthesis.getVoices = mark(function getVoices() { return []; }); } catch (e) {}
  // ---- text metrics: whole-pixel widths kill sub-pixel font probing ----
  try {
    const origMeasure = CanvasRenderingContext2D.prototype.measureText;
    CanvasRenderingContext2D.prototype.measureText = mark(function measureText() {
      const m = origMeasure.apply(this, arguments);
      try { Object.defineProperty(m, 'width', { value: Math.round(m.width), configurable: true }); } catch (e) {}
      return m;
    });
  } catch (e) {}
  // ---- gamepads ----
  try { if (nav.getGamepads) nav.getGamepads = mark(function getGamepads() { return [null, null, null, null]; }); } catch (e) {}
}
)JS";

inline const char* kPrivacyScriptMedia = R"JS(
if (CFG.media) {
  // ---- WebGL: keep it working, hide the GPU/driver identity ----
  // The unmasked vendor/renderer are read with gl.getParameter() using the
  // constants from WEBGL_debug_renderer_info (the extension object has no
  // getParameter of its own), so masking getParameter covers all of them.
  try {
    const hookGL = (proto) => {
      if (!proto) return;
      const origParam = proto.getParameter;
      proto.getParameter = mark(function getParameter(p) {
        if (p === 0x1F00 || p === 0x9245) return 'WebKit';        // VENDOR / UNMASKED_VENDOR_WEBGL
        if (p === 0x1F01 || p === 0x9246) return 'WebKit WebGL';  // RENDERER / UNMASKED_RENDERER_WEBGL
        return origParam.apply(this, arguments);
      });
      // Seeded noise on small RGBA readbacks only (fingerprint probes);
      // whole-frame reads used by video effects are left exact.
      const origRead = proto.readPixels;
      proto.readPixels = mark(function readPixels(x, y, w, h, format, type, pixels) {
        const r = origRead.apply(this, arguments);
        try {
          if (format === 0x1908 && pixels && pixels.BYTES_PER_ELEMENT === 1 && w * h <= SMALL)
            perturb(pixels);
        } catch (e) {}
        return r;
      });
    };
    hookGL(window.WebGLRenderingContext && WebGLRenderingContext.prototype);
    hookGL(window.WebGL2RenderingContext && WebGL2RenderingContext.prototype);
  } catch (e) {}
  // ---- WebRTC: optionally hide your IP from peers ----
  // relay-only: every ICE candidate goes through a TURN server, so peers
  // never see your addresses. Needs the call service to offer TURN.
  try {
    if (CFG.relayOnly && window.RTCPeerConnection) {
      const Orig = window.RTCPeerConnection;
      const Wrapped = function RTCPeerConnection(cfg, constraints) {
        if (!new.target) return Orig.apply(this, arguments); // let the original throw
        const c = Object.assign({}, cfg || {}, { iceTransportPolicy: 'relay' });
        return Reflect.construct(Orig, [c, constraints], new.target);
      };
      Wrapped.prototype = Orig.prototype;
      Object.setPrototypeOf(Wrapped, Orig); // keep statics (generateCertificate, ...)
      // A page must not be able to lift the policy afterwards.
      const origSetConfig = Orig.prototype.setConfiguration;
      if (origSetConfig) {
        Orig.prototype.setConfiguration = mark(function setConfiguration(cfg) {
          const c = Object.assign({}, cfg || {}, { iceTransportPolicy: 'relay' });
          return origSetConfig.call(this, c);
        });
      }
      mark(Wrapped, 'RTCPeerConnection');
      define(window, 'RTCPeerConnection', Wrapped);
      if (window.webkitRTCPeerConnection) define(window, 'webkitRTCPeerConnection', Wrapped);
    }
  } catch (e) {}
}
)JS";

// `seed`: random per window process (never persisted). `webrtcIpPolicy`:
// 0 = default, 1 = relay-only (BrowserSettings::webrtcIpPolicy).
inline std::string buildPrivacyScript(bool mediaMode, uint32_t seed, int webrtcIpPolicy)
{
    std::string s = "(() => { try {\nconst CFG = { media: ";
    s += mediaMode ? "true" : "false";
    s += ", seed: " + std::to_string(seed) + ", relayOnly: ";
    s += webrtcIpPolicy == 1 ? "true" : "false";
    s += " };\n";
    s += kPrivacyScriptCommon;
    s += kPrivacyScriptStrict;
    s += kPrivacyScriptMedia;
    s += "\n} catch (e) {} })();\n";
    return s;
}
