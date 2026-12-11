'use strict';

const api = (p, opt) => fetch('/api' + p, opt).then(async r => {
  const body = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(body.error || r.statusText);
  return body;
});
const put = (p, obj) => api(p, {
  method: 'PUT', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(obj)
});
const post = (p, obj) => api(p, {
  method: 'POST', headers: {'Content-Type': 'application/json'},
  body: obj === undefined ? undefined : JSON.stringify(obj)
});

const $ = id => document.getElementById(id);

// Periodic updates write only what changed. Rewriting an element with the same value still makes
// the browser lay the page out again, and Chrome closes an open drop-down (a Source list, say)
// when it does.
const setText = (el, t) => { if (el && el.textContent !== t) el.textContent = t; };
const setClass = (el, c) => { if (el && el.className !== c) el.className = c; };
const setAttr = (el, k, v) => { if (el && el[k] !== v) el[k] = v; };
// Replaces a <select>'s options only when the list itself changed.
function setOptions(sel, html) {
  if (!sel || sel._opts === html) return;
  sel._opts = html;
  sel.innerHTML = html;
}
// NIN counts every input channel the ring carries: the engine card's ADCs, the network channels
// and the device inputs (a USB interface's). NIN_LOCAL counts only the ADCs, and is what the
// channel map is about — TDM slots are physical, so no other channel has a slot to be mapped to.
// Both are replaced from state.limits at startup; the values here are only what an older daemon
// that reports neither would imply.
let NIN = 6, NIN_LOCAL = 6;
const NOUT = 8;
// Per ring column, from state.inputs: `local` | `net` | `device`, what the daemon calls it, and
// whether a device is on it. An older daemon sends no kind: its columns past the ADCs are network.
const inputKind = [], inputNames = [], deviceActive = [];
// Columns of an unplugged device. The daemon keeps them, and the device's routing, for when it is
// plugged back in; the console shows nothing of it meanwhile.
const deviceGone = [];
let NET_BASE = 6;
const isNetInput = ch => (inputKind[ch] ? inputKind[ch] === 'net' : ch >= NIN_LOCAL);

// Text from the daemon that came from a device (an ALSA card name, a USB product string) goes into
// markup: escape it.
const esc = s => String(s == null ? '' : s).replace(/[&<>"']/g,
  c => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'}[c]));

// A network channel's ring slot is permanent — it has to be, or a freeze taken after the sender
// disconnected would have nothing to analyse — but there is no reason to SHOW one nobody has ever
// used. This is the daemon's fact about the channel, deliberately kept apart from inputEnabled,
// which is the user's own show/hide preference and must not be overwritten by a sender appearing.
const netAvailable = [];
const inputAvailable = ch => isNetInput(ch) ? netAvailable[ch - NET_BASE] === true
  : inputKind[ch] === 'device' ? deviceActive[ch] === true && !deviceGone[ch] : true;
// What the console calls an input, everywhere it names one (cards, pickers, scope lanes, captions):
// the daemon's label — IN n for the engine card, NET n, or the device's own ("HDA Intel PCH:
// ALC897 Analog L") — so one input never reads as "IN 13" in one place and its card name in
// another. inputText is the plain string, for a canvas or a title; inputLabel is it escaped, for
// markup.
const inputText = ch => inputNames[ch] ||
  (isNetInput(ch) ? `NET ${ch - NET_BASE + 1}` : `IN ${ch + 1}`);
const inputLabel = ch => esc(inputText(ch));

// Marks the columns of every unplugged device in state.sources.
function applyDeviceGone(sources) {
  deviceGone.length = 0;
  (sources || []).forEach(h => {
    if (h.present !== false) return;
    for (let c = h.first; c < h.first + h.channels; c++) deviceGone[c] = true;
  });
}

// Takes each column's kind, label and whether a device is on it from state.inputs. True when a
// device input came or went, which is when the cards and lanes need building again.
function applyInputMeta(inputs) {
  let changed = false;
  (inputs || []).forEach(i => {
    const kind = i.kind || (i.ch >= NIN_LOCAL ? 'net' : 'local');
    const label = i.label || '';
    const dev = kind === 'device' && i.active !== false;
    if (inputKind[i.ch] !== kind || inputNames[i.ch] !== label || deviceActive[i.ch] !== dev) changed = true;
    inputKind[i.ch] = kind;
    inputNames[i.ch] = label;
    deviceActive[i.ch] = dev;
  });
  const first = inputKind.indexOf('net');
  NET_BASE = first >= 0 ? first : NIN_LOCAL;
  return changed;
}

const tabActive = name => $(name).classList.contains('active');

// localStorage access throws, not just returns null, when the origin has storage blocked
// (browser "block site data", an enterprise policy on this plain-http LAN address). Some of
// these reads run first in the /state chain, where an unguarded throw would skip building the
// whole UI and get swallowed as a "cannot reach the daemon" error — a healthy device
// misreported as dead. So every access goes through these two.
const lsGet = key => {
  try { return localStorage.getItem(key); } catch (e) { return null; }
};
const lsSet = (key, val) => {
  try { localStorage.setItem(key, val); } catch (e) { /* storage blocked / private mode */ }
};

// Non-modal error strip. alert() steals focus and blocks the page — on a bench instrument
// that interrupts exactly the moment you are watching.
function toast(msg) {
  let t = $('toast');
  if (!t) {
    t = document.createElement('div');
    t.id = 'toast';
    document.body.appendChild(t);
  }
  t.textContent = msg;
  t.classList.add('show');
  clearTimeout(toast.timer);
  toast.timer = setTimeout(() => t.classList.remove('show'), 4000);
}

let state = null;
let rate = 96000;
let envColumnFrames = 480;
let gainMinDb = 0, gainMaxDb = 40;

// ---------------------------------------------------------------- tabs

// The open tab is the URL's hash, so a reload, a bookmark or a link sent to a colleague comes back
// to it. Inputs and Outputs were one Dashboard tab, "dash": a hash from before the split lands on
// Inputs, where its meters went, and is rewritten so the address bar stops showing it.
const DEFAULT_TAB = 'in';
const TAB_ALIASES = {dash: 'in'};

// The tab the hash names, or the default for none, an unknown name or a tab this device does not
// have. A hidden tab (Bluetooth) counts as missing only once /state has said whether it is there.
function tabFromHash() {
  let name = location.hash.slice(1);
  name = TAB_ALIASES[name] || name;
  const btn = [...document.querySelectorAll('.tab[data-tab]')].find(t => t.dataset.tab === name);
  return btn && $(name) && !(state && btn.hidden) ? name : DEFAULT_TAB;
}

// Buttons and panels only: safe before /state has arrived, so a restored tab shows from the first
// paint instead of flashing Inputs while the page loads.
function selectTab(name) {
  document.querySelectorAll('.tab').forEach(t => t.classList.toggle('active', t.dataset.tab === name));
  document.querySelectorAll('.panel').forEach(p => p.classList.toggle('active', p.id === name));
  // replaceState, not a new history entry: Back leaves the console rather than walking the tabs,
  // and setting the hash this way does not fire hashchange back at us.
  if (location.hash !== '#' + name) history.replaceState(null, '', '#' + name);
}

function openTab(name) {
  selectTab(name);
  // A canvas in a display:none panel measures zero, so neither could draw until now.
  if (name === 'scope') drawScope();
  else if (name === 'in') redrawSpectra();
  else if (name === 'net') refreshNet();
  syncBtPoll(name);
}

document.querySelectorAll('[data-tab]').forEach(el => {
  el.addEventListener('click', e => {
    e.preventDefault();
    openTab(el.dataset.tab);
    // A link into the middle of a tab (the Bluetooth output, below the card's own outputs).
    const to = el.dataset.scroll && $(el.dataset.scroll);
    if (to) to.scrollIntoView({block: 'start'});
  });
});
// A hash typed into the address bar, or a bookmark of another tab opened from this page.
window.addEventListener('hashchange', () => { if (state) openTab(tabFromHash()); });
selectTab(tabFromHash());

// A resize gives every canvas a new backing store; nothing else repaints them. Debounced,
// because a drag of the window edge fires this continuously.
let resizeTimer = null;
window.addEventListener('resize', () => {
  clearTimeout(resizeTimer);
  resizeTimer = setTimeout(() => {
    redrawSpectra();
    fitDelayResult();
    if (srvFrozen()) invalidateWindows();   // the window fetch is sized to the canvas
    scopeDirty = true;
  }, 150);
});

// ---------------------------------------------------------------- listen
//
// AudioWorklet requires a secure context, so it does not exist on a plain http:// origin
// like http://soundtester.local. Chaining AudioBufferSourceNodes works everywhere and is
// what this device needs: the toggle click is the user gesture the autoplay policy wants.
//
// Each input can be sent to the left ear, the right ear, both, or neither. A ChannelMerger
// is the mixer: everything connected to its input 0 is summed into the left channel and
// everything on input 1 into the right, so IN 1 -> L and IN 2 -> R reproduces a stereo pair,
// and three inputs on L are heard on top of each other.
//
// All of it shares ONE AudioContext and ONE timeline. Every chunk arrives stamped with its
// absolute capture sample index and is scheduled at anchorT + (sample - anchorN) / rate — so
// two channels carrying the same instant play at the same instant, to the sample. Per-channel
// timelines would sit at a random offset from each other and turn a stereo source into an
// audible echo.

const RAMP_S = 0.02;   // stepping a gain from 0 to 1 under a running stream is an audible click

// Every gain move rides this ramp — the monitor volume and the per-ear taps alike.
function rampGain(gainNode, target) {
  const g = gainNode.gain, t = monitor.ctx.currentTime;
  g.cancelScheduledValues(t);
  g.setValueAtTime(g.value, t);
  g.linearRampToValueAtTime(target, t + RAMP_S);
}

// Monitor volume. This is the browser's playback level, not the device's: it hangs off the far
// end of the graph, downstream of the merger, so it lifts every channel and both ears together
// and leaves the samples the daemon measures untouched. The per-input Gain slider is the other
// thing entirely — that one is make-up gain applied on the device, and it moves the meters.
const MON_MIN_DB = -20, MON_MAX_DB = 40;
const dbToLin = db => Math.pow(10, db / 20);
let monitorDb = 0;

// How far ahead of real time the browser schedules monitor audio: the playback buffer. A bigger
// buffer rides out a jittery link (fewer of the late chunks connWatch flags) but adds that much
// delay between the device and what you hear. A buffer longer than the link's stalls (a VPN that
// drops out for a few seconds) plays straight through them. Configurable on the Inputs tab.
const MON_LAT_MIN_MS = 50, MON_LAT_MAX_MS = 5000;
let monLatency = 0.15;   // seconds

// How far ahead of playback a queued chunk becomes an audio node. The browser's audio thread walks
// every scheduled node on each render quantum, played yet or not, so a 5 s buffer held as nodes
// (~500 of them) costs enough per quantum to miss deadlines, which is heard as clicks. The rest of
// the buffer waits in a plain queue. A tab playing audio is exempt from timer throttling, so the
// pump below keeps well ahead of this.
const NODE_LOOKAHEAD_S = 1.0;

// Listen codec. PCM (raw S16) is the wire default and the always-available fallback; Opus is
// opt-in per connection (?codec=opus) and decoded in the browser by the vendored WASM decoder,
// which keeps channels sample-aligned exactly as PCM does (each chunk still carries its absolute
// capture index). listenCodec is the user's preference; opusAvailable gates it on both the daemon
// (a supported sample rate) and the decoder library having loaded.
let listenCodec = 'pcm';
let listenBitrate = 96;   // kbps, per channel
let opusRate = 48000;     // the rate the daemon encodes Opus at; the decoder is built for it
let opusAvailable = false;
const OpusDecoderClass = (window['opus-decoder'] && window['opus-decoder'].OpusDecoder) || null;

const monitor = {
  ctx: null,
  merger: null,    // input 0 = left ear, input 1 = right; Web Audio sums each input's connections
  master: null,    // monitor volume, applied to the summed mix
  anchorN: null,   // capture sample mapped to anchorT on the context clock
  anchorT: 0,
  lastLate: -Infinity,   // context time of the last late chunk, so one stall is one dropout

  ensure() {
    if (!this.ctx) {
      this.ctx = new (window.AudioContext || window.webkitAudioContext)({sampleRate: rate});
      this.merger = this.ctx.createChannelMerger(2);
      this.master = this.ctx.createGain();
      this.master.gain.value = dbToLin(monitorDb);   // the slider may have been moved before this
      this.merger.connect(this.master);
      this.master.connect(this.ctx.destination);
      // Feeds the nodes during a stall too, when no chunk arrives to do it.
      setInterval(() => { for (const l of listeners.values()) l.pump(); }, 100);
    }
    if (this.ctx.state === 'suspended') this.ctx.resume();
    return this.ctx;
  },

  setVolume(db) {
    if (!this.master) return;   // nothing is playing yet; ensure() will pick monitorDb up
    rampGain(this.master, dbToLin(db));
  },

  // Absolute capture sample -> context play time for listener `li`'s chunk, or null to drop it.
  // Chunks are scheduled monLatency ahead of real time (the playback buffer).
  //
  // A chunk mapped into the past (or barely ahead) arrived too late to play. Usually that is a
  // stalled link: TCP holds everything sent during the stall and then delivers it in one burst,
  // oldest first. Those chunks are dropped, not re-timed. Once the burst catches up, the stream
  // carries on at the same anchor and the same latency, so the stall is heard as a gap. Re-timing
  // the backlog instead would stack seconds of audio on top of what is already queued, which is
  // heard as a loud burst of noise.
  //
  // The anchor only moves when it has to, and then for EVERY stream at once: when a stream stays
  // late and is not catching up (the link's delay grew, or the capture and DAC clocks drifted
  // apart by a buffer's worth), or when a chunk maps past the buffer (a capture discontinuity).
  // Everything already queued is stopped first, so a re-anchor is one short gap on all channels
  // that come out of it still aligned with each other. A per-stream recovery would not be.
  timeFor(sample, li) {
    const now = this.ctx.currentTime;
    if (this.anchorN === null) {
      this.anchorN = sample;
      this.anchorT = now + monLatency;
    }
    const t = this.anchorT + (sample - this.anchorN) / rate;
    if (t > now + monLatency + 0.45) {
      this.reanchor(sample, now);
      return now + monLatency;
    }
    if (t >= now + 0.02) {
      li.late = null;
      return t;
    }

    // Late. A burst replays a whole stall; it counts as one dropout, not one per chunk.
    if (now - this.lastLate > 0.5) connWatch.drop();
    this.lastLate = now;
    const late = now - t;
    // Catching up means the lateness falls by at least 10% of the time spent waiting for it.
    if (!li.late || late < li.late.late - 0.05) {
      if (!li.late || now - li.late.t >= 0.5) li.late = {t: now, late};
      return null;
    }
    if (now - li.late.t < 0.5) return null;
    this.reanchor(sample, now);
    return now + monLatency;
  },

  // Drop everything queued, then map `sample` to a full buffer ahead of `now`.
  reanchor(sample, now) {
    this.flush(now);
    this.anchorN = sample;
    this.anchorT = now + monLatency;
  },

  // Drop everything queued; the next chunk to arrive sets a fresh anchor.
  flush(now) {
    for (const l of listeners.values()) l.flush(now);
    this.anchorN = null;
  },

  idle() {
    if (listeners.size === 0) this.anchorN = null;  // next session anchors fresh
  }
};

// A dropout you HEAR has two possible causes: the device's own xruns (already in the header) or a
// slow / lossy link between this browser and the Sound Tester. Monitor audio reaching us too late
// to play on time is the link, and a live listen socket closing on its own is the same story, so
// they get their own banner. The count clears once the link has run clean for a few seconds.
const connWatch = {
  count: 0,
  timer: null,
  drop(reason) {
    noteNetDrop();
    this.count++;
    const b = $('connbanner');
    if (!b) return;
    $('conntext').textContent =
      `${this.count} dropout${this.count > 1 ? 's' : ''} in the last few seconds${reason ? ' — ' + reason : ''}.`;
    b.classList.remove('hidden');
    clearTimeout(this.timer);
    this.timer = setTimeout(() => { this.count = 0; b.classList.add('hidden'); }, 6000);
  },
};

// The header's running tally of network dropouts since the page loaded: late monitor audio, a
// listen socket lost, or the feed stalling. One stall usually trips several of those at once, so
// anything within a few seconds of the last one is the same dropout.
let netDrops = 0, netDropLast = -Infinity;
function noteNetDrop() {
  const now = performance.now();
  if (now - netDropLast > 5000) netDrops++;
  netDropLast = now;
  const pill = $('netdrops');
  pill.textContent = `net drops ${netDrops}`;
  pill.className = 'pill warn';
  pill.title = `Network dropouts since this page loaded; the last at ${new Date().toLocaleTimeString()}.`;
}

class Listener {
  constructor(ch) {
    this.ch = ch;
    this.sides = {l: false, r: false};
    this.codec = (listenCodec === 'opus' && opusAvailable) ? 'opus' : 'pcm';
    this.dec = null;
    this.ws = null;
    this.closed = false;
    const ctx = monitor.ensure();

    // One socket per channel however many ears it feeds. Opening a second stream for the
    // second ear would carry identical audio and burn another of the device's twelve slots.
    this.taps = {l: ctx.createGain(), r: ctx.createGain()};
    this.taps.l.gain.value = 0;
    this.taps.r.gain.value = 0;
    this.taps.l.connect(monitor.merger, 0, 0);
    this.taps.r.connect(monitor.merger, 0, 1);
    this.queue = [];         // [AudioBuffer, play time] not yet a node (NODE_LOOKAHEAD_S)
    this.srcs = new Set();   // chunks scheduled and not yet played out, so a flush can stop them
    this.late = null;        // {t, late}: when this stream went late, and by how much (timeFor)

    if (this.codec === 'opus') this.connectOpus();
    else this.connect('pcm');
  }

  connect(codec) {
    if (this.closed) return;   // user stopped while the decoder was still compiling
    this.codec = codec;
    const q = codec === 'opus' ? '?codec=opus' : '';
    this.ws = new WebSocket(`ws://${location.host}/api/listen/${this.ch}${q}`);
    this.ws.binaryType = 'arraybuffer';
    this.ws.onmessage = e => this.onchunk(e.data);
    // A socket still feeding an ear that closes on its own is a dropped connection, not a user
    // stop (which clears the sides first, so this.live is already false by the time it closes).
    this.ws.onclose = () => {
      if (this.live) connWatch.drop('the audio stream dropped');
      this.stop();
    };
  }

  connectOpus() {
    // The decoder compiles its WASM asynchronously; open the socket only once it is ready, and
    // fall back to PCM if it fails to load so listening always works.
    let dec;
    try {
      dec = new OpusDecoderClass({channels: 1, streamCount: 1, coupledStreamCount: 0,
                                  channelMappingTable: [0], preSkip: 0, sampleRate: opusRate});
    } catch (e) { this.connect('pcm'); return; }
    this.dec = dec;
    dec.ready.then(() => this.connect('opus'))
             .catch(() => { this.dec = null; this.connect('pcm'); });
  }

  get live() { return this.sides.l || this.sides.r; }

  // Only the tap gains move. The stream, its scheduling and the shared anchor are untouched,
  // so routing a channel to the other ear — or dropping it and bringing it back — never
  // re-times anything: whatever is still playing stays sample-aligned with it.
  setSide(side, on) {
    this.sides[side] = on;
    rampGain(this.taps[side], on ? 1 : 0);
  }

  // Fed to both taps unconditionally; which ears actually hear it is the taps' gains. Scheduled
  // on the shared timeline by the chunk's absolute capture index; a late chunk is dropped.
  schedule(ab, start) {
    const t = monitor.timeFor(start, this);
    if (t === null) return;
    this.queue.push([ab, t]);
    this.pump();
  }

  // Turn queued chunks due within NODE_LOOKAHEAD_S into nodes. One whose time has already passed
  // (the page was stalled that long) is dropped: started late it would play over the next one.
  pump() {
    const now = monitor.ctx.currentTime;
    while (this.queue.length && this.queue[0][1] < now + NODE_LOOKAHEAD_S) {
      const [ab, t] = this.queue.shift();
      if (t < now + 0.005) continue;
      const src = monitor.ctx.createBufferSource();
      src.buffer = ab;
      src.connect(this.taps.l);
      src.connect(this.taps.r);
      src.onended = () => this.srcs.delete(src);
      this.srcs.add(src);
      src.start(t);
    }
  }

  // Stop everything queued, so a new anchor never plays on top of the old one's audio.
  flush(now) {
    for (const s of this.srcs) { try { s.stop(now); } catch (e) { /* never started */ } }
    this.srcs.clear();
    this.queue.length = 0;
    this.late = null;
  }

  // Opus: [u64 capture index][raw Opus packet]. Decode to Float32 @ opusRate and schedule on the
  // shared timeline by the SAME absolute index the PCM path uses, so channels stay sample-aligned.
  // A 48 kHz buffer in the 96 kHz context is resampled by the source node on playback.
  onopus(buf, start) {
    if (!this.dec) return;
    let out;
    try { out = this.dec.decodeFrame(new Uint8Array(buf, 8)); } catch (e) { return; }
    const n = out.samplesDecoded;
    if (!n) return;   // an encoder warm-up frame with nothing to play yet
    const ab = monitor.ctx.createBuffer(1, n, out.sampleRate);
    ab.getChannelData(0).set(out.channelData[0].subarray(0, n));
    this.schedule(ab, start);
  }

  onchunk(buf) {
    if (this.closed) return;   // a message already in flight when the user stopped
    const ctx = monitor.ctx;
    const view = new DataView(buf);
    const start = Number(view.getBigUint64(0, true));
    if (this.codec === 'opus') { this.onopus(buf, start); return; }
    const pcm = new Int16Array(buf, 8);

    // Browsers honor {sampleRate} by resampling internally, so ratio is 1 in practice; the
    // fallback keeps the duration correct if a context ever comes back at another rate.
    const ratio = ctx.sampleRate / rate;
    const n = Math.round(pcm.length * ratio);
    const ab = ctx.createBuffer(1, n, ctx.sampleRate);
    const out = ab.getChannelData(0);
    if (ratio === 1) {
      for (let i = 0; i < n; i++) out[i] = pcm[i] / 32768;
    } else {
      for (let i = 0; i < n; i++) {
        const x = i / ratio, i0 = Math.floor(x), f = x - i0;
        const a = pcm[Math.min(i0, pcm.length - 1)] / 32768;
        const b = pcm[Math.min(i0 + 1, pcm.length - 1)] / 32768;
        out[i] = a + (b - a) * f;
      }
    }

    this.schedule(ab, start);
  }

  stop() {
    this.closed = true;
    try { if (this.ws) this.ws.close(); } catch (e) { /* already gone */ }
    if (this.dec) {
      // Free after the WASM is ready — free() throws if it never finished compiling.
      const d = this.dec;
      this.dec = null;
      Promise.resolve(d.ready).then(() => d.free()).catch(() => {});
    }
    // Only clear the registry slot if it is still ours. A codec switch replaces the entry with a
    // fresh Listener before this (old) socket's onclose fires a second stop(); without this guard
    // that late stop would evict the replacement.
    if (listeners.get(this.ch) === this) listeners.delete(this.ch);
    // Up to a monitor buffer of this channel is already scheduled. Fade it, then tear the nodes
    // down: disconnecting immediately truncates that tail mid-waveform, which is a click.
    this.setSide('l', false);
    this.setSide('r', false);
    setTimeout(() => {
      this.flush(monitor.ctx.currentTime);
      try { this.taps.l.disconnect(); } catch (e) { /* already gone */ }
      try { this.taps.r.disconnect(); } catch (e) { /* already gone */ }
    }, RAMP_S * 1000 + 50);
    monitor.idle();
    syncListenButtons(this.ch);
  }
}

const listeners = new Map();

function syncListenButtons(ch) {
  const l = listeners.get(ch);
  for (const side of ['l', 'r']) {
    const btn = $('listen' + side.toUpperCase() + ch);
    if (btn) btn.classList.toggle('on', !!(l && l.sides[side]));
  }
}

function toggleListen(ch, side) {
  let l = listeners.get(ch);
  if (!l) {
    l = new Listener(ch);
    listeners.set(ch, l);
  }
  l.setSide(side, !l.sides[side]);
  if (l.live) syncListenButtons(ch); else l.stop();
}

// Survives a reload: on a bench you set the monitor level once for the device under test and
// then stop thinking about it.
function initMonitorVolume() {
  const saved = parseFloat(lsGet('monitor_db'));
  monitorDb = Number.isFinite(saved) ? Math.min(MON_MAX_DB, Math.max(MON_MIN_DB, saved)) : 0;

  const sl = $('monvol');
  sl.min = MON_MIN_DB;
  sl.max = MON_MAX_DB;
  sl.value = monitorDb;
  setMonitorLabel(monitorDb);
  sl.oninput = e => {
    monitorDb = parseFloat(e.target.value);
    setMonitorLabel(monitorDb);
    monitor.setVolume(monitorDb);
    lsSet('monitor_db', String(monitorDb));
  };
}

function setMonitorLabel(db) {
  const el = $('monvolv');
  el.textContent = db === 0 ? 'unity' : (db > 0 ? '+' : '') + db.toFixed(1);
  el.classList.toggle('active', db > 0);
}

// Also survives a reload, for the same bench reason. Stored in ms because that is what the slider
// and the readout speak; monLatency stays in seconds because that is what the scheduler speaks.
// The slider is logarithmic: 50 ms to 5 s on a linear one would leave the low end, where a good
// link wants to sit, a few pixels wide.
const MON_LAT_STEPS = 1000;
const latFromSlider = v => {
  const ms = MON_LAT_MIN_MS * Math.pow(MON_LAT_MAX_MS / MON_LAT_MIN_MS, v / MON_LAT_STEPS);
  return ms < 1000 ? Math.round(ms / 10) * 10 : Math.round(ms / 100) * 100;
};
const latToSlider = ms =>
  Math.round(Math.log(ms / MON_LAT_MIN_MS) / Math.log(MON_LAT_MAX_MS / MON_LAT_MIN_MS) * MON_LAT_STEPS);

function initMonitorLatency() {
  let ms = parseFloat(lsGet('monitor_latency_ms'));
  ms = Number.isFinite(ms) ? Math.min(MON_LAT_MAX_MS, Math.max(MON_LAT_MIN_MS, ms)) : 150;
  monLatency = ms / 1000;

  const sl = $('monlat');
  sl.min = 0;
  sl.max = MON_LAT_STEPS;
  sl.value = latToSlider(ms);
  setLatencyLabel(ms);
  sl.oninput = e => {
    const v = latFromSlider(parseFloat(e.target.value));
    monLatency = v / 1000;
    setLatencyLabel(v);
    lsSet('monitor_latency_ms', String(v));
  };
  // Apply the new buffer once, on release: the queued audio stops and the next chunk anchors
  // at the new depth. Doing it per input event would re-anchor once per pixel of the drag, and
  // only dropping the anchor would play the new timeline over the old one's queue.
  sl.onchange = () => { if (monitor.ctx) monitor.flush(monitor.ctx.currentTime); };
}

function setLatencyLabel(ms) {
  $('monlatv').textContent = ms < 1000 ? `${Math.round(ms)} ms` : `${(ms / 1000).toFixed(1)} s`;
}

// Listen codec + bitrate. PCM is always offered; Opus only when the daemon supports it at the
// current sample rate and the decoder library loaded. The choice is the console's preference
// (persisted, sent explicitly as ?codec=opus); the daemon's wire default stays PCM.
function initCodec() {
  const sel = $('listencodec');
  const opusOpt = sel.querySelector('option[value="opus"]');
  opusOpt.disabled = !opusAvailable;
  opusOpt.textContent = opusAvailable ? 'Opus' : 'Opus (unavailable)';
  if (!opusAvailable && listenCodec === 'opus') listenCodec = 'pcm';
  sel.value = listenCodec;
  sel.onchange = () => {
    listenCodec = (sel.value === 'opus' && opusAvailable) ? 'opus' : 'pcm';
    sel.value = listenCodec;
    lsSet('listen_codec', listenCodec);
    post('/listen/codec', {codec: listenCodec}).catch(e => toast(e.message));
    restartListeners();   // move any live listeners onto the new codec
    updateBitrateVisibility();
  };

  const sl = $('listenbitrate');
  sl.min = state.limits.listen_bitrate_min_kbps || 16;
  sl.max = state.limits.listen_bitrate_max_kbps || 256;
  sl.value = listenBitrate;
  setBitrateLabel(listenBitrate);
  sl.oninput = () => setBitrateLabel(parseInt(sl.value, 10));
  sl.onchange = () => {
    post('/listen/codec', {bitrate_kbps: parseInt(sl.value, 10)})
      .then(r => { listenBitrate = r.bitrate_kbps; sl.value = listenBitrate; setBitrateLabel(listenBitrate); })
      .catch(e => toast(e.message));
  };
  updateBitrateVisibility();
}

function setBitrateLabel(kbps) { $('listenbitratev').textContent = `${kbps} kbps`; }

// The bitrate only bites for Opus; dim it under PCM rather than hide it, so the layout stays put.
function updateBitrateVisibility() {
  $('bitratewrap').style.opacity = listenCodec === 'opus' ? '1' : '0.4';
}

// Switching codec reconnects any live listeners so they pick it up, preserving which ears each was
// feeding. A brief re-anchor glitch on this deliberate action is acceptable.
function restartListeners() {
  for (const [ch, li] of Array.from(listeners)) {
    const sides = {l: li.sides.l, r: li.sides.r};
    if (!(sides.l || sides.r)) continue;
    li.stop();
    const nl = new Listener(ch);
    listeners.set(ch, nl);
    if (sides.l) nl.setSide('l', true);
    if (sides.r) nl.setSide('r', true);
    syncListenButtons(ch);
  }
}

// ---------------------------------------------------------------- cards

const dbToPct = db => Math.max(0, Math.min(100, (db + 60) / 60 * 100));

// Padded to a fixed width, because the card's layout must not depend on how many digits the
// reading happens to have. .readout is white-space: pre so the padding survives.
const pad = (s, n) => String(s).padStart(n);
const fmtDb = db => pad(db > -119 ? db.toFixed(1) : '-inf', 6);
// Three decimals on a 38 % reading is noise, and it is four characters wider than the slot.
const fmtThd = p => pad(p >= 10 ? p.toFixed(1) : p >= 1 ? p.toFixed(2) : p.toFixed(3), 6);

// Per-input on/off, kept on the client and surviving a reload. Disabling an input stops the page
// rendering it (meters, spectrum, scope lane), closes any listen stream on it, and — via
// sendTelemetryMask() — tells the daemon to drop it from the spectrum message, the widest frame
// on the shared push feed.
const inputEnabled = [];

function loadInputEnabled() {
  let saved = null;
  try { saved = JSON.parse(lsGet('input_enabled')); } catch (e) { /* not JSON */ }
  inputEnabled.length = NIN;
  for (let c = 0; c < NIN; c++) inputEnabled[c] = !Array.isArray(saved) || saved[c] !== false;
}

function saveInputEnabled() {
  lsSet('input_enabled', JSON.stringify(inputEnabled));
}

// The list of enabled input channels, in order — the lanes the scope shows and the windows the
// frozen view fetches.
const shownInputs = () =>
    inputEnabled.flatMap((on, i) => (on && inputAvailable(i) ? [i] : []));

// The Delay pickers (from-IN / to-IN) only offer enabled inputs: a disabled lane carries no
// captured audio to correlate against. Rebuild #xa/#xb from the enabled set, keeping each current
// pick where it still exists and otherwise defaulting a→first enabled, b→a different enabled input.
// If disabling an input would collapse the pair onto one channel, nudge b to a distinct input (a
// deliberately equal pair is left alone). Disable Measure when nothing is enabled.
function syncDelaySelects() {
  const xa = $('xa'), xb = $('xb');
  if (!xa || !xb) return;
  const shown = shownInputs().map(i => i + 1);   // 1-based, matching the option values
  const prevA = parseInt(xa.value, 10), prevB = parseInt(xb.value, 10);
  const opts = shown.length
    ? shown.map(v => `<option value="${v}">${inputLabel(v - 1)}</option>`).join('')
    : '<option value="">—</option>';
  xa.innerHTML = opts;
  xb.innerHTML = opts;
  if (shown.length) {
    const a = shown.includes(prevA) ? prevA : shown[0];
    let b = shown.includes(prevB) ? prevB : (shown.find(v => v !== a) || shown[0]);
    if (a === b && prevA !== prevB && shown.length > 1) b = shown.find(v => v !== a);
    xa.value = String(a);
    xb.value = String(b);
  }
  updateMeasureEnabled();
  syncPlaySelect();
}

// The Listen picker: the Delay pair (IN → IN) as L | R, then each enabled input on its own. Keeps
// the pick (remembered across reloads) while it is still offered.
function syncPlaySelect() {
  const sel = $('playsrc');
  if (!sel) return;
  const shown = shownInputs();
  const prev = sel.value || lsGet('play_src') || 'pair';
  setOptions(sel, (shown.length > 1 ? '<option value="pair">Delay pair, L | R</option>' : '') +
    shown.map(i => `<option value="${i}">${inputLabel(i)}</option>`).join(''));
  if ([...sel.options].some(o => o.value === prev)) sel.value = prev;
  updatePlayButton();
}

// Measure only works on a frozen snapshot with at least one input in view, so the button is disabled
// otherwise. The wrapper span carries the "why" as a title, because a disabled button swallows its
// own tooltip — pointer-events:none on the button lets the hover fall through to the wrapper.
function updateMeasureEnabled() {
  const btn = $('measure'), wrap = $('measurewrap');
  if (!btn) return;
  const frozen = srvFrozen();
  const haveInputs = shownInputs().length > 0;
  btn.disabled = !(frozen && haveInputs);
  const why = !frozen ? 'Press Analyze first — the delay is measured on the captured snapshot.'
            : !haveInputs ? 'Enable at least one input to measure a delay.'
            : '';
  if (wrap) wrap.title = why;
  btn.title = why ? '' : 'Cross-correlate the two selected inputs over the bracketed span (or the whole view when no cursors are set).';
}

function clearSpectrumCanvas(ch) {
  const cv = $('spec' + ch);
  if (!cv || !cv.width) return;
  cv.getContext('2d').clearRect(0, 0, cv.width, cv.height);
}

// Reflect one input's enabled state across the card: dim the body, freeze the readouts at a muted
// placeholder, blank the spectrum, disable the Listen buttons and drop any live listen stream.
function applyInputEnabled(ch) {
  const on = inputEnabled[ch];
  // By id: network cards are in a grid of their own and device inputs follow them in the ring, so
  // neither sits at position ch of #inputs.
  const card = $('card' + ch);
  if (card) card.classList.toggle('disabled', !on);
  const cb = $('en' + ch);
  if (cb) cb.checked = on;
  const lane = $('lane' + ch);   // the twin checkbox on the Scope tab, kept in step
  if (lane) lane.checked = on;
  for (const s of ['L', 'R']) { const b = $('listen' + s + ch); if (b) b.disabled = !on; }
  if (!on) {
    const li = listeners.get(ch);
    if (li) li.stop();
    const set = (id, v) => { const el = $(id + ch); if (el) el.textContent = v; };
    set('rmsv', `${pad('off', 6)} dBFS`);
    set('pkv', `pk ${pad('—', 6)}`);
    set('tone', `${pad('—', 7)} Hz`);
    set('thd', `THD+N ${pad('—', 6)}%`);
    const rms = $('rms' + ch), pk = $('pk' + ch);
    if (rms) rms.style.width = '0%';
    if (pk) pk.style.left = '0%';
    delete barState[ch];
    clearSpectrumCanvas(ch);
  }
  if (card) syncAllBox(card.parentElement);
  scopeDirty = true;
}

// One entry point for both checkbox sets (Inputs tab #en, scope #lane) and a section's "all" box:
// flip the state of one channel or a list of them, persist it, reflect it everywhere
// (applyInputEnabled ticks both twins), refetch the frozen scope without the dropped lanes, and
// tell the daemon — once, however many channels changed.
function setInputEnabled(chs, on) {
  [].concat(chs).forEach(ch => {
    inputEnabled[ch] = on;
    applyInputEnabled(ch);
  });
  saveInputEnabled();
  syncDelaySelects();
  invalidateWindows();
  sendTelemetryMask();
}

// Tell the daemon which inputs to keep in the spectrum message so the shared feed actually
// shrinks. Gated on the limits flag: a deployed daemon from before the endpoint existed omits
// it, and this page then degrades to a client-side-only disable rather than POSTing into a 404.
function sendTelemetryMask() {
  if (!(state && state.limits && state.limits.telemetry_mask)) return;
  post('/telemetry/inputs', {enabled: inputEnabled.slice()}).catch(() => { /* best effort */ });
}

// A section heading's box ticks or clears every box of its kind in the grid under it — an input
// section's enables, an output section's mutes — and reads half-ticked when they disagree. Its id
// is the grid's plus "all"; the boxes it stands for carry the class `secbox`, and a hidden card's
// (an unused network channel) are left out.
const sectionBoxes = grid => [...grid.querySelectorAll('.card:not([hidden]) input.secbox')];

function syncAllBox(grid) {
  const all = grid && $(grid.id + 'all');
  if (!all) return;
  const boxes = sectionBoxes(grid);
  const n = boxes.filter(b => b.checked).length;
  setAttr(all, 'checked', boxes.length > 0 && n === boxes.length);
  setAttr(all, 'indeterminate', n > 0 && n < boxes.length);
  setAttr(all, 'disabled', !boxes.length);
}

// Inputs flip in one go; anything else by firing each box's own change handler, so the section
// does exactly what ticking its boxes one by one would.
function wireAllBox(grid) {
  const all = $(grid.id + 'all');
  if (!all) return;
  all.onchange = e => {
    const on = e.target.checked;
    const boxes = sectionBoxes(grid).filter(b => b.checked !== on);
    if (boxes.length && boxes[0].id.startsWith('en')) {
      setInputEnabled(boxes.map(b => parseInt(b.id.slice(2), 10)), on);
    } else {
      boxes.forEach(b => { b.checked = on; b.dispatchEvent(new Event('change')); });
    }
    syncAllBox(grid);
  };
  syncAllBox(grid);
}

// Denoise is for a microphone on an input (an analog input or a USB card; a network input is
// digital and has neither). The hover text of its select says what each level does.
const DENOISE_HELP = 'For a microphone: takes steady noise (hiss, hum, fans, room tone) out of ' +
  'this input as the tester reads it: meters, scope, spectrum, listen, recordings and delay ' +
  'measurements. Soft 12 dB, Medium 20 dB, Hard 36 dB deep; speech loses about 1.5 to 3 dB, ' +
  'music under 1 dB. Anything steady counts as noise: a steady tone or the noise generator fades ' +
  'out within ~2 s, so read THD+N and tone with it off, and time with tick or music. An output ' +
  'routed from an analog input plays it live, with only the mains hum removed. Medium and Hard ' +
  'also weight steady noise out of delay measurements.';
const DENOISE_DIM = 'Denoise removes steady tones from this input: THD+N and tone mean nothing ' +
  'while it is on';

// THD+N and the tone readout dimmed while the input's Denoise is on. Run by the 5 s poll too, so
// it writes only what changed.
function applyDenoiseDim(ch, level) {
  const on = !!level && level !== 'off';
  for (const id of ['tone' + ch, 'thd' + ch]) {
    const el = $(id);
    if (!el) continue;
    if (el.classList.contains('denoised') !== on) el.classList.toggle('denoised', on);
    setAttr(el, 'title', on ? DENOISE_DIM : '');
  }
}

function buildInputs() {
  loadInputEnabled();
  // A daemon built before input gain existed sends no gain_db; render no slider rather than
  // a control wired to a 404.
  const hasGain = state.inputs.length && state.inputs[0].gain_db !== undefined;
  const hasMute = !!(state.limits && state.limits.input_mute);
  const hasDenoise = !!(state.limits && state.limits.input_denoise);
  const canForget = !!(state.limits && state.limits.net_forget);
  const hasHw = !!(state.limits && state.limits.hw_gain);

  // Rendered for every ring channel, then shown or hidden by applyNetAvailability(); an unused
  // network channel is present in the DOM but out of sight. Network channels render into their
  // own grid so they read as a separate class of input rather than as IN 7 and IN 8. A device's
  // inputs get a section of their own, titled after the device, so a card in it needs only its
  // channel ("L", "R", "3"); the full label stays the hover text.
  const srcs = (state.sources || []).filter(s => s.channels > 0 && s.present !== false);
  const srcOf = ch => srcs.find(s => ch >= s.first && ch < s.first + s.channels);
  const cardName = ch => {
    const s = srcOf(ch), pre = s ? esc(s.label) + ' ' : '';
    const full = inputLabel(ch);
    return pre && full.startsWith(pre) ? full.slice(pre.length) : full;
  };
  const card = i => `
    <div class="card" id="card${i.ch}"${inputAvailable(i.ch) ? '' : ' hidden'}>
      <div class="chan-head">
        <label class="en" title="Enable / disable this input"><input type="checkbox" class="secbox"
          id="en${i.ch}" ${inputEnabled[i.ch] ? 'checked' : ''}></label>
        <span class="chan-name">${cardName(i.ch)}${i.name && !i.net ? ' — ' + esc(i.name) : ''}</span>
        <span class="listen-grp">
          ${canForget && isNetInput(i.ch) ? `<button id="netrm${i.ch}" class="lbtn netrm"
            title="Nothing is sending on this channel: take it off the console"
            aria-label="Remove" hidden>✕</button>` : ''}
          <button id="listenL${i.ch}" class="lbtn">Listen L</button>
          <button id="listenR${i.ch}" class="lbtn">Listen R</button>
        </span>
      </div>
      ${i.net ? `<div class="net-who" id="netwho${i.ch}"></div>
      <div class="net-link small mono" id="netlink${i.ch}"></div>` : ''}
      <div class="meter"><div class="rms" id="rms${i.ch}"></div><div class="peak" id="pk${i.ch}"></div></div>
      <div class="readout">
        <span id="rmsv${i.ch}" class="mono">     — dBFS</span>
        <span id="pkv${i.ch}" class="mono rt">pk      —</span>
        <span id="tone${i.ch}" class="mono">      — Hz</span>
        <span id="thd${i.ch}" class="mono rt">THD+N      —%</span>
      </div>
      ${hasGain ? `${hasHw && srcOf(i.ch) ? `<label class="gainrow" title="${esc(DIGITAL_GAIN_HELP)}">Digital gain`
        : '<label>Gain'} <input type="range" id="igain${i.ch}"
             min="${i.gain_min_db !== undefined ? i.gain_min_db : gainMinDb}"
             max="${i.gain_max_db !== undefined ? i.gain_max_db : gainMaxDb}" step="0.5">
        <span id="igainv${i.ch}" class="mono val"></span>
        <span id="igainu${i.ch}"> dB</span></label>` : ''}
      ${hasMute ? `<label><input type="checkbox" id="imute${i.ch}"> Mute</label>` : ''}
      ${hasDenoise && !isNetInput(i.ch) ? `<label title="${DENOISE_HELP}">Denoise
        <select id="idn${i.ch}">
          <option value="off">Off</option>
          <option value="soft">Soft — 12 dB</option>
          <option value="medium">Medium — 20 dB</option>
          <option value="hard">Hard — 36 dB</option>
        </select></label>` : ''}
      <canvas class="mini" id="spec${i.ch}"></canvas>
    </div>`;

  $('inputs').innerHTML = state.inputs.filter(i => !isNetInput(i.ch) && !srcOf(i.ch)).map(card).join('');
  // No engine card (a VIM3L), or every column a device's: no empty "Inputs" heading.
  $('localsec').hidden = ![...$('inputs').children].some(c => !c.hidden);
  $('devinputs').innerHTML = srcs.map(s => `
    <div id="devsec${s.first}">
      <h2 title="${esc(s.id)}">${esc(s.label)} inputs
        <label class="allbox" title="Enable or disable every input of this device"><input
          type="checkbox" id="devin${s.first}all"> all</label>
        ${syncBox('devsync' + s.first, s)}${hasHw
          ? hwBox('devhw' + s.first, 'device gain') : ''}</h2>
      <div id="devin${s.first}" class="grid devins">
        ${state.inputs.filter(i => srcOf(i.ch) === s).map(card).join('')}
      </div>
    </div>`).join('');
  $('netinputs').innerHTML = state.inputs.filter(i => isNetInput(i.ch)).map(card).join('');
  syncNetSection();
  syncNetRemove();
  applyNetLinks(state.inputs.filter(i => i.net).map(i => i.net));

  state.inputs.forEach(i => {
    const c = i.ch;
    $('listenL' + c).onclick = () => toggleListen(c, 'l');
    $('listenR' + c).onclick = () => toggleListen(c, 'r');
    $('en' + c).onchange = e => setInputEnabled(c, e.target.checked);
    if ($('netrm' + c)) $('netrm' + c).onclick = () => forgetNetChannel(c - NET_BASE);
    applyInputEnabled(c);   // reflect the persisted state on this fresh card
    // By id, not by position: the network cards live in their own grid, so an index into
    // #inputs stopped meaning channel c the moment they moved out of it.
    const card_el = $('card' + c);
    const nm = card_el && card_el.querySelector('.chan-name');
    // The name ellipsises, so keep it readable on hover; a device's card says which device too.
    if (nm) nm.title = srcOf(c) && i.label ? i.label : nm.textContent;
    if (hasMute && $('imute' + c)) {
      $('imute' + c).checked = !!i.mute;
      $('imute' + c).onchange = e =>
        put(`/inputs/${c}`, {mute: e.target.checked}).catch(err => toast(err.message));
    }
    if ($('idn' + c)) {
      $('idn' + c).value = $('idn' + c).dataset.cur = i.denoise || 'off';
      applyDenoiseDim(c, i.denoise);
      // A refusal (409: too many denoised at once) puts the select back where it was.
      $('idn' + c).onchange = e => {
        const sel = e.target, prev = sel.dataset.cur || 'off', want = sel.value;
        put(`/inputs/${c}`, {denoise: want})
          .then(() => { sel.dataset.cur = want; applyDenoiseDim(c, want); })
          .catch(err => { toast(err.message); sel.value = prev; });
      };
    }
    if (!hasGain) return;
    setInputGainLabel(c, i.gain_db);
    $('igain' + c).value = i.gain_db;
    $('igain' + c).oninput = e => {
      const db = parseFloat(e.target.value);
      setInputGainLabel(c, db);
      put(`/inputs/${c}`, {gain_db: db}).catch(err => toast(err.message));
    };
    applyInputBypass(i);
  });
  wireAllBox($('inputs'));
  wireAllBox($('netinputs'));
  srcs.forEach(s => wireAllBox($('devin' + s.first)));
  srcs.forEach(s => wireSyncBox($('devsync' + s.first), '/sources/' + encodeURIComponent(s.id), r => {
    const i = (state.sources || []).findIndex(x => x.id === r.id);
    if (i >= 0) state.sources[i] = Object.assign({}, state.sources[i], r);
  }));
  if (hasHw) srcs.forEach(s => {
    const p = 'devhw' + s.first;
    wireHwGain(p, '/sources/' + encodeURIComponent(s.id),
      () => ((state.sources || []).find(x => x.id === s.id) || {}).hw_gain, HW_GAIN_HELP.capture,
      r => {
        const i = (state.sources || []).findIndex(x => x.id === r.id);
        if (i >= 0) state.sources[i] = Object.assign({}, state.sources[i], r);
        applyHwGain(p, r.hw_gain, HW_GAIN_HELP.capture);
      });
    applyHwGain(p, s.hw_gain, HW_GAIN_HELP.capture);
  });
}

// `mixer off` on the sender: the device plays that stream exactly as it arrived, so the gain and
// the mute are connected to nothing while it runs. Disable them and say why.
function applyInputBypass(i) {
  const on = !!i.bypass;
  const g = $('igain' + i.ch);
  const m = $('imute' + i.ch);
  const v = $('igainv' + i.ch);
  const why = 'This sender asked for its stream to be left alone (mixer off)';
  setAttr(g, 'disabled', on);
  setAttr(g, 'title', on ? why : '');
  setAttr(m, 'disabled', on);
  setAttr(m, 'title', on ? why : '');
  // The unit goes with the number: "bypass dB" is not a reading.
  setAttr($('igainu' + i.ch), 'hidden', on);
  if (!v) return;
  v.classList.toggle('bypassed', on);
  if (on) {
    v.classList.remove('active');  // not "boosted" either: that gain is not being applied
    setText(v, 'bypass');
    setAttr(v, 'title', why);
  } else {
    setAttr(v, 'title', '');
    setInputGainLabel(i.ch, i.gain_db);
  }
}

// +0.0 dB is the untouched signal; say "unity" so zero is not misread as muted. Attenuation is
// spelled out — a network channel can go below unity, and calling -30 dB "unity" would be a lie.
function setInputGainLabel(ch, db) {
  const el = $('igainv' + ch);
  if (!el) return;
  setText(el, db > 0 ? '+' + db.toFixed(1) : db < 0 ? db.toFixed(1) : 'unity');
  el.classList.toggle('active', db !== 0);
}

// The ping generator has one global variant (tick/bing/bong/buk) shared by every output routed to it.
// We surface those variants directly in each output's Source list — picking one both routes the
// output to the ping generator and sets that shared variant — so there is no separate control to
// hunt for. Value form: "ping:<variant>".
function pingVariant() {
  return (state.generators && state.generators.ping && state.generators.ping.variant) || 'tick';
}

function sourceValue(src) {
  if (!src || src.type === 'silence') return 'silence';
  if (src.type === 'input') return 'in' + src.index;
  if (src.index === 'ping') return 'ping:' + pingVariant();
  return 'gen' + src.index;
}

// Changing the shared variant re-labels every OTHER output already on a ping, so no dropdown lies
// about which sound it now emits. DOM-driven so it works even for outputs just routed this session.
function setPingVariant(variant) {
  if (state.generators && state.generators.ping) state.generators.ping.variant = variant;
  const val = 'ping:' + variant;
  // Every output's Source list, every sink's included: one generator, one variant.
  document.querySelectorAll('select.outsrc').forEach(el => {
    if (el.value.startsWith('ping:')) el.value = val;
  });
  return put('/generators/ping', {variant});
}

// An unused network channel is not offered as a source. It is still added back for an output
// already routed to it, so a saved routing keeps showing the truth instead of silently
// collapsing to the first option.
function optsFor(sel) {
  return ['<option value="silence">Silence</option>']
    .concat([...Array(NIN).keys()]
      .filter(i => inputAvailable(i) || sel === 'in' + i)
      .map(i => `<option value="in${i}">${inputLabel(i)}</option>`))
    .concat([
      '<option value="gensine">Sine</option>',
      '<option value="gennoise">Noise</option>',
      '<option value="ping:tick">Test: tick</option>',
      '<option value="ping:bing">Test: bing</option>',
      '<option value="ping:bong">Test: bong</option>',
      '<option value="ping:buk">Test: buk (60 Hz tick)</option>',
      '<option value="genmusic">Music</option>',
    ])
    .join('');
}

// One card per channel, for the engine card's DACs and every sink alike. `p` prefixes every element
// id so the sets never collide, and `path` is the REST collection the card talks to (/outputs or
// /sinks/<id>) — same body, same Identify, same clamps.
function buildOutputCards(el, outs, p, label, path) {
  el.innerHTML = outs.map(o => `
    <div class="card">
      <div class="chan-head">
        <span class="chan-name">${label(o.ch)}${o.name ? ' — ' + o.name : ''}</span>
        <button id="${p}id${o.ch}">Identify</button>
      </div>
      <label>Source <select id="${p}src${o.ch}" class="outsrc">${optsFor(sourceValue(o.source))}</select></label>
      <label>Gain <input type="range" id="${p}gain${o.ch}" min="-60" max="0" step="0.5">
        <span id="${p}gainv${o.ch}" class="mono val"></span> dB</label>
      <label><input type="checkbox" class="secbox" id="${p}mute${o.ch}"> Mute</label>
    </div>`).join('');

  // A change shows before the daemon has it. When the request fails (a flaky link), put the card
  // back to what the daemon holds now, not 5 s later, or it goes on showing a routing that never was.
  const failed = err => { toast(err.message); pollState(); };
  outs.forEach(o => {
    const c = o.ch;
    $(p + 'src' + c).value = sourceValue(o.source);
    $(p + 'gain' + c).value = o.gain_db;
    $(p + 'gainv' + c).textContent = o.gain_db.toFixed(1);
    $(p + 'mute' + c).checked = o.mute;

    $(p + 'src' + c).onchange = e => {
      const v = e.target.value;
      if (v.startsWith('ping:')) {
        // A ping sound: set the shared variant and route this output to the ping generator.
        setPingVariant(v.slice(5)).catch(failed);
        put(`${path}/${c}`, {source: {type: 'gen', index: 'ping'}}).catch(failed);
        return;
      }
      let source;
      if (v === 'silence') source = {type: 'silence'};
      else if (v.startsWith('in')) source = {type: 'input', index: parseInt(v.slice(2), 10)};
      else source = {type: 'gen', index: v.slice(3)};
      put(`${path}/${c}`, {source}).catch(failed);
    };
    $(p + 'gain' + c).oninput = e => {
      $(p + 'gainv' + c).textContent = parseFloat(e.target.value).toFixed(1);
      put(`${path}/${c}`, {gain_db: parseFloat(e.target.value)}).catch(failed);
    };
    $(p + 'mute' + c).onchange = e => {
      syncAllBox(el);
      put(`${path}/${c}`, {mute: e.target.checked}).catch(failed);
    };
    $(p + 'id' + c).onclick = () => post(`${path}/${c}/identify`).catch(failed);
  });
  wireAllBox(el);
}

function buildOutputs() {
  $('outsec').hidden = !state.outputs.length;   // a board without an engine card has none
  buildOutputCards($('outputs'), state.outputs, '', ch => `OUT ${ch + 1}`, '/outputs');
  buildSinks();
}

// ---------------------------------------------------------------- sinks
//
// Every playback device other than the engine card, as the daemon found it: HDMI (mono, stereo,
// 5.1 or 7.1), a Pi's 3.5 mm jack, a USB interface. Each plays at the same sample index as every
// other output, a fixed latency later, so the one thing worth watching here besides "is it playing"
// is that latency holding still. One set of code for all of them: `k` prefixes a sink's element
// ids, `path` is its REST collection. Devices come and go (a USB interface plugged in), so the
// sections are rebuilt whenever the set of sinks changes.
// The Bluetooth output's sink id: the one sink no scan finds (its speaker is picked on its tab).
const BT_SINK_ID = 'bluetooth';
const sinkKey = id => 'sk' + id.replace(/[^A-Za-z0-9]/g, '_');
let sinks = [];        // descriptors, in slot order
const sinkState = {};  // by key: the latest full status

function sinkDesc(h) {
  const k = sinkKey(h.id);
  return {id: h.id, k, path: '/sinks/' + encodeURIComponent(h.id), card: k + 'c',
          title: esc(h.label), hdmi: !!h.hdmi,
          note: h.id === BT_SINK_ID
            ? 'Engine to the Bluetooth stack, held constant. The codec and the radio add more, which ' +
              'the speaker reports and which is not constant — calibrate with a ping.'
            : h.hdmi
            ? 'Engine to HDMI driver, held constant. The TV or receiver adds its own, also constant — ' +
              'calibrate it once with a ping through an HDMI audio extractor.'
            : 'Engine to the device\'s driver, held constant. The device adds its own, also ' +
              'constant — calibrate it once with a ping looped from it into an input.'};
}

// An unplugged device (`present` false) keeps its sink and columns in the daemon but gets no section
// here: these keys change when one goes or comes back, which rebuilds the sections.
const presentOnly = list => (list || []).filter(h => h.present !== false);
const sinkIds = list => presentOnly(list).map(h => h.id).join('\n');
const sourceIds = list => presentOnly(list).map(h => `${h.id}@${h.first}`).join('\n');

// Takes a fresh /state's devices: builds the sections of sinks that appeared, and the cards and
// lanes of device inputs that did, and updates the rest in place.
function applyStructure(s2) {
  state.devices = s2.devices;
  const sourcesChanged = sourceIds(s2.sources) !== sourceIds(state.sources);
  state.sources = s2.sources;
  applyDeviceGone(s2.sources);
  if (sinkIds(s2.sinks) !== sinkIds(state.sinks)) {
    state.sinks = s2.sinks;
    buildSinks();
  } else {
    (s2.sinks || []).forEach(h => {
      const sink = sinks.find(k => k.id === h.id);
      if (sink) applySink(sink, h);
    });
  }
  if (applyInputMeta(s2.inputs) || sourcesChanged) {
    state.inputs = s2.inputs;
    buildInputs();
    buildLanes();
    refreshOutputSourceOptions();
    scopeDirty = true;
  }
  syncSourceHwGains();
}

// A device's sync delay box: latency it adds that its driver does not report, in ms, on top of
// what the board ships for it. The daemon feeds a sink that much earlier and places a capture
// device's audio that much earlier, so every output and input lines up with the Octo.
const SYNC_HELP = 'Additional sync delay: latency this device adds that its driver does not ' +
  'report, in ms (positive = it plays or captures later). Measure it once with a ping looped ' +
  'through the device; Save as boot defaults keeps it.';
const syncTitle = h => SYNC_HELP + (h && h.builtin_delay_ms
  ? ` Built in for this device: ${h.builtin_delay_ms} ms, added to this.` : '');
const syncBox = (id, h) => `<label class="allbox syncbox" title="${esc(syncTitle(h))}">sync delay
  <input type="number" id="${id}" step="0.1" min="-1000" max="1000"
    value="${h && h.sync_delay_ms ? h.sync_delay_ms : 0}"> ms</label>`;
// Wires a sync delay box to PUT `path`; `done` gets the reply. A refusal puts the box back.
function wireSyncBox(el, path, done) {
  if (!el) return;
  el.onchange = () => {
    const v = parseFloat(el.value);
    if (!isFinite(v)) { el.value = el.defaultValue; return; }
    put(path, {sync_delay_ms: v})
      .then(r => { el.defaultValue = String(r.sync_delay_ms); done(r); })
      .catch(err => { toast(err.message); el.value = el.defaultValue; });
  };
}

// A device's own volume (hw_gain): the ALSA control on its card that sets how loud it captures or
// plays, picked from the card's controls (each driver names them its own way), and its level. In
// the device's section heading, next to the sync delay. Names come from the driver: escaped in
// markup, set as properties elsewhere.
const HW_GAIN_HELP = {
  capture: c => `The device's own gain: ALSA control '${c}', ahead of its ADC. Raise this, not ` +
    `Digital gain, to lift a quiet microphone above the device's own noise: Digital gain scales ` +
    `what the ADC captured, noise included. Set again whenever the device is plugged in; Save as ` +
    `boot defaults keeps it. alsamixer moves it too.`,
  playback: c => `The device's own volume: ALSA control '${c}', after every channel's Gain, at ` +
    `most 0 dB. Set again whenever the device is plugged in; Save as boot defaults keeps it.`,
};
const HW_PICK_HELP = "Which of the card's ALSA controls is this device's own level (each " +
  'driver names them its own way); none leaves the device alone.';
const DIGITAL_GAIN_HELP = "The tester's gain on this input, applied to what the device captured " +
  '(its noise too). Raise the device gain in the heading first, where the device has one.';
const hwBox = (p, what) => `<span class="allbox hwbox" id="${p}wrap" hidden>${what}
  <select id="${p}ctl"></select>
  <input type="range" id="${p}" hidden>
  <span id="${p}v" class="mono val" hidden></span><span id="${p}u" hidden></span>
  <span id="${p}mute" class="pill warn" hidden
    title="Switched off in ALSA (alsamixer?): moving the slider switches it back on">muted</span>
  </span>`;
const hwGainText = (g, v) =>
  g && g.unit === '%' ? String(Math.round(v)) : (v > 0 ? '+' : '') + v.toFixed(1);
const hwBusy = {}, hwHeld = {};   // by prefix: a PUT in flight; a pointer holding the slider
for (const ev of ['pointerup', 'pointercancel'])
  addEventListener(ev, () => { for (const k in hwHeld) hwHeld[k] = false; }, true);
function applyHwGain(p, g, help) {
  const wrap = $(p + 'wrap'), el = $(p), sel = $(p + 'ctl');
  if (!wrap || !el || !sel) return;
  // No card of its own (Bluetooth, a plugin), or a card with no volume this way: nothing to pick.
  const show = !!(g && g.controls && g.controls.length);
  setAttr(wrap, 'hidden', !show);
  if (!show) return;
  if (document.activeElement !== sel) {
    setOptions(sel, '<option value="">none</option>' +
      g.controls.map(c => `<option value="${esc(c)}">${esc(c)}</option>`).join(''));
    setAttr(sel, 'value', g.control || '');
  }
  const on = g.control != null;
  setAttr(sel, 'title', on ? help(g.control) : (g.why ? g.why + '. ' : '') + HW_PICK_HELP);
  for (const id of ['', 'v', 'u']) setAttr($(p + id), 'hidden', !on);
  setAttr($(p + 'mute'), 'hidden', !on || !g.muted);
  if (!on) return;
  setAttr(el, 'title', help(g.control));
  const step = g.unit === '%' ? 1 : 0.5;
  // A range's values are min + k*step: from bcm2835's -102.38, 0 dB would be out of reach.
  setAttr(el, 'step', String(step));
  setAttr(el, 'min', String(Math.floor(g.min / step) * step));
  setAttr(el, 'max', String(Math.ceil(g.max / step) * step));
  if (!hwBusy[p] && !hwHeld[p]) {
    setAttr(el, 'value', String(g.value));
    setText($(p + 'v'), hwGainText(g, g.value));
  }
  setText($(p + 'u'), g.unit === '%' ? '%' : ' dB');
}
// The picker applies at once; the slider keeps one PUT in flight, the latest value winning.
// gainOf() looks the device up afresh each time.
function wireHwGain(p, path, gainOf, help, done) {
  const el = $(p), sel = $(p + 'ctl');
  if (!el || !sel) return;
  // Focus stays on the picker, so arrow keys go on stepping through it; a refusal puts the
  // control in use back (applyHwGain leaves a focused picker alone).
  sel.onchange = () => put(path, {hw_control: sel.value || null})
    .then(done)
    .catch(err => {
      toast(err.message);
      const g = gainOf();
      if (g) setAttr(sel, 'value', g.control || '');
      applyHwGain(p, g, help);
    });
  let next = null;
  const send = v => {
    hwBusy[p] = true;
    put(path, {hw_gain: v})
      // Only the last reply is shown: the label does not flicker back mid-drag.
      .then(r => { if (next === null) { hwBusy[p] = false; done(r); } })
      .catch(err => { toast(err.message); pollState(); })
      .finally(() => {
        hwBusy[p] = false;
        if (next !== null) { const n = next; next = null; send(n); }
      });
  };
  el.onpointerdown = () => { hwHeld[p] = true; };
  el.oninput = () => {
    const v = parseFloat(el.value);
    setText($(p + 'v'), hwGainText(gainOf(), v));
    if (hwBusy[p]) next = v; else send(v);
  };
  el.onchange = () => { hwHeld[p] = false; if (!hwBusy[p]) applyHwGain(p, gainOf(), help); };
}
function syncSourceHwGains() {
  presentOnly(state.sources).forEach(s =>
    applyHwGain('devhw' + s.first, s.hw_gain, HW_GAIN_HELP.capture));
}

function buildSinks() {
  const list = presentOnly(state.sinks);
  const hasHw = !!(state.limits && state.limits.hw_gain);
  sinks = list.map(sinkDesc);
  $('sinks').innerHTML = sinks.map(k => `
    <div id="${k.k}sec">
      <h2 title="${esc(k.id)}">${k.title} outputs
        <label class="allbox" title="Mute or unmute every channel of this output"><input
          type="checkbox" id="${k.k}outsall"> mute all</label>
        ${syncBox(k.k + 'sync', list.find(h => h.id === k.id))}${hasHw
          ? hwBox(k.k + 'hw', 'device volume') : ''}</h2>
      <div class="socbar">
        <label class="socon"><input type="checkbox" id="${k.k}on"> On</label>
        <span id="${k.k}state" class="pill">off</span>
        <label>Rate <select id="${k.k}rate"></select></label>
        <label id="${k.k}laywrap" hidden>Channels <select id="${k.k}layout"></select></label>
      </div>
      <div id="${k.k}detail" class="socdetail muted small mono"></div>
      <div id="${k.k}outs" class="grid sinkouts"></div>
    </div>`).join('');
  sinks.forEach((k, i) => {
    sinkState[k.k] = list[i];
    buildSink(k);
  });
  // A board without an engine card (the VIM3L) and nothing plugged in: say so, rather than leave
  // the Outputs tab blank as if it had failed to load.
  $('nooutputs').hidden = !!(state.outputs.length || sinks.length);
}

// Channels are named by speaker on HDMI, by number elsewhere. The daemon says which each routed
// channel is (`position`).
const SPEAKERS = {
  M: 'mono', L: 'left', R: 'right', C: 'centre', LFE: 'subwoofer',
  Ls: 'surround left', Rs: 'surround right', Lb: 'back left', Rb: 'back right',
};
const LAYOUT_LABELS = {mono: 'Mono', stereo: 'Stereo (2.0)', '5.1': '5.1', '7.1': '7.1'};
const layoutLabel = l => LAYOUT_LABELS[l] || l.replace(/^(\d+)ch$/, '$1 channels');
// HDMI carries more than two channels only up to 48 kHz; the daemon refuses the rest.
const SURROUND_MAX_RATE = 48000;
const isSurround = layout => layout === '5.1' || layout === '7.1';
const rateLabel = r => (r % 1000 ? (r / 1000).toFixed(1) : String(r / 1000)) + ' kHz';
function buildSinkCards(sink, h) {
  const label = ch => {
    const o = h.outputs.find(x => x.ch === ch);
    const p = o && o.position ? o.position : String(ch + 1);
    if (p === 'M') return 'Mono';
    return SPEAKERS[p] ? `${p} <span class="muted small">${SPEAKERS[p]}</span>` : `Channel ${p}`;
  };
  buildOutputCards($(sink.k + 'outs'), h.outputs, sink.card, label, sink.path);
}

function buildSink(sink) {
  const h = sinkState[sink.k];
  const el = id => $(sink.k + id);
  buildSinkCards(sink, h);
  el('on').checked = !!h.enabled;
  el('on').onchange = e => put(sink.path, {enabled: e.target.checked})
    .then(r => applySink(sink, r))
    .catch(err => { toast(err.message); e.target.checked = !e.target.checked; });

  // Each picker applies as soon as it changes: the sink restarts on its own, the engine never does.
  // A refusal puts the picker back to what is actually in force.
  const apply = body => put(sink.path, body)
    .then(r => applySink(sink, r))
    .catch(err => { toast(err.message); syncSinkPickers(sink, sinkState[sink.k]); });
  el('rate').onchange = e => apply({sample_rate: parseInt(e.target.value, 10)});
  wireSyncBox(el('sync'), sink.path, r => applySink(sink, r));
  wireHwGain(sink.k + 'hw', sink.path, () => (sinkState[sink.k] || {}).hw_gain,
    HW_GAIN_HELP.playback, r => applySink(sink, r));
  applyHwGain(sink.k + 'hw', h.hw_gain, HW_GAIN_HELP.playback);
  el('layout').onchange = e => {
    const body = {layout: e.target.value};
    // Surround above 48 kHz is refused, so bring the rate down with it in the same request.
    if (sink.hdmi && isSurround(body.layout) && sinkState[sink.k].sample_rate > SURROUND_MAX_RATE) {
      body.sample_rate = SURROUND_MAX_RATE;
      toast(`${body.layout} plays at up to 48 kHz: rate set to 48 kHz`);
    }
    apply(body);
  };
  syncSinkPickers(sink, h);
  renderSink(sink, h);
}

// Fills the rate and layout pickers from a full status, leaving alone one the operator has open.
function syncSinkPickers(sink, h) {
  if (!h) return;
  const el = id => $(sink.k + id);
  const idle = x => document.activeElement !== x;

  const rate = el('rate');
  if (idle(rate)) {
    const rates = h.rates && h.rates.length ? h.rates : [44100, 48000, 96000];
    const cap = sink.hdmi && isSurround(h.layout) ? SURROUND_MAX_RATE : Infinity;
    setOptions(rate, rates.map(r =>
      `<option value="${r}"${r > cap ? ' disabled' : ''}>${rateLabel(r)}</option>`).join(''));
    setAttr(rate, 'value', String(h.sample_rate));
  }

  // A device with one layout has nothing to choose.
  const layouts = h.layouts || [];
  setAttr(el('laywrap'), 'hidden', layouts.length < 2);
  const lay = el('layout');
  if (idle(lay)) {
    setOptions(lay, layouts.map(l => `<option value="${l}">${layoutLabel(l)}</option>`).join(''));
    if (h.layout) setAttr(lay, 'value', h.layout);
  }
}

// Takes a full status with its outputs (PUT or GET on the sink, /api/state). The cards are rebuilt
// only when the layout changed — possibly from another browser or a script — so a routing the
// operator is in the middle of changing is not snapped back every five seconds.
function applySink(sink, h) {
  if (!h || !Array.isArray(h.outputs)) return;
  const was = sinkState[sink.k];
  const had = was ? was.layout : undefined;
  const hadN = was && was.outputs ? was.outputs.length : -1;
  sinkState[sink.k] = h;
  const sync = $(sink.k + 'sync');
  if (sync && document.activeElement !== sync && h.sync_delay_ms !== undefined) {
    sync.value = sync.defaultValue = String(h.sync_delay_ms);
    sync.parentNode.title = syncTitle(h);
  }
  applyHwGain(sink.k + 'hw', h.hw_gain, HW_GAIN_HELP.playback);
  if (h.layout !== had || h.outputs.length !== hadN) buildSinkCards(sink, h);
  else syncSinkCards(sink, h);
  syncSinkPickers(sink, h);
  renderSink(sink, h);
}

// Routing and mutes can change behind the console's back — a Bluetooth speaker's buttons do just
// that — so the cards follow the status, except a control the operator is holding.
function syncSinkCards(sink, h) {
  const idle = x => x && document.activeElement !== x;
  h.outputs.forEach(o => {
    const src = $(sink.card + 'src' + o.ch), mute = $(sink.card + 'mute' + o.ch);
    if (idle(src)) setAttr(src, 'value', sourceValue(o.source));
    if (idle(mute)) setAttr(mute, 'checked', !!o.mute);
  });
  syncAllBox($(sink.k + 'outs'));
}

// Which device a sink is playing to, where that is not obvious: the Bluetooth output names its
// speaker. The 1 Hz frame does not carry the name, so it falls back on the last full status.
function sinkTarget(sink, h) {
  if (sink.id !== BT_SINK_ID) return '';
  const full = sinkState[sink.k] || {};
  const name = h.name || full.name || h.address || full.address;
  if (!name) return '';
  const dly = h.device_delay_ms !== undefined ? h.device_delay_ms : full.device_delay_ms;
  return `→ ${name}` + (dly != null ? ` (+${dly.toFixed(0)} ms reported)` : '') + ' · ';
}

// Takes either the full status (the sink's GET, /api/state) or the compact one in the 1 Hz system
// frame; everything it reads is in both.
function renderSink(sink, h) {
  const pill = $(sink.k + 'state'), detail = $(sink.k + 'detail'), on = $(sink.k + 'on');
  if (!h || !pill) return;
  if (document.activeElement !== on) setAttr(on, 'checked', !!h.enabled);
  if (!h.enabled) {
    setText(pill, h.present === false ? 'unplugged' : 'off');
    setClass(pill, 'pill');
    setText(detail, '');
  } else if (h.playing) {
    setText(pill, 'playing');
    setClass(pill, 'pill ' + (h.xruns || h.resyncs ? 'warn' : 'good'));
    const t = Math.round(h.trim_ppm);   // and never "-0"
    const trim = t > 0 ? '+' + t : t < 0 ? String(t) : '0';
    setText(detail, sinkTarget(sink, h) +
      `latency ${h.latency_ms.toFixed(1)} ms · clock trim ${trim} ppm` +
      ` · xruns ${h.xruns} · resyncs ${h.resyncs}`);
    setAttr(detail, 'title', sink.note);
  } else {
    setText(pill, h.present === false ? 'unplugged' : h.error ? 'no device' : 'starting');
    setClass(pill, 'pill ' + (h.error || h.present === false ? 'bad' : 'warn'));
    setText(detail, h.error || '');
  }
}

// A live bar spectrum-analyser per input. The daemon pushes 240 log-spaced dB bins at 5 Hz; we fold
// them into SPEC_BARS bars and animate at 60 fps (spectraTick) so the display glides instead of
// stepping five times a second. State is kept per channel so a tab switch or a resize can repaint
// from the current bar heights — that is when the canvas has just been handed a new backing store —
// without waiting for the next message.
const barState = {};        // ch -> {targ, cur, peak: Float32Array(SPEC_BARS)}
const SPEC_BARS = 40;       // 240 bins / 40 = 6 bins per bar (divides evenly)
const BAR_RISE = 0.35;      // fast attack when the level climbs
const BAR_FALL = 0.12;      // gentler release when it drops
const PEAK_FALL = 0.006;    // the peak-hold cap sinks this fraction of full scale per frame

// Each whole bar is one flat colour chosen by its height, sweeping smoothly green -> yellow ->
// orange -> red as it climbs — a continuous level cue with no visible steps. v is normalised height
// (0..1 over -100..0 dBFS); we interpolate the HSL hue linearly from 150 deg (green) down to 0 deg
// (red), so the colour tracks height gradiently.
const barColor = v => `hsl(${(1 - Math.max(0, Math.min(1, v))) * 150}, 65%, 52%)`;

// Fold one 240-bin spectrum message into SPEC_BARS bar targets. Max within each group, so a lone
// tone still lights its whole bar; same dB->height mapping the old trace used (-100..0 dBFS -> 0..1).
function ingestSpectrum(ch, bins) {
  if (!bins || bins.length < 2) return;
  let st = barState[ch];
  if (!st) st = barState[ch] = {
    targ: new Float32Array(SPEC_BARS), cur: new Float32Array(SPEC_BARS),
    peak: new Float32Array(SPEC_BARS),
  };
  const per = bins.length / SPEC_BARS;
  for (let i = 0; i < SPEC_BARS; i++) {
    const k0 = Math.floor(i * per), k1 = Math.min(bins.length, Math.floor((i + 1) * per));
    let m = -Infinity;
    for (let k = k0; k < k1; k++) if (bins[k] > m) m = bins[k];
    st.targ[i] = Math.max(0, Math.min(1, (m + 100) / 100));
  }
}

// One frame of easing: heights chase their targets (fast up, slow down), peak caps settle downward.
function advanceSpectrumBars(st) {
  for (let i = 0; i < SPEC_BARS; i++) {
    const t = st.targ[i], c = st.cur[i];
    st.cur[i] = c + (t - c) * (t > c ? BAR_RISE : BAR_FALL);
    st.peak[i] = st.cur[i] > st.peak[i] ? st.cur[i] : Math.max(st.cur[i], st.peak[i] - PEAK_FALL);
  }
}

function drawSpectrumBars(ch) {
  const st = barState[ch];
  const cv = $('spec' + ch);
  if (!cv || !st) return;
  const w = cv.clientWidth, h = cv.clientHeight;
  // Zero while the Inputs tab is hidden. Sizing the canvas to it would blank the display and nothing
  // would repaint it, because the next message would find the width unchanged.
  if (!w || !h) return;
  if (cv.width !== w) cv.width = w;
  if (cv.height !== h) cv.height = h;
  const g = cv.getContext('2d');
  g.clearRect(0, 0, w, h);

  const bw = w / SPEC_BARS, bwFill = Math.max(1, bw - 1);
  for (let i = 0; i < SPEC_BARS; i++) {
    const v = st.cur[i], bh = v * h;
    if (bh > 0.5) { g.fillStyle = barColor(v); g.fillRect(i * bw + 0.5, h - bh, bwFill, bh); }
  }
  // Peak-hold caps: a thin bright tick riding above each bar.
  g.fillStyle = 'rgba(230,233,239,0.75)';
  for (let i = 0; i < SPEC_BARS; i++) {
    if (st.peak[i] > 0.01) g.fillRect(i * bw + 0.5, h - st.peak[i] * h - 1, bwFill, 2);
  }
}

// Force an immediate repaint of every live bar display from its current heights — used after a tab
// switch or resize, so the view is not blank for the frame before spectraTick next runs.
function redrawSpectra() {
  for (const key of Object.keys(barState)) {
    const ch = Number(key);
    if (inputEnabled[ch]) drawSpectrumBars(ch);
  }
}

// Inputs render loop, twin of scopeTick: while the Inputs tab is showing, ease every input's bars
// toward the latest spectrum targets and repaint. Gated on the tab so it idles elsewhere; targets
// keep updating in the background via ingestSpectrum, so a return to the tab catches up smoothly.
function spectraTick() {
  if (tabActive('in')) {
    for (const key of Object.keys(barState)) {
      const ch = Number(key);
      if (!inputEnabled[ch]) continue;
      advanceSpectrumBars(barState[ch]);
      drawSpectrumBars(ch);
    }
  }
  requestAnimationFrame(spectraTick);
}

// ---------------------------------------------------------------- generators

function bindGenerators() {
  const g = state.generators;
  const report = e => toast(e.message);
  $('sinefreq').value = g.sine.freq_hz;
  $('sinelevel').value = g.sine.level_db;
  $('sinelevelv').textContent = g.sine.level_db.toFixed(1);
  $('noisemode').value = g.noise.mode;
  $('noiselevel').value = g.noise.level_db;
  $('noiselevelv').textContent = g.noise.level_db.toFixed(1);
  $('pinginterval').value = g.ping.interval_s;
  $('pinglevel').value = g.ping.level_db;
  $('pinglevelv').textContent = g.ping.level_db.toFixed(1);
  // An older daemon has no music generator; leave the card inert rather than throw.
  const music = g.music || {level_db: -20};
  $('musiclevel').value = music.level_db;
  $('musiclevelv').textContent = music.level_db.toFixed(1);

  $('sinefreq').onchange = e => put('/generators/sine', {freq_hz: parseFloat(e.target.value)}).catch(report);
  $('sinelevel').oninput = e => {
    $('sinelevelv').textContent = parseFloat(e.target.value).toFixed(1);
    put('/generators/sine', {level_db: parseFloat(e.target.value)}).catch(report);
  };
  $('noisemode').onchange = e => put('/generators/noise', {mode: e.target.value}).catch(report);
  $('noiselevel').oninput = e => {
    $('noiselevelv').textContent = parseFloat(e.target.value).toFixed(1);
    put('/generators/noise', {level_db: parseFloat(e.target.value)}).catch(report);
  };
  $('pinginterval').onchange = e => put('/generators/ping', {interval_s: parseFloat(e.target.value)}).catch(report);
  $('pinglevel').oninput = e => {
    $('pinglevelv').textContent = parseFloat(e.target.value).toFixed(1);
    put('/generators/ping', {level_db: parseFloat(e.target.value)}).catch(report);
  };
  $('musiclevel').oninput = e => {
    $('musiclevelv').textContent = parseFloat(e.target.value).toFixed(1);
    put('/generators/music', {level_db: parseFloat(e.target.value)}).catch(report);
  };
  // The 1 s ping poll is started (and stopped) with the live feed, not here.
}

// Every ping the page has seen, chronological. /api/pings/recent holds only the last 64 (32 s at the
// 0.5 s minimum interval), so taking each poll as the whole list made a snapshot frozen for a while
// lose its oldest markers: still painted, until the next redraw (a wave/spec toggle, a pan) dropped
// them. Polls are merged in instead, and only pings older than the ring and the snapshot are let go.
const PING_KEEP_S = 100;   // past any ring (87 s at most)
let pings = [];
function mergePings(list) {
  if (!list.length) return false;
  // The sample counter went backwards: the daemon restarted and the old pings name another timeline.
  if (pings.length && list[list.length - 1].sample < pings[pings.length - 1].sample) pings = [];
  const newest = pings.length ? pings[pings.length - 1].sample : -1;
  const had = pings.length;
  for (const p of list) if (p.sample > newest) pings.push(p);
  let keepFrom = pings[pings.length - 1].sample - PING_KEEP_S * rate;
  if (srvFrozen()) keepFrom = Math.min(keepFrom, state.capture.valid_start);
  const drop = pings.findIndex(p => p.sample >= keepFrom);
  if (drop > 0) pings.splice(0, drop);
  return pings.length !== had || drop > 0;
}

function refreshPings() {
  if (!tabActive('config') && !tabActive('scope')) return;
  api('/pings/recent').then(list => {
    if (mergePings(list)) scopeDirty = true;
    const el = $('pinglog');
    if (!el) return;
    el.innerHTML = list.slice(-8).reverse()
      .map(p => `${p.variant} @ ${p.sample} (${(p.sample / rate).toFixed(3)} s)`).join('<br>')
      || '<span class="muted">none yet</span>';
    // The in-range pings may only have loaded after the freeze (the list arrives on a 1 s poll);
    // measure any the snapshot now covers.
    if (pingDelaysActive()) scheduleMeasurePings();
  }).catch(() => {});
}

// Shows or hides the network channels to match what the daemon reports. Cards are built once and
// toggled rather than re-rendered: rebuilding would tear down the listen buttons and the spectrum
// canvases of every input on the page each time a sender came or went.
function applyNetAvailability(active, connected) {
  if (Array.isArray(connected)) {
    connected.forEach((on, i) => { netConnected[i] = !!on; });
    syncNetRemove();
  }
  if (!Array.isArray(active)) return;
  let changed = false;
  for (let i = 0; i < active.length; i++) {
    if (netAvailable[i] !== !!active[i]) { netAvailable[i] = !!active[i]; changed = true; }
  }
  if (changed) showNetChannels();
}

function showNetChannels() {
  for (let c = NIN_LOCAL; c < NIN; c++) {
    const el = $('card' + c);
    if (el) el.hidden = !inputAvailable(c);
    const lane = $('lanewrap' + c);
    if (lane) lane.hidden = !inputAvailable(c);
  }
  syncAllBox($('netinputs'));
  syncNetSection();
  syncDelaySelects();          // the xcorr pair pickers follow shownInputs()
  refreshOutputSourceOptions();  // a routable NET source appears or goes
  scopeDirty = true;
}

// A network input is a digital link, so its card can say what an analog input's cannot: who is
// on it, whether audio is arriving, and what the sender declared. One entry per network channel,
// from /api/state and then the 1 Hz system frame. The name has a line of its own, under the head:
// "notif · stream1955music-501e2d9edc08 (1/2)" never fitted next to the Listen buttons.
function applyNetLinks(links) {
  if (!Array.isArray(links)) return;
  links.forEach((l, i) => {
    const who = $('netwho' + (NET_BASE + i)), link = $('netlink' + (NET_BASE + i));
    if (!who || !link) return;
    setText(who, l.name || '—');
    setAttr(who, 'title', l.name || '');
    const what = [];
    if (l.state === 'streaming' || l.state === 'connected') {
      if (l.transport === 'bluetooth') what.push('Bluetooth');
      if (l.rate) what.push(`${+(l.rate / 1000).toFixed(2)} kHz`);
      if (l.format) what.push(l.format);
      if (l.encoding && l.encoding !== 'pcm') what.push(l.encoding);
    }
    const state = l.state || 'unused';
    setText(link, [state, ...what].join(' · '));
    setClass(link, 'net-link small mono ' + state);
    setAttr(link, 'title', state === 'streaming' ? 'Audio is arriving'
      : state === 'connected' ? 'The sender has the link open and is sending no audio'
      : state === 'disconnected' ? 'No sender — the channel remembers who used it last' : '');
  });
}

// Which network channels have a sender on them right now, from the 1 Hz system frame. Only a
// channel without one can be removed.
const netConnected = [];

function syncNetRemove() {
  for (let i = 0; i < NIN - NET_BASE; i++) {
    const b = $('netrm' + (NET_BASE + i));
    if (b) setAttr(b, 'hidden', netConnected[i] !== false);
  }
}

// Takes a network channel nobody is sending on off the console: the daemon forgets it was ever
// used, and its card, lane and source entries go until a sender uses it again. Its routing stays.
function forgetNetChannel(i) {
  api(`/net/channels/${i}`, {method: 'DELETE'}).then(() => {
    netAvailable[i] = false;
    showNetChannels();
    if (tabActive('net')) refreshNet();
  }).catch(err => toast(err.message));
}

// Re-offers the source lists without rebuilding the output cards. buildOutputs() would redraw
// them from state.outputs, which is only fetched at boot, so any routing the operator has changed
// since would visibly snap back to its old value while the daemon kept the new one.
function refreshOutputSourceOptions() {
  document.querySelectorAll('select.outsrc').forEach(sel => {
    const cur = sel.value;
    sel.innerHTML = optsFor(cur);
    sel.value = cur;
  });
}

// The heading and its explanation belong to the cards under it: with no sender there is nothing
// for them to introduce, and the Inputs tab should read exactly as it did before this existed.
function syncNetSection() {
  const sec = $('netsec');
  if (!sec) return;
  let any = false;
  for (let c = 0; c < NIN; c++) if (isNetInput(c) && inputAvailable(c)) any = true;
  sec.hidden = !any;
}

// ---------------------------------------------------------------- network inputs

let netState = null;
// Once the user types in the box, the 5 s poll stops overwriting the message under them.
let netPollOwnsMsg = true;

function buildNet() {
  // Feature-detect, the same way initBufLen does: an older daemon has no /api/net at all, and a
  // control wired to a 404 is worse than no control.
  const have = !!(state.limits && state.limits.net);
  $('netna').hidden = have;
  ['neten', 'netdelay', 'netport'].forEach(id => { $(id).closest('label').hidden = !have; });
  // Shown once /api/net has said it knows the setting (refreshNet).
  $('netforget').closest('label').hidden = true;
  if (!have) return;

  $('netdelay').min = state.limits.net_delay_min_ms;
  $('netdelay').max = state.limits.net_delay_max_ms;

  // The count is fixed when the daemon starts (an older one has no say in it at all): a new one is
  // saved for the next start, which the button brings about.
  const haveCount = state.limits.net_inputs_max !== undefined;
  $('netcount').closest('.field').hidden = !haveCount;
  if (haveCount) {
    $('netcount').min = state.limits.net_inputs_min;
    $('netcount').max = state.limits.net_inputs_max;
    $('netcount').onchange = () => {
      put('/net', {inputs: parseInt($('netcount').value, 10)}).then(r => {
        netState = Object.assign(netState || {}, r);
        renderNetCount(r.error);
      }).catch(e => { renderNetCount(e.message); });
    };
    $('netrestart').onclick = restartForNetCount;
  }

  const push = () => {
    put('/net', {
      enabled: $('neten').checked,
      delay_ms: parseInt($('netdelay').value, 10),
      port: parseInt($('netport').value, 10),
    }).then(r => {
      netState = Object.assign(netState || {}, r);
      // A bind that failed still returns 200 with the reason in `error`; say so rather than
      // leaving the checkbox looking as though it took.
      $('netmsg').textContent = r.error || '';
      renderNetSnippet();
    }).catch(e => { $('netmsg').textContent = e.message; });
  };
  $('neten').onchange = push;
  $('netdelay').onchange = push;
  $('netport').onchange = push;
  $('netforget').onchange = () => {
    const v = parseInt($('netforget').value, 10);
    if (!(v >= 0)) return;
    put('/net', {forget_after_min: v}).then(r => {
      netState = Object.assign(netState || {}, r);
      $('netforget').value = r.forget_after_min;
    }).catch(e => { $('netmsg').textContent = e.message; });
  };

  refreshNet();
}

// Says whether the count in the box is the one running, and offers the restart that applies it.
function renderNetCount(err) {
  if (!netState || netState.inputs_configured === undefined) return;
  const running = netState.inputs, next = netState.inputs_configured;
  if (document.activeElement !== $('netcount')) $('netcount').value = next;
  const pending = running !== next;
  $('netrestart').hidden = !pending || !state.limits.restart;
  $('netcountmsg').textContent = err ? err
    : !pending ? `${running} running`
    : state.limits.restart ? `${running} running, ${next} after a restart`
    : `${running} running, ${next} once the daemon is restarted`;
}

// The page is built for the daemon's channel count, so once the restarted one answers with the
// new count it is loaded afresh.
function restartForNetCount() {
  const want = netState && netState.inputs_configured;
  if (!confirm(`Restart the tester's software to have ${want} network inputs? Audio stops for a few seconds and every sender reconnects.`)) return;
  post('/system/restart').then(() => {
    $('netrestart').disabled = true;
    $('netcountmsg').textContent = 'restarting…';
    const t0 = Date.now();
    const poll = () => api('/state').then(s => {
      if (s.limits && s.limits.net_inputs === want) location.reload();
      else throw new Error('not yet');
    }).catch(() => {
      if (Date.now() - t0 < 60000) setTimeout(poll, 1000);
      else { $('netrestart').disabled = false; $('netcountmsg').textContent = 'the daemon did not come back with the new count'; }
    });
    setTimeout(poll, 1500);
  }).catch(e => { $('netcountmsg').textContent = e.message; });
}

function renderNetSnippet() {
  const host = location.hostname || 'soundtester.local';
  const port = netState && netState.port ? netState.port : 4010;
  const extra = port === 4010 ? '' : `,PORT=${port}`;
  $('netsnippet').textContent =
    `aplay -D soundtester:${host}${extra} tone.wav\n` +
    `aplay -D 'plug:"soundtester:${host}${extra}"' anything.wav\n` +
    `alsamixer -D soundtester:${host}${extra}          # volume and mute\n\n` +
    `# port ${port} takes any free channel; ${port + 1}..${port + (netState ? netState.channels.length : 6)} pin NET 1..${netState ? netState.channels.length : 6}\n` +
    `aplay -D soundtester:HOST=${host},PORT=${port + 3} tone.wav   # always NET 3\n` +
    `aplay -D soundtester:HOST=${host},CHANNELS=2 stereo.wav    # two adjacent inputs\n` +
    `aplay -D soundtester:HOST=${host},NAME=notif ding.wav       # shown as "notif"\n\n` +
    `# or in ~/.asoundrc: one PCM per output, told apart by name\n` +
    `pcm.bench {\n  type soundtester\n  host ${host}\n  port ${port}\n  name "main"\n}`;
}

function refreshNet() {
  if (!(state.limits && state.limits.net)) return;
  api('/net').then(n => {
    netState = n;
    if (document.activeElement !== $('neten')) $('neten').checked = n.enabled;
    if (document.activeElement !== $('netdelay')) $('netdelay').value = n.delay_ms;
    if (document.activeElement !== $('netport')) $('netport').value = n.port;
    $('netforget').closest('label').hidden = n.forget_after_min === undefined;
    if (n.forget_after_min !== undefined && document.activeElement !== $('netforget'))
      $('netforget').value = n.forget_after_min;
    renderNetCount();
    if (!$('netmsg').textContent || netPollOwnsMsg) {
      netPollOwnsMsg = true;
      $('netmsg').textContent = n.error || '';
    }
    renderNetSnippet();

    const forget = !!state.limits.net_forget;
    $('netchans').innerHTML = n.channels.map(c => {
      const label = inputLabel(NET_BASE + c.channel);
      // Who is on it, or — once they have gone — who was, since the channel is kept for them and
      // any routing set up against it still refers to that machine.
      const part = c.stream_count > 1 ? ` <span class="muted">${c.stream_index}/${c.stream_count}</span>` : '';
      // A Bluetooth phone is a sender too; its peer is its Bluetooth address.
      const via = c.transport === 'bluetooth' ? 'Bluetooth ' : '';
      // A named stream ("main", "notif") is which of the machine's outputs this is.
      const stream = c.stream ? `<strong>${esc(c.stream)}</strong> · ` : '';
      const lastStream = c.last_stream ? `${esc(c.last_stream)} · ` : '';
      const state_ = c.connected
        ? `${stream}<strong>${esc(c.device) || 'unidentified'}</strong>${part} <span class="mono muted">${via}${esc(c.peer)}</span>`
        : c.last_device
          ? `<span class="muted">no sender — last used by ${lastStream}${esc(c.last_device)}</span>`
          : '<span class="muted">free</span>';
      // Drops are the number that matters: frames arriving after their slot has played cannot be
      // placed anywhere truthful, so they are discarded rather than shifted.
      const drops = c.late_drops + c.range_drops;
      const removable = forget && !c.connected && (c.last_device || c.frames_received);
      return `<div class="card">
        <div class="chan-head"><span class="chan-name">${label}</span>
          <span class="muted small">route as <span class="mono">index ${c.input}</span></span>
          ${removable ? `<button class="netrm" data-ch="${c.channel}"
            title="Nothing is sending on this channel: take it off the console">Remove</button>` : ''}</div>
        <div class="small">${state_}</div>
        <div class="readout small">
          <span class="mono">${(c.frames_received / (rate || 96000)).toFixed(1)} s received</span>
          <span class="mono rt">${drops ? drops + ' dropped' : 'no drops'}</span>
        </div>
        <div class="readout small">
          <span class="mono">peak ${c.peak > 0 ? fmtDb(20 * Math.log10(c.peak)) : '—'} dBFS</span>
          <span class="mono rt">${c.underruns} underruns</span>
        </div>
      </div>`;
    }).join('');
    $('netchans').querySelectorAll('button.netrm').forEach(b => {
      b.onclick = () => forgetNetChannel(parseInt(b.dataset.ch, 10));
    });
  }).catch(() => { /* the poll retries */ });
}

// ---------------------------------------------------------------- Bluetooth
//
// The adapter, pairing, and the two audio directions. The daemon's manager does the D-Bus work on
// a thread of its own, so everything here is a request followed by a read of GET /api/bluetooth,
// once a second while the tab is open. A pairing question can come at any moment, usually while
// someone is looking at their phone rather than this tab, so it also rides the 1 Hz system frame
// and is shown on every tab (renderBtRequest).

// The Bluetooth output's section on the Outputs tab, when it has one: a full status from the
// Bluetooth tab updates it there too.
function btApplyOutput(o) {
  const sink = sinks.find(k => k.id === BT_SINK_ID);
  if (sink && o && Array.isArray(o.outputs)) applySink(sink, o);
}
const BT_DEFAULT_DEVICE = 'bluealsa:DEV=00:00:00:00:00:00,PROFILE=a2dp';
const btPcmName = addr => `bluealsa:DEV=${addr},PROFILE=a2dp`;
let btState = null;
let btPoll = null;
let btDiscSince = 0;          // when the adapter was last seen going discoverable, for a countdown
const btAnswered = new Set();  // requests answered here: a frame already in flight must not re-show one
const btForgetArmed = {};      // address -> timer: Forget takes a second click

const btHave = () => !!(state && state.limits && state.limits.bluetooth);


function buildBt() {
  $('bttab').hidden = !btHave();
  if (!btHave()) return;
  const send = body => put('/bluetooth', body).then(renderBt).catch(err => { toast(err.message); refreshBt(); });
  const timeout = () => Math.max(0, Math.min(3600, parseInt($('btdisctime').value, 10) || 0));
  $('bten').onchange = e => send({enabled: e.target.checked});
  $('btname').onchange = e => send({name: e.target.value.trim()});
  $('btdisc').onchange = e => send({discoverable: e.target.checked, discoverable_timeout_s: timeout()});
  $('btdisctime').onchange = () => send({discoverable_timeout_s: timeout()});
  $('btpairable').onchange = e => send({pairable: e.target.checked});
  $('btscan').onclick = () =>
    post('/bluetooth/scan', {on: !(btState && btState.adapter.discovering)})
      .then(() => setTimeout(refreshBt, 300)).catch(err => toast(err.message));
  $('btinen').onchange = e => put('/bluetooth/input', {enabled: e.target.checked})
    .then(refreshBt).catch(err => { toast(err.message); refreshBt(); });
  $('btoutdev').onchange = e => btPlayTo(e.target.value, false);

  // One listener for every device card, since the cards are rebuilt as devices come and go.
  $('btdevices').onclick = e => {
    const b = e.target.closest('button[data-act]');
    if (b) btDeviceAction(b.dataset.addr, b.dataset.act);
  };
  // Volume over AVRCP: sent as the slider settles, not on every pixel of a drag.
  $('btdevices').onchange = e => {
    const v = e.target.closest('input.btvol');
    if (!v) return;
    put(`/bluetooth/devices/${v.dataset.addr}`, {volume: parseInt(v.value, 10)})
      .then(refreshBt).catch(err => { toast(err.message); refreshBt(); });
  };
  refreshBt();
}

// Polled only while the tab is on screen, like the network panel: a background tab costs the
// daemon nothing, and the pairing banner does not need this to work.
function syncBtPoll(tab) {
  clearInterval(btPoll);
  btPoll = null;
  if (tab === 'bt' && btHave() && !feedStopped) {
    refreshBt();
    btPoll = setInterval(refreshBt, 1000);
  }
}

function refreshBt() {
  if (!btHave()) return Promise.resolve();
  return api('/bluetooth').then(renderBt).catch(() => { /* the poll retries */ });
}

function btPlayTo(device, enable) {
  const body = {device};
  if (enable) body.enabled = true;
  return put('/bluetooth/output', body)
    .then(r => { btApplyOutput(r); refreshBt(); })
    .catch(err => { toast(err.message); refreshBt(); });
}

function btDeviceAction(addr, act) {
  const path = `/bluetooth/devices/${addr}`;
  let req;
  if (act === 'pair') {
    const pin = document.querySelector(`input.btpin[data-addr="${addr}"]`);
    req = post(`${path}/pair`, pin && pin.value.trim() ? {pin: pin.value.trim()} : undefined);
  } else if (act === 'connect' || act === 'disconnect') {
    req = post(`${path}/${act}`);
  } else if (act === 'play') {
    req = btPlayTo(btPcmName(addr), true);
  } else if (act.startsWith('player:')) {
    req = post(`${path}/player`, {command: act.slice(7)});
  } else if (act === 'forget') {
    // Forgetting unpairs it on both ends' terms, and the other device has to be put back into
    // pairing mode to undo it: worth a second click.
    if (!btForgetArmed[addr]) {
      btForgetArmed[addr] = setTimeout(() => { delete btForgetArmed[addr]; renderBt(btState); }, 3000);
      renderBt(btState);
      return;
    }
    clearTimeout(btForgetArmed[addr]);
    delete btForgetArmed[addr];
    req = api(path, {method: 'DELETE'});
  }
  if (req) req.then(() => setTimeout(refreshBt, 150)).catch(err => toast(err.message));
}

// What a device is, in one word, from BlueZ's icon name or else from what it can do.
function btKind(d) {
  const byIcon = {
    'audio-card': 'speaker', 'audio-speakers': 'speaker', 'audio-headphones': 'headphones',
    'audio-headset': 'headset', 'phone': 'phone', 'computer': 'computer',
    'input-keyboard': 'keyboard', 'input-mouse': 'mouse', 'input-gaming': 'controller',
  };
  if (byIcon[d.icon]) return byIcon[d.icon];
  if (d.sink && d.source) return 'audio';
  if (d.sink) return 'speaker';
  if (d.source) return 'audio source';
  return '';
}

const btKhz = r => (r % 1000 ? (r / 1000).toFixed(1) : String(r / 1000)) + ' kHz';

function btDeviceCard(d, target) {
  const busy = !!d.busy;
  const dis = busy ? ' disabled' : '';
  const pills = [
    d.paired ? '<span class="pill good">paired</span>' : '<span class="pill">not paired</span>',
    d.connected ? '<span class="pill good">connected</span>' : '',
    target ? '<span class="pill good">output</span>' : '',
  ].join('');
  const audio = [];
  if (d.playback) {
    audio.push(`playing to it · ${esc(d.playback.codec)} ${btKhz(d.playback.rate)} · ` +
      `${d.playback.delay_ms.toFixed(0)} ms reported`);
  }
  if (d.capture) audio.push(`streaming here · ${esc(d.capture.codec)} ${btKhz(d.capture.rate)}`);

  const acts = [];
  if (!d.paired) {
    acts.push(`<button data-act="pair" data-addr="${d.address}" class="primary"${dis}>Pair</button>`);
    // A PIN only matters for a device old enough to want one, which says so by failing without it.
    if (/PIN/.test(d.error)) {
      acts.push(`<input type="text" class="btpin" data-addr="${d.address}" placeholder="PIN" maxlength="16">`);
    }
  } else if (d.connected) {
    acts.push(`<button data-act="disconnect" data-addr="${d.address}"${dis}>Disconnect</button>`);
  } else {
    acts.push(`<button data-act="connect" data-addr="${d.address}"${dis}>Connect</button>`);
  }
  if (d.paired && d.sink && !target) {
    acts.push(`<button data-act="play" data-addr="${d.address}"${dis} title="Make this the Bluetooth output and turn it on">Play here</button>`);
  }
  if (d.paired || d.connected) {
    acts.push(`<button data-act="forget" data-addr="${d.address}" class="danger"${dis}>${btForgetArmed[d.address] ? 'Really forget?' : 'Forget'}</button>`);
  }
  const kind = btKind(d);
  return `<div class="card btdev${target ? ' target' : ''}">
    <div class="chan-head"><span class="chan-name" title="${esc(d.name)}">${esc(d.name || d.address)}</span>
      <span class="muted small">${kind}</span></div>
    <div class="btsub"><span class="mono small muted">${d.address}</span>
      <span class="mono small muted">${d.rssi != null ? d.rssi + ' dBm' : ''}</span></div>
    <div class="btmeta">${pills}</div>
    ${audio.map(a => `<div class="small btaudio">${a}</div>`).join('')}
    ${busy ? `<div class="small btbusy">${esc(d.busy)}…</div>` : ''}
    ${d.error ? `<div class="small bterr">${esc(d.error)}</div>` : ''}
    ${btPlayerBlock(d)}
    <div class="btacts">${acts.join('')}</div>
  </div>`;
}

const btTime = ms => {
  const s = Math.floor((ms || 0) / 1000);
  return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`;
};

// The device's AVRCP media player — what a phone playing here says it is playing, and its remote
// control — and the volume of its audio link, where the device has absolute volume. On a speaker
// we play to it is the tester's own player (`local`): the track is the Bluetooth output's signal,
// and the buttons are the same ones the speaker's own buttons press.
const BT_LOCAL_HINTS = {
  previous: 'Previous signal', play: 'Unmute (switches the Bluetooth output on if it is off)',
  pause: 'Mute', stop: 'Switch the Bluetooth output off', next: 'Next signal',
};
function btPlayerBlock(d) {
  // A phone's player object can be empty too: shown only with a track or a transport state worth
  // controlling. Ours always is.
  const p = d.player && (d.player.local || d.player.title ||
    ['playing', 'paused'].includes(d.player.status)) ? d.player : null;
  const out = [];
  if (p) {
    const what = [p.title, p.artist].filter(Boolean).map(esc).join(' — ') || 'no track';
    const len = p.duration_ms ? ` / ${btTime(p.duration_ms)}` : '';
    out.push(`<div class="small btplayer"><span class="btstatus">${esc(p.status || 'stopped')}</span> ${what}` +
      `<span class="mono muted"> ${btTime(p.position_ms)}${len}</span></div>`);
    if (p.album) out.push(`<div class="small muted">${esc(p.album)}</div>`);
    const b = (cmd, label, title) =>
      `<button data-act="player:${cmd}" data-addr="${d.address}" title="${p.local ? BT_LOCAL_HINTS[cmd] : title}">${label}</button>`;
    out.push(`<div class="btacts">${b('previous', '⏮', 'Previous')}${b('play', '▶', 'Play')}` +
      `${b('pause', '⏸', 'Pause')}${b('stop', '⏹', 'Stop')}${b('next', '⏭', 'Next')}</div>`);
  }
  if (d.volume != null) {
    out.push(`<label class="btvolrow">Volume <input type="range" class="btvol" data-addr="${d.address}"` +
      ` min="0" max="127" step="1" value="${d.volume}"><span class="mono val">${Math.round(d.volume / 1.27)}%</span></label>`);
  }
  return out.join('');
}

function renderBt(b) {
  if (!b) return;
  const was = btState;
  btState = b;
  const idle = el => document.activeElement !== el;
  const a = b.adapter, st = b.settings;

  const pill = $('btadapterstate');
  if (!b.available) {
    pill.textContent = 'unavailable';
    pill.className = 'pill bad';
  } else if (!a.powered) {
    pill.textContent = 'off';
    pill.className = 'pill';
  } else if (a.discovering) {
    pill.textContent = 'scanning';
    pill.className = 'pill warn';
  } else {
    pill.textContent = a.discoverable ? 'on · visible' : 'on';
    pill.className = 'pill good';
  }

  if (idle($('bten'))) $('bten').checked = !!st.enabled;
  if (idle($('btname'))) {
    $('btname').value = st.name;
    $('btname').placeholder = a.name && !st.name ? a.name : 'the hostname';
  }
  $('btaddr').textContent = a.address || '';
  if (idle($('btdisc'))) $('btdisc').checked = !!a.discoverable;
  if (idle($('btdisctime'))) $('btdisctime').value = st.discoverable_timeout_s;
  if (idle($('btpairable'))) $('btpairable').checked = !!st.pairable;

  // BlueZ does not say how long is left, so count from when it was seen to go visible.
  if (a.discoverable && !(was && was.adapter.discoverable)) btDiscSince = Date.now();
  const left = st.discoverable_timeout_s - Math.round((Date.now() - btDiscSince) / 1000);
  $('btdiscleft').textContent = !a.discoverable ? ''
    : st.discoverable_timeout_s === 0 ? 'visible until turned off'
    : `visible for ${Math.max(0, left)} s more`;

  const on = b.available && a.powered;
  ['btdisc', 'btdisctime', 'btpairable', 'btname'].forEach(id => { $(id).disabled = !on; });
  $('bten').disabled = !b.available;
  $('btscan').disabled = !on;
  $('btscan').textContent = a.discovering ? 'Stop scan' : 'Scan';
  $('btmsg').textContent = b.error ? b.error
    : b.available && !b.audio ? 'bluez-alsa is not running: pairing works, audio does not.' : '';

  // Rebuilt only when something on them changed, and never under a PIN being typed or a volume
  // being dragged.
  const outDev = b.output ? b.output.device : '';
  const outAddr = b.output && b.output.enabled ? b.output.address : '';
  const typing = document.activeElement &&
    (document.activeElement.classList.contains('btpin') || document.activeElement.classList.contains('btvol'));
  const html = b.devices.length
    ? b.devices.map(d => btDeviceCard(d, d.address === outAddr)).join('')
    : `<div class="muted small btempty">${on ? 'No devices yet — press Scan.' : 'Bluetooth is off.'}</div>`;
  if (!typing && html !== $('btdevices').dataset.html) {
    const pins = {};
    document.querySelectorAll('input.btpin').forEach(i => { pins[i.dataset.addr] = i.value; });
    $('btdevices').innerHTML = html;
    $('btdevices').dataset.html = html;
    document.querySelectorAll('input.btpin').forEach(i => { i.value = pins[i.dataset.addr] || ''; });
  }

  // The input.
  const inp = b.input;
  if (idle($('btinen'))) $('btinen').checked = !!inp.enabled;
  const nets = inp.input >= 0
    ? ` → ${inputText(inp.input)}${inp.channels > 1
        ? (inp.channels === 2 ? ' + ' : '…') + inputText(inp.input + inp.channels - 1) : ''}` : '';
  $('btinstate').textContent = !inp.enabled ? 'off'
    : inp.state === 'streaming' ? `streaming from ${inp.name}, ${btKhz(inp.rate)}${nets}`
    : inp.state === 'error' ? inp.error
    : inp.name ? `${inp.name} is connected but not playing${nets}`
    : 'waiting for a device to play to this one';
  $('btinstate').className = 'small mono ' + (inp.state === 'error' ? 'bterr' : inp.state === 'streaming' ? 'btaudio' : 'muted');

  // The output: which speaker. Paired speakers are offered, plus whatever is configured.
  const sel = $('btoutdev');
  if (idle(sel)) {
    const opts = [[BT_DEFAULT_DEVICE, 'the most recently connected speaker']];
    b.devices.filter(d => d.paired && d.sink)
      .forEach(d => opts.push([btPcmName(d.address), `${d.name} (${d.address})`]));
    if (outDev && !opts.some(o => o[0] === outDev)) opts.push([outDev, outDev]);
    sel.innerHTML = opts.map(o => `<option value="${esc(o[0])}">${esc(o[1])}</option>`).join('');
    sel.value = outDev || BT_DEFAULT_DEVICE;
  }
  const o = b.output;
  $('btoutstate').textContent = !o ? '' : !o.enabled ? 'off — turn it on on the Outputs tab'
    : o.playing ? `playing to ${o.name || o.address} · ${o.device_rate} Hz · latency ${o.latency_ms.toFixed(1)} ms`
    : o.error ? o.error : 'starting';
  $('btoutstate').className = 'small mono ' + (o && o.playing ? 'btaudio' : o && o.error ? 'bterr' : 'muted');
  btApplyOutput(o);

  renderBtRequest(b.request);
}

// A pairing question, on every tab. Built once per request and only its countdown updated after,
// so a code half typed is not wiped by the next frame.
function renderBtRequest(r) {
  const el = $('btbanner');
  if (!el) return;
  if (!r || btAnswered.has(r.id)) {
    el.hidden = true;
    el.dataset.id = '';
    return;
  }
  const left = `<span class="btleft muted small">${r.expires_s} s</span>`;
  if (el.dataset.id === String(r.id)) {
    const l = el.querySelector('.btleft');
    if (l) l.textContent = `${r.expires_s} s`;
    return;
  }
  el.dataset.id = String(r.id);
  const who = `<strong>${esc(r.name)}</strong> <span class="mono small muted">${esc(r.address)}</span>`;
  const code = r.passkey ? `<span class="btcode">${esc(r.passkey.replace(/(\d{3})(\d{3})/, '$1 $2'))}</span>` : '';
  // Every pairing is accepted by itself; these two are the only questions left, and only
  // keyboards ask them: a code to type here, or one to type on the device.
  let q, acts;
  if (r.kind === 'display') {
    q = `Type this code on ${who}, then press Enter there.`;
    acts = `${code}<button data-a="yes">Dismiss</button>`;
  } else {
    q = `${who} shows a six-digit code. Type it here:`;
    acts = '<input type="text" id="btreqval" maxlength="6" inputmode="numeric" placeholder="123456">' +
      '<button class="primary" data-a="yes">Pair</button><button data-a="no">Refuse</button>';
  }
  el.innerHTML = `<span class="btq">Bluetooth: ${q} ${left}</span><span class="btacts">${acts}</span>`;
  el.hidden = false;
  el.querySelectorAll('button[data-a]').forEach(btn => {
    btn.onclick = () => {
      const body = {id: r.id, accept: btn.dataset.a === 'yes'};
      const v = $('btreqval');
      if (body.accept && v) body.passkey = v.value.trim();
      post('/bluetooth/request', body).then(() => {
        btAnswered.add(r.id);
        el.hidden = true;
        el.dataset.id = '';
        refreshBt();
      }).catch(err => toast(err.message));
    };
  });
  const v = $('btreqval');
  if (v) v.focus();
}

// ---------------------------------------------------------------- channel map

function buildMap() {
  const cm = state.channel_map;
  $('imap').innerHTML = cm.input_map.map((v, i) => `
    <label>IN ${i + 1} &larr; slot
      <select id="im${i}">${[...Array(8).keys()].map(s => `<option value="${s}"${s === v ? ' selected' : ''}>${s}</option>`).join('')}</select>
    </label>`).join('');
  $('omap').innerHTML = cm.output_map.map((v, i) => `
    <label>OUT ${i + 1} &rarr; slot
      <select id="om${i}">${[...Array(8).keys()].map(s => `<option value="${s}"${s === v ? ' selected' : ''}>${s}</option>`).join('')}</select>
    </label>`).join('');

  $('savemap').onclick = () => {
    const input_map = [...Array(NIN_LOCAL).keys()].map(i => parseInt($('im' + i).value, 10));
    const output_map = [...Array(NOUT).keys()].map(i => parseInt($('om' + i).value, 10));
    put('/channel-map', {input_map, output_map})
      .then(() => { $('mapmsg').textContent = 'applied'; })
      .catch(e => { $('mapmsg').textContent = e.message; });
  };
}

// ---------------------------------------------------------------- scope
//
// Two data sources, one canvas. Live: the WS envelope stream (480-frame min/max columns —
// 5 ms buckets, fine for watching levels scroll by). Frozen: /api/capture/window against the
// server's snapshot, which serves min/max at canvas resolution and raw samples once the view
// is narrow enough. The envelope stream alone can never show a single sample — zooming past
// its 5 ms floor needs the snapshot.

// The scope lanes are the same on/off state as the Inputs tab's per-input enable: disabling an
// input hides its lane and vice versa. There is one source of truth, inputEnabled, and the two
// checkbox sets are kept in step through applyInputEnabled().
// Widest the scope zooms out. Keep this many seconds of columns so that span is backed by data:
// the server backfills only its own 60 s envelope on connect, and the rest fills in from the live
// stream while the page stays open.
const MAX_SPAN_S = 300;
const FIT_SPAN_S = 8;                // span the Fit button resets the view to, and the default view
const ENV_KEEP = MAX_SPAN_S * 200;   // 300 s at 200 col/s (96 kHz / 480-frame columns)

let view = {start: 0, len: 96000 * FIT_SPAN_S};   // absolute samples
let cursorA = null, cursorB = null;
let paused = false;        // not following the live edge (auto: panned into history, or held)
let held = false;          // Pause was pressed: hold the view until Play, whatever the view shows
let envCols = [];          // {sample, min[6], max[6]}
let scopeDirty = false;
// Waveform amplitude magnification (vertical zoom). 1x = a full-scale sample spans the lane;
// magnifying flat-tops anything past the lane edge. Purely a display setting — it never touches
// the captured samples or the spectrogram lanes.
let vzoom = 1;
const VZOOM_MIN = 1, VZOOM_MAX = 64;

const srvFrozen = () => !!(state && state.capture && state.capture.frozen);

// The newest envelope column's sample — where "now" is on the scope's axis. Null before the
// first column arrives.
const liveEdge = () => (envCols.length ? envCols[envCols.length - 1].sample : null);

// Whether the scope follows is decided by what the view shows: if it contains the live edge, it
// follows; pan or zoom into history and it holds still, and it picks up again the moment a pan
// or zoom brings the live edge back in. Do not go back to "any zoom or pan pauses until Fit is
// pressed": zooming out of a running wave then reads as a hang, since the view stops following
// and the live edge runs off-screen. The slack covers the scroll easing, which trails the live
// edge by up to a quarter of the per-frame advance.
// keepPaused: a zoom passes true so that, once you are inspecting history, zooming in and back
// out never yanks the view to the live edge — you resume by panning to the edge or pressing Play.
// A pan passes nothing, so panning to the edge still resumes. A live view (paused === false) is
// unaffected either way, so zooming a running wave keeps following as before.
function updateFollow(keepPaused) {
  if (srvFrozen()) return;
  const last = liveEdge();
  if (held || (keepPaused && paused)) {
    // Latched by Pause, or holding a zoom in history: stay put even if the edge is back in view.
    paused = true;
  } else if (last !== null) {
    paused = view.start + view.len < last - 20 * envColumnFrames;
  } else {
    paused = false;
  }
  setCapState(paused ? 'paused' : 'live');
}

// The state is one of three words. It is rewritten on every mousemove of a pan, so skip a write
// that changes nothing: a text node replaced 60 times a second dirties the toolbar's layout 60 times.
function setCapState(kind) {
  const el = $('capstate');
  if (el.textContent === kind) return;
  el.textContent = kind;
  el.className = kind;
  updatePlayPause();
  syncLaneToggles();
}

// The button reads the state rather than owning it: "Pause" while the view is following the live
// edge, "Play" once it is held, and disabled while frozen, where live scroll has no meaning.
function updatePlayPause() {
  const b = $('playpause');
  if (!b) return;
  const frozen = srvFrozen();
  const playing = !frozen && !paused;
  b.disabled = frozen;
  b.textContent = playing ? 'Pause' : 'Play';
  b.classList.toggle('playing', playing);
}

function scopeMsg(text) {
  const el = $('scopemsg');
  if (!el) return;
  el.textContent = text || '';
  el.title = text || '';   // daemon errors have no fixed length and the line clips
}

// The Delay box keeps its place in the layout whether or not it holds a result. Unhiding it
// used to move the canvas the moment you had finished lining the cursors up on it.
function clearResult() {
  $('delaybox').classList.remove('on', 'stacked');
  $('xcorrout').textContent = '';
}

// The result sits on one line between the pickers and Measure when it fits there; when it does
// not, it moves to a line of its own under them (.stacked), rather than squeezing Measure or
// wrapping beside it. Whether it fits is a measurement, so it is redone on every resize.
function fitDelayResult() {
  const box = $('delaybox'), out = $('xcorrout');
  if (!box || !out) return;
  box.classList.remove('stacked');
  if (out.textContent && out.scrollWidth > out.clientWidth) box.classList.add('stacked');
}

// Frozen-mode cache: one window per visible lane, keyed by channel. Entries carry their own
// absolute start/len, so a pan draws the cached region in its right place (blank elsewhere)
// until the debounced refetch lands.
let winCache = {};
let winTimer = null;
let winSeq = 0;
// The zoom the live view had when Analyze was pressed, so going back to live returns to it
// instead of keeping whatever narrow span you zoomed to while inspecting the snapshot. Null
// when not entered via the Analyze button.
let frozenReturnLen = null;

// How many columns to ask the daemon for: the canvas width, clamped to the daemon's 2048-col
// cap. clientWidth, not width: the backing store is still the canvas's 300 px default until the
// Scope tab has been drawn once, and a freeze from another browser can land before that.
const scopeCols = () => Math.min(2048, Math.max(64, $('scopecanvas').clientWidth || 1024));

// The frozen snapshot is a fixed span — the configured Analyze buffer (default 10 s, up to the
// ~85 s maximum), often less — and its window endpoint 400s outright for any request that
// reaches past [valid_start, valid_end). Keep the frozen view inside that span: never zoom out
// wider than the snapshot, never pan off its ends. Without this, widening the scope to 300 s
// (live-buffer depth) lets a freeze zoom or pan into blank the snapshot can't fill, and the
// straddling fetch fails instead of returning what it has.
function clampFrozenView() {
  if (!srvFrozen()) return;
  const cap = state.capture;
  if (view.len > cap.valid_len) view.len = cap.valid_len;
  const maxStart = cap.valid_start + cap.valid_len - view.len;
  view.start = Math.max(cap.valid_start, Math.min(maxStart, view.start));
}

function invalidateWindows() {
  if (!srvFrozen()) return;
  clampFrozenView();
  clearTimeout(winTimer);
  winTimer = setTimeout(fetchWindows, 120);
  invalidateSpectrograms();
  scheduleMeasurePings();   // the visible set of pings (and so which need measuring) just changed
}

// The frozen and live states are entered from four places — the Analyze button, Clear, the 5 s
// poll noticing another browser flipped the shared capture, and the initial load — so the
// transition lives in one pair of functions. enterLive resets both pause latches: a Pause
// latched locally must not survive a resume and silently re-pause the view later.
function enterFrozen(cs) {
  state.capture = cs;
  $('freeze').textContent = 'Live';
  setCapState('frozen');
  scopeMsg('');
  updateMeasureEnabled();
  updatePlayButton();
  fetchWindows();
  invalidateSpectrograms();
  scheduleMeasurePings();   // a fresh snapshot: measure the pings on it if the markers are shown
  scopeDirty = true;
}

function enterLive() {
  state.capture.frozen = false;
  paused = false;
  held = false;
  winCache = {};
  sgCache = {};
  clearTimeout(pingDelayTimer);
  pingDelays.clear();       // per-ping delays belong to the snapshot we just left
  $('freeze').textContent = 'Analyze';
  setCapState('live');
  scopeMsg('');
  updateMeasureEnabled();
  stopPlay();   // Listen plays the snapshot; its button is disabled live, so it could not be stopped
  scopeDirty = true;
}

function fetchWindows() {
  if (!srvFrozen()) return;
  clampFrozenView();
  const cap = state.capture;
  const lo = Math.max(view.start, cap.valid_start);
  const hi = Math.min(view.start + view.len, cap.valid_start + cap.valid_len);
  if (hi <= lo) { winCache = {}; scopeDirty = true; return; }

  const len = Math.floor(hi - lo);
  const cols = scopeCols();
  const seq = ++winSeq;
  // A disabled input is not fetched at all: these windows are pulled per channel on demand.
  const shown = shownInputs();

  Promise.all(shown.map(ch =>
    api(`/capture/window?ch=${ch}&start=${Math.floor(lo)}&len=${len}&cols=${cols}`)
      .then(w => [ch, w]).catch(() => null)))
    .then(rs => {
      if (seq !== winSeq) return;   // a newer view superseded this fetch mid-flight
      winCache = {};
      rs.filter(Boolean).forEach(([ch, w]) => { winCache[ch] = w; });
      scopeDirty = true;
    });
}

// ----------------------------------------------------- listen to the capture
//
// Plays a span of the ring in this browser at full resolution: GET /api/capture/wav (f32, the ring
// values bit-exact) → AudioBuffer at the engine rate (the browser resamples to its output). The
// span is cursors A..B when both are set, else the view, clamped to the snapshot: Listen works only
// after Analyze (disabled live, and leaving Analyze stops it). A green playhead walks the scope
// while it plays.
const PLAY_MAX_S = 60;   // ≈ 46 MB of f32 for a stereo pair at 96 kHz
let playCtx = null;      // made on the first Play: an AudioContext needs a user gesture
let playNode = null;     // the AudioBufferSourceNode playing, null when stopped
let playLoading = false;
let playHead = null;     // {start, len, rate, t0}: where the playhead is drawn from
let playSeq = 0;         // bumps on Stop, so a download still in flight is dropped
const PLAYING = 'Playing';

function updatePlayButton() {
  const b = $('playcap');
  if (!b) return;
  const busy = !!playNode || playLoading;
  b.innerHTML = playLoading ? '&#8230; Stop' : busy ? '&#9632; Stop' : '&#9654; Play';
  b.classList.toggle('playing', !!playNode);
  const frozen = srvFrozen();
  b.disabled = !busy && !(frozen && shownInputs().length);
  $('playsrc').disabled = !frozen;
  $('playloop').disabled = !frozen;
  // A disabled control swallows its own tooltip, so the group says why.
  $('playgrp').title = frozen ? '' : 'Press Analyze first — Listen plays the captured snapshot.';
}

function stopPlay() {
  playSeq++;
  playLoading = false;
  if (playNode) {
    const n = playNode;
    playNode = null;
    try { n.stop(); } catch (_) { /* never started */ }
    n.disconnect();
  }
  playHead = null;
  if ($('scopemsg').textContent.startsWith(PLAYING)) scopeMsg('');
  updatePlayButton();
  scopeDirty = true;
}

// The WAV capture/wav writes: RIFF/WAVE, a plain `fmt ` (tag 3, 32-bit float), a LIST/INFO chunk,
// then `data`. Walk the chunks instead of assuming offsets.
function parseWavF32(buf) {
  const v = new DataView(buf);
  const tag = o => String.fromCharCode(v.getUint8(o), v.getUint8(o + 1), v.getUint8(o + 2), v.getUint8(o + 3));
  if (buf.byteLength < 12 || tag(0) !== 'RIFF' || tag(8) !== 'WAVE') throw new Error('not a WAV file');
  let fmt = null;
  for (let off = 12; off + 8 <= buf.byteLength;) {
    const id = tag(off), size = v.getUint32(off + 4, true), body = off + 8;
    if (id === 'fmt ') {
      fmt = {tag: v.getUint16(body, true), ch: v.getUint16(body + 2, true),
             rate: v.getUint32(body + 4, true), bits: v.getUint16(body + 14, true)};
    } else if (id === 'data') {
      if (!fmt || fmt.tag !== 3 || fmt.bits !== 32) throw new Error('expected a 32-bit float WAV');
      const end = Math.min(buf.byteLength, body + size);
      const frames = Math.floor((end - body) / (4 * fmt.ch));
      // slice() copies: a Float32Array view needs a 4-byte-aligned offset, which the chunk need not be.
      return {rate: fmt.rate, ch: fmt.ch, frames,
              data: new Float32Array(buf.slice(body, body + frames * 4 * fmt.ch))};
    }
    off = body + size + (size & 1);
  }
  throw new Error('WAV has no data chunk');
}

async function startPlay() {
  const shown = shownInputs();
  const pick = $('playsrc').value;
  let chans;
  if (pick === 'pair') {
    const a = parseInt($('xa').value, 10) - 1, b = parseInt($('xb').value, 10) - 1;
    chans = a === b ? [a] : [a, b];
  } else {
    chans = [parseInt(pick, 10)];
  }
  if (!srvFrozen()) return;   // disabled off a snapshot; guard defensively
  if (!chans.length || chans.some(c => !shown.includes(c))) { scopeMsg('Pick an enabled input to play.'); return; }

  let lo, hi;
  if (cursorA !== null && cursorB !== null && cursorA !== cursorB) {
    lo = Math.min(cursorA, cursorB);
    hi = Math.max(cursorA, cursorB);
  } else {
    lo = view.start;
    hi = view.start + view.len;
  }

  playCtx = playCtx || new (window.AudioContext || window.webkitAudioContext)();
  playCtx.resume();   // inside the click, so autoplay rules let it run
  const seq = ++playSeq;
  playLoading = true;
  updatePlayButton();
  scopeMsg('');
  try {
    const cap = state.capture;
    lo = Math.floor(Math.max(lo, cap.valid_start));
    hi = Math.floor(Math.min(hi, cap.valid_start + cap.valid_len));
    if (hi - lo < 64) throw new Error('Nothing captured in that span to play.');
    let note = '';
    if (hi - lo > PLAY_MAX_S * rate) {
      hi = lo + PLAY_MAX_S * rate;
      note = `Playing the first ${PLAY_MAX_S} s of the span.`;
    }
    const r = await fetch(`/api/capture/wav?ch=${chans.join(',')}&start=${lo}&len=${hi - lo}&format=f32`);
    if (!r.ok) {
      const body = await r.json().catch(() => ({}));
      throw new Error(body.error || r.statusText);
    }
    const wav = parseWavF32(await r.arrayBuffer());
    if (seq !== playSeq) return;   // Stop was pressed while it downloaded

    const ab = playCtx.createBuffer(wav.ch, wav.frames, wav.rate);
    for (let c = 0; c < wav.ch; c++) {
      const out = ab.getChannelData(c);
      for (let i = 0, j = c; i < wav.frames; i++, j += wav.ch) out[i] = wav.data[j];
    }
    const src = playCtx.createBufferSource();
    src.buffer = ab;
    src.loop = $('playloop').checked;
    src.connect(playCtx.destination);
    src.onended = () => { if (playNode === src) stopPlay(); };
    src.start();
    playLoading = false;
    playNode = src;
    playHead = {start: lo, len: wav.frames, rate: wav.rate, t0: playCtx.currentTime};
    scopeMsg(note || `${PLAYING} ${(wav.frames / wav.rate).toFixed(3)} s from sample ${lo}.`);
    updatePlayButton();
    scopeDirty = true;
  } catch (e) {
    if (seq !== playSeq) return;
    stopPlay();
    scopeMsg(e.message);
  }
}

// The sample the listener hears now, or null. Output latency is taken off so the line tracks the
// speaker, not the mixer.
function playheadSample() {
  if (!playHead || !playCtx) return null;
  const lat = (playCtx.outputLatency || 0) + (playCtx.baseLatency || 0);
  const t = Math.max(0, playCtx.currentTime - playHead.t0 - lat);
  return playHead.start + Math.floor(t * playHead.rate) % playHead.len;
}

// ----------------------------------------------------- per-ping delay (auto)
//
// With "Pings" on over a frozen snapshot, each visible ping's delay for the selected
// IN a → IN b pair is cross-correlated automatically and printed under the wave — the same
// measurement the Measure button does, run once per ping with the window auto-bracketed to that
// single emission (this ping up to just before the next). There is no live path: cross-correlating
// the running ring would race the writer (the daemon rejects it), so this only runs frozen.
//
// Results are cached by {sample, a, b, generation}. The capture counter is an absolute axis, so a
// ping's audio — and therefore its delay — never changes once captured: panning or zooming reuses
// the cache and never remeasures, and the same ping seen in a later freeze reuses it too. The
// generation is in the key so an xrun's timeline discontinuity invalidates stale readings. Every
// request eventually resolves (a value or 'fail'), so a chip never sticks on '…', and a pass only
// fires for pings not already measured or in flight — bounded, so a fast pan can't pile up work.
const PING_WIN_GUARD = 64;       // trim each window off the next emission so it holds exactly one ping
const PING_LABEL_MIN_PX = 68;    // decimate: never crowd two delay chips closer than this on screen
const PING_MEASURE_CONC = 4;     // xcorr requests in flight at once, so the daemon's pool isn't swamped
const PING_MIN_WINDOW = 4096;    // a ping this close to the snapshot end can't be trusted: its arrival
                                 // may fall past freeze_sample, and too short a window can't correlate
// The normalised correlation coefficient below which a ping is "no arrival on this pair" rather than
// a real delay: a clean loopback is ~1.0, a room path well above this, uncorrelated noise ~0.02. The
// auto pass measures every marker — including pings emitted before the ping was routed, which have no
// captured arrival — so a bogus lag from pure noise must read as a dash, not a number.
const PING_MIN_PEAK = 0.05;

let pingDelays = new Map();      // key -> {lag_samples, lag_ms, confidence} | 'pending' | 'fail'
let pingDelayTimer = null;

const pingGen = () => (state && state.capture && state.capture.generation) || 0;
const pingDelayKey = (sample, a, b, gen) => `${sample}|${a}|${b}|${gen}`;

function pingDelaysActive() {
  const cb = $('showpings');
  return srvFrozen() && cb && cb.checked && shownInputs().length > 0;
}

// The visible pings we both measure and label, decimated left-to-right so two chips never overlap,
// each carrying its xcorr window (this emission up to just before the next, clamped to the snapshot).
// Pure: drawScope and the measurement pass call it with the same view, so they agree on exactly
// which pings get a number and where.
function labelablePings(w) {
  const out = [];
  if (!srvFrozen() || !state || !state.capture) return out;
  const cap = state.capture;
  const x0 = view.start, x1 = view.start + view.len;
  const loV = Math.max(x0, cap.valid_start), hiV = Math.min(x1, cap.valid_start + cap.valid_len);
  const snapEnd = cap.valid_start + cap.valid_len;
  const interval = Math.round(((state.generators && state.generators.ping
                    && state.generators.ping.interval_s) || 1) * rate);
  const sorted = pings.map(p => p.sample).sort((a, b) => a - b);
  let lastX = -Infinity;
  for (const p of pings) {                       // pings is chronological, so x runs left→right
    if (p.sample < loV || p.sample > hiV) continue;
    const x = (p.sample - x0) / view.len * w;
    if (x - lastX < PING_LABEL_MIN_PX) continue;
    const idx = sorted.indexOf(p.sample);
    const gap = idx >= 0 && idx + 1 < sorted.length ? sorted[idx + 1] - p.sample : interval;
    // The window runs from this emission up to just before the next (so it holds one ping), capped
    // at the xcorr limit. The snapshot end may cut it short: accept that only down to PING_MIN_WINDOW
    // (or the natural window, if the interval is tighter than that) — below it the reading is noise.
    const natural = Math.min(Math.max(1024, gap - PING_WIN_GUARD), 1 << 19);
    const room = snapEnd - p.sample;
    if (room < Math.min(natural, PING_MIN_WINDOW)) continue;   // too near the snapshot end to measure
    out.push({sample: p.sample, x, start: p.sample, len: Math.min(natural, room)});
    lastX = x;
  }
  return out;
}

function scheduleMeasurePings() {
  clearTimeout(pingDelayTimer);
  pingDelayTimer = setTimeout(measurePingDelays, 140);
}

function measurePingDelays() {
  if (!pingDelaysActive()) return;
  const a = parseInt($('xa').value, 10), b = parseInt($('xb').value, 10);
  if (!a || !b) return;
  const gen = pingGen();
  const w = $('scopecanvas').clientWidth || 1024;
  const todo = [];
  for (const lp of labelablePings(w)) {
    const key = pingDelayKey(lp.sample, a, b, gen);
    if (pingDelays.has(key)) continue;           // already resolved, or a request is in flight
    pingDelays.set(key, 'pending');
    todo.push({key, ch_a: a - 1, ch_b: b - 1, start: lp.start, len: lp.len});
  }
  if (!todo.length) return;
  let i = 0;
  const pump = () => {
    if (i >= todo.length) return;
    const t = todo[i++];
    post('/capture/xcorr', {ch_a: t.ch_a, ch_b: t.ch_b, start: t.start, len: t.len})
      .then(r => pingDelays.set(t.key, {lag_samples: r.lag_samples, lag_ms: r.lag_ms,
                                        confidence: r.confidence, peak: r.peak}))
      .catch(() => pingDelays.set(t.key, 'fail'))
      .then(() => { scopeDirty = true; pump(); });
  };
  for (let k = 0; k < Math.min(PING_MEASURE_CONC, todo.length); k++) pump();
}

// ---------------------------------------------------------------- spectrogram
//
// A frozen-only, per-channel option: a scope lane can show its waveform or a spectrogram of the
// SAME zoomed/panned span. The daemon has no FFT for this — we pull the frozen PCM through the
// existing /api/capture/window endpoint (raw is capped at 4096 frames/request) and run the STFT
// here. Cost is bounded to a request budget per lane so it never scales with the ~85 s buffer:
// a contiguous fetch + dense STFT while the span is narrow, one window per column (sparse) once it
// is wide. Time on X (shares the scope's view), log frequency on Y, colour is level in dBFS.

const laneMode = [];   // 'wave' | 'spectro' per input, persisted
// Sized from the bootstrap, not at load: NIN is not known until /api/state has answered.
function loadLaneMode() {
  laneMode.length = NIN;
  laneMode.fill('wave');
  try {
    const saved = JSON.parse(lsGet('lane_mode') || '[]');
    for (let c = 0; c < NIN; c++) if (saved[c] === 'spectro') laneMode[c] = 'spectro';
  } catch (e) { /* not JSON */ }
}
function saveLaneMode() {
  lsSet('lane_mode', JSON.stringify(laneMode));
}

// Live-adjustable display settings. FFT is also the per-column window and must stay <= RAWCAP so a
// sparse column is one request. Floor is the colour floor (ceiling is 0 dBFS).
let sgFft = parseInt(lsGet('sg_fft'), 10) || 2048;
let sgFloorDb = parseInt(lsGet('sg_floor'), 10) || -100;
let sgMap = lsGet('sg_map') || 'magma';

const RAWCAP = 4096;      // /api/capture/window returns raw only for len <= 2*cols, cols <= 2048
const SG_BUDGET = 96;     // max raw requests per lane per refresh
const SG_NBINS = 256;     // offscreen height; blitted to the actual lane height
const SG_LOW_HZ = 20;     // bottom of the log frequency axis
// Frequency gridlines the ruler draws across a spectrogram lane (those in [SG_LOW_HZ, Nyquist)).
const FREQ_TICKS = [50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 40000];

let sgCache = {};       // ch -> {start,len,ncols,nbins,db:Float32Array,off:canvas} | {narrow}|{empty}
let sgTimer = null;
let sgSeq = 0;

// --- radix-2 FFT, tables cached per size ---
const fftCache = {};
function getFFT(N) {
  if (fftCache[N]) return fftCache[N];
  const rev = new Uint32Array(N);
  for (let i = 0, j = 0; i < N; i++) {
    rev[i] = j;
    let bit = N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
  }
  const cos = new Float32Array(N / 2), sin = new Float32Array(N / 2);
  for (let i = 0; i < N / 2; i++) { const a = -2 * Math.PI * i / N; cos[i] = Math.cos(a); sin[i] = Math.sin(a); }
  return (fftCache[N] = {N, rev, cos, sin});
}
// In-place complex FFT (decimation-in-time) on parallel re/im arrays of length f.N.
function fft(re, im, f) {
  const N = f.N, rev = f.rev;
  for (let i = 0; i < N; i++) {
    const j = rev[i];
    if (j > i) { let t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
  }
  for (let len = 2; len <= N; len <<= 1) {
    const half = len >> 1, step = N / len;
    for (let i = 0; i < N; i += len) {
      for (let k = 0, idx = 0; k < half; k++, idx += step) {
        const c = f.cos[idx], s = f.sin[idx];
        const ar = re[i + k + half], ai = im[i + k + half];
        const tr = ar * c - ai * s, ti = ar * s + ai * c;
        re[i + k + half] = re[i + k] - tr; im[i + k + half] = im[i + k] - ti;
        re[i + k] += tr; im[i + k] += ti;
      }
    }
  }
}

// Hann window + its sum, cached. Bin amplitude = 2*|X|/sum(window), so a full-scale sine reads 0 dB.
const sgWin = {};
function hann(N) {
  if (sgWin[N]) return sgWin[N];
  const w = new Float32Array(N);
  let sum = 0;
  for (let i = 0; i < N; i++) { w[i] = 0.5 - 0.5 * Math.cos(2 * Math.PI * i / (N - 1)); sum += w[i]; }
  return (sgWin[N] = {w, sum});
}

// Each of SG_NBINS log-spaced display rows (20 Hz..Nyquist) maps to a linear FFT-bin range, reduced
// by peak-hold. Cached per (N, rate).
const sgBinMap = {};
function binMap(N) {
  const key = N + ':' + rate;
  if (sgBinMap[key]) return sgBinMap[key];
  const nyq = rate / 2, lo = SG_LOW_HZ, r = new Uint32Array(SG_NBINS * 2);
  for (let i = 0; i < SG_NBINS; i++) {
    const f0 = lo * Math.pow(nyq / lo, i / SG_NBINS);
    const f1 = lo * Math.pow(nyq / lo, (i + 1) / SG_NBINS);
    let k0 = Math.max(1, Math.floor(f0 * N / rate));
    let k1 = Math.max(k0 + 1, Math.ceil(f1 * N / rate));
    if (k1 > N / 2 + 1) k1 = N / 2 + 1;
    r[i * 2] = k0; r[i * 2 + 1] = k1;
  }
  return (sgBinMap[key] = r);
}

const sgScratch = {re: null, im: null};
// FFT one window of `src` at `off`, reduce to SG_NBINS log dB rows written at out[base..].
function sgColumn(src, off, out, base) {
  const N = sgFft, f = getFFT(N), win = hann(N), map = binMap(N);
  if (!sgScratch.re || sgScratch.re.length !== N) { sgScratch.re = new Float32Array(N); sgScratch.im = new Float32Array(N); }
  const re = sgScratch.re, im = sgScratch.im;
  for (let i = 0; i < N; i++) { re[i] = (src[off + i] || 0) * win.w[i]; im[i] = 0; }
  fft(re, im, f);
  const norm = 2 / win.sum;
  for (let i = 0; i < SG_NBINS; i++) {
    const k0 = map[i * 2], k1 = map[i * 2 + 1];
    let p = 0;
    for (let k = k0; k < k1; k++) { const m = re[k] * re[k] + im[k] * im[k]; if (m > p) p = m; }
    const amp = Math.sqrt(p) * norm;
    out[base + i] = amp > 1e-9 ? 20 * Math.log10(amp) : -120;
  }
}

// A handful of anchor stops per map, interpolated to a 256-entry RGB LUT (no libraries).
const CMAPS = {
  magma: [[0,0,4],[28,16,68],[79,18,123],[129,37,129],[181,54,122],[229,80,100],[251,135,97],[254,194,135],[252,253,191]],
  inferno: [[0,0,4],[31,12,72],[85,15,109],[136,34,106],[186,54,85],[227,89,51],[249,140,10],[249,201,50],[252,255,164]],
  viridis: [[68,1,84],[70,50,127],[54,92,141],[39,127,142],[31,161,135],[74,194,109],[159,218,58],[253,231,37]],
  grey: [[0,0,0],[255,255,255]],
};
function buildColormap(name) {
  const stops = CMAPS[name] || CMAPS.magma, lut = new Uint8Array(256 * 3);
  for (let i = 0; i < 256; i++) {
    const t = i / 255 * (stops.length - 1), a = Math.min(stops.length - 1, Math.floor(t)), b = Math.min(stops.length - 1, a + 1), fr = t - a;
    for (let c = 0; c < 3; c++) lut[i * 3 + c] = Math.round(stops[a][c] + (stops[b][c] - stops[a][c]) * fr);
  }
  return lut;
}
let cmapLut = buildColormap(sgMap);

// Paint sc.db (col-major, row 0 = low freq) into an offscreen canvas ncols x SG_NBINS, top = high.
function paintSpectrogram(sc) {
  const off = sc.off || (sc.off = document.createElement('canvas'));
  off.width = sc.ncols; off.height = SG_NBINS;
  const g = off.getContext('2d'), img = g.createImageData(sc.ncols, SG_NBINS), d = img.data;
  const floor = sgFloorDb, span = -floor;
  for (let x = 0; x < sc.ncols; x++) {
    const cb = x * SG_NBINS;
    for (let y = 0; y < SG_NBINS; y++) {
      const db = sc.db[cb + (SG_NBINS - 1 - y)];
      let t = (db - floor) / span; t = t < 0 ? 0 : t > 1 ? 1 : t;
      const li = (t * 255) | 0, p = (y * sc.ncols + x) * 4;
      d[p] = cmapLut[li * 3]; d[p + 1] = cmapLut[li * 3 + 1]; d[p + 2] = cmapLut[li * 3 + 2]; d[p + 3] = 255;
    }
  }
  g.putImageData(img, 0, 0);
}

function recolorSpectrograms() {
  cmapLut = buildColormap(sgMap);
  for (const k of Object.keys(sgCache)) { const sc = sgCache[k]; if (sc && sc.db) paintSpectrogram(sc); }
  scopeDirty = true;
}

// Recompute every spectro lane for the current frozen view, debounced. Called wherever the frozen
// view or the lane modes change; clears the cache and bails when live.
function invalidateSpectrograms() {
  if (!srvFrozen()) { sgCache = {}; return; }
  clearTimeout(sgTimer);
  sgTimer = setTimeout(fetchSpectrograms, 150);
}

function fetchSpectrograms() {
  if (!srvFrozen()) { sgCache = {}; return; }
  clampFrozenView();
  const cap = state.capture;
  const chans = shownInputs().filter(i => laneMode[i] === 'spectro');
  for (const k of Object.keys(sgCache)) if (!chans.includes(Number(k))) delete sgCache[k];
  updateSgCtl();
  if (!chans.length) { scopeDirty = true; return; }

  const lo = Math.max(view.start, cap.valid_start);
  const hi = Math.min(view.start + view.len, cap.valid_start + cap.valid_len);
  const span = Math.floor(hi - lo), N = sgFft;
  if (span < N) { chans.forEach(ch => sgCache[ch] = {narrow: true}); scopeDirty = true; return; }

  const w = scopeCols();
  const seq = ++sgSeq;
  const contiguous = Math.ceil(span / RAWCAP) <= SG_BUDGET;
  chans.forEach(ch => contiguous ? fetchSgContig(ch, lo, span, N, w, seq)
                                 : fetchSgSparse(ch, lo, span, N, seq));
}

// Narrow span: pull [lo,lo+span) contiguously (<= SG_BUDGET raw requests), slide a dense STFT.
function fetchSgContig(ch, lo, span, N, w, seq) {
  const nchunks = Math.ceil(span / RAWCAP), reqs = [];
  for (let i = 0; i < nchunks; i++) {
    const s = lo + i * RAWCAP, l = Math.min(RAWCAP, lo + span - s);
    reqs.push(api(`/capture/window?ch=${ch}&start=${s}&len=${l}&cols=2048`).then(r => [s, r]).catch(() => null));
  }
  Promise.all(reqs).then(rs => {
    if (seq !== sgSeq) return;
    const buf = new Float32Array(span);
    let ok = false;
    for (const rr of rs) {
      if (!rr) continue;
      const [s, r] = rr;
      if (!r || !r.raw || !r.samples) continue;
      const at = s - lo;
      for (let i = 0; i < r.samples.length && at + i < span; i++) buf[at + i] = r.samples[i];
      ok = true;
    }
    if (!ok) { sgCache[ch] = {empty: true}; scopeDirty = true; return; }
    const ncols = Math.max(1, Math.min(w, span - N + 1));
    const hop = ncols > 1 ? (span - N) / (ncols - 1) : 0;
    const db = new Float32Array(ncols * SG_NBINS);
    for (let c = 0; c < ncols; c++) sgColumn(buf, Math.round(c * hop), db, c * SG_NBINS);
    const sc = {start: lo, len: span, ncols, nbins: SG_NBINS, db};
    paintSpectrogram(sc);
    sgCache[ch] = sc;
    scopeDirty = true;
  });
}

// Wide span: SG_BUDGET columns, one FFT window per column (coarser in time, still correct).
function fetchSgSparse(ch, lo, span, N, seq) {
  const ncols = SG_BUDGET, reqs = [];
  for (let c = 0; c < ncols; c++) {
    const s = lo + Math.round(c * (span - N) / (ncols - 1));
    reqs.push(api(`/capture/window?ch=${ch}&start=${s}&len=${N}&cols=2048`).then(r => [c, r]).catch(() => null));
  }
  Promise.all(reqs).then(rs => {
    if (seq !== sgSeq) return;
    const db = new Float32Array(ncols * SG_NBINS).fill(-120), tmp = new Float32Array(N);
    let ok = false;
    for (const rr of rs) {
      if (!rr) continue;
      const [c, r] = rr;
      if (!r || !r.raw || !r.samples) continue;
      for (let i = 0; i < N; i++) tmp[i] = r.samples[i] || 0;
      sgColumn(tmp, 0, db, c * SG_NBINS);
      ok = true;
    }
    if (!ok) { sgCache[ch] = {empty: true}; scopeDirty = true; return; }
    const sc = {start: lo, len: span, ncols, nbins: SG_NBINS, db};
    paintSpectrogram(sc);
    sgCache[ch] = sc;
    scopeDirty = true;
  });
}

function buildLanes() {
  $('lanes').innerHTML = inputEnabled.map((on, i) =>
    `<span class="lane${i === NIN_LOCAL ? ' net-first' : ''}" id="lanewrap${i}"${inputAvailable(i) ? '' : ' hidden'}>` +
    `<label><input type="checkbox" id="lane${i}" ${on ? 'checked' : ''}> ${inputLabel(i)}</label>` +
    `<button class="lm" id="lm${i}">wave</button></span>`).join('');
  inputEnabled.forEach((_, i) => {
    $('lane' + i).onchange = e => setInputEnabled(i, e.target.checked);
    $('lm' + i).onclick = () => toggleLaneMode(i);
  });
  syncLaneToggles();
  syncDelaySelects();
}

function toggleLaneMode(i) {
  laneMode[i] = laneMode[i] === 'spectro' ? 'wave' : 'spectro';
  saveLaneMode();
  if (laneMode[i] !== 'spectro') delete sgCache[i];
  syncLaneToggle(i);
  invalidateSpectrograms();
  scopeDirty = true;
}

// The toggle only bites while frozen; live, the lane always shows the envelope, so grey it out.
function syncLaneToggle(i) {
  const b = $('lm' + i);
  if (!b) return;
  b.textContent = laneMode[i] === 'spectro' ? 'spec' : 'wave';
  b.classList.toggle('on', laneMode[i] === 'spectro');
  b.disabled = !srvFrozen();
  b.title = srvFrozen() ? 'Show this lane as waveform or spectrogram'
    : 'Press Analyze first — the spectrogram reads the frozen buffer';
}

function syncLaneToggles() { inputEnabled.forEach((_, i) => syncLaneToggle(i)); updateSgCtl(); }

// The Spectrogram miniframe sits beside Wave and stays visible at all times — FFT / floor / colour
// are settings that take hold the moment a lane is switched to a spectrogram, so there is nothing
// to hide. (It used to appear only while frozen with a spectrogram lane active.)
function updateSgCtl() {}

function onEnvelope(buf) {
  const v = new DataView(buf);
  // Frame type 2 carries its own channel count. Type 1 was a fixed six channels wide; refusing it
  // outright beats reading a wider frame at the old stride and drawing convincing nonsense.
  if (v.getUint8(0) !== 2) return;
  const first = Number(v.getBigUint64(1, true));
  const n = v.getUint16(9, true);
  const nch = v.getUint8(11);
  for (let c = 0; c < n; c++) {
    const col = {sample: first + c * envColumnFrames, min: [], max: []};
    for (let ch = 0; ch < nch; ch++) {
      const off = 12 + (c * nch + ch) * 4;
      col.min.push(v.getInt16(off, true) / 32768);
      col.max.push(v.getInt16(off + 2, true) / 32768);
    }
    envCols.push(col);
  }
  if (envCols.length > ENV_KEEP) envCols.splice(0, envCols.length - ENV_KEEP);
  if (!srvFrozen() && !paused) scopeDirty = true;
}

// The view scrolls itself: an animation-frame loop eases toward the live edge instead of
// jumping whenever a WS batch happens to arrive (10 Hz batches lurch 100 ms each, and
// coalesced batches lurch harder).
function scopeTick() {
  if (tabActive('scope')) {
    if (!srvFrozen() && !paused && liveEdge() !== null) {
      const target = liveEdge() - view.len;
      const d = target - view.start;
      if (d !== 0) {
        view.start = Math.abs(d) < envColumnFrames ? target : view.start + d * 0.25;
        scopeDirty = true;
      }
    }
    if (playHead) scopeDirty = true;   // the playhead moves every frame
    if (scopeDirty) { scopeDirty = false; drawScope(); }
  }
  requestAnimationFrame(scopeTick);
}

// The frozen trace is drawn icy blue, not the live green, so a held snapshot never looks like the
// running signal. The dim variant is the provisional 5 ms envelope shown until the sharp window lands.
const WAVE_LIVE = '#3ecf8e';
const WAVE_FROZEN = '#5ac8fa';
const WAVE_FROZEN_DIM = '#2f6d8a';

function drawScope() {
  const cv = $('scopecanvas');
  const w = cv.clientWidth;
  if (!w) return;
  if (cv.width !== w) cv.width = w;
  const h = cv.height;
  const g = cv.getContext('2d');

  g.fillStyle = '#0e1014';
  g.fillRect(0, 0, w, h);

  const shown = shownInputs();
  if (!shown.length) return;
  const lh = h / shown.length;
  const x0 = view.start, x1 = view.start + view.len;
  const toX = s => (s - x0) / view.len * w;

  g.font = '11px ui-monospace, monospace';

  // One lane's envelope columns, clipped to an absolute [lo, hi) range. This is the live view's
  // picture, and also the provisional one while frozen: the snapshot and the columns are the same
  // audio, so freezing can show the columns immediately and sharpen when the windows land.
  const drawEnvLane = (ch, yOf, lo, hi) => {
    let any = false;
    g.beginPath();
    for (const col of envCols) {
      if (col.sample < x0 - envColumnFrames || col.sample > x1) continue;
      if (col.sample < lo || col.sample >= hi) continue;
      const x = toX(col.sample);
      g.moveTo(x, yOf(col.min[ch]));
      g.lineTo(x, yOf(col.max[ch]));
      any = true;
    }
    g.stroke();
    return any;
  };

  // Below a few columns per screen an envelope column is wider than the feature you are looking
  // at, so the preview would be a lie; at that zoom we wait for the real samples instead.
  const envUsable = view.len >= 8 * envColumnFrames;
  let provisional = false;
  const wave = srvFrozen() ? WAVE_FROZEN : WAVE_LIVE;

  shown.forEach((ch, row) => {
    const top = row * lh, mid = top + lh / 2;
    // The zero line stays dim; the separator above each channel is brighter, so the split between
    // channels reads clearly.
    g.strokeStyle = '#2c313b';
    g.beginPath(); g.moveTo(0, mid); g.lineTo(w, mid); g.stroke();
    g.strokeStyle = '#4b5563';
    g.beginPath(); g.moveTo(0, top); g.lineTo(w, top); g.stroke();

    g.fillStyle = '#8b93a3';
    g.fillText(inputText(ch), 6, top + 14);

    g.strokeStyle = wave;
    let drew = false;
    const half = lh / 2 - 6;
    const yOf = s => mid - Math.max(-1, Math.min(1, s * vzoom)) * half;

    if (srvFrozen() && laneMode[ch] === 'spectro') {
      const sc = sgCache[ch];
      if (sc && sc.off) {
        g.imageSmoothingEnabled = true;
        const dx = toX(sc.start), dw = toX(sc.start + sc.len) - dx;
        g.drawImage(sc.off, 0, 0, sc.ncols, sc.nbins, dx, top, dw, lh);
        g.fillStyle = '#cdd3de';
        g.fillText(inputText(ch), 6, top + 14);
        drew = true;
      } else {
        g.fillStyle = '#8b93a3';
        g.fillText(sc && sc.narrow ? 'zoom out for the spectrogram'
                 : sc && sc.empty ? 'outside the frozen range'
                 : 'computing spectrogram…', w / 2 - 60, mid);
      }
    } else if (srvFrozen()) {
      const cap = state.capture;
      const win = winCache[ch];
      // A cached window is only useful if it still overlaps the view — after a pan it may sit
      // entirely off-screen, and drawing nothing at all would look like a hang.
      const has = win && (win.raw ? win.samples.length : win.min.length);
      const covers = has && win.start < x1 && win.start + win.len > x0;

      if (covers && win.raw) {
        // Raw samples: a line through every sample, plus a dot per sample once they are far
        // enough apart to point a cursor at individually.
        const pxPer = w / view.len;
        g.beginPath();
        for (let i = 0; i < win.samples.length; i++) {
          const x = toX(win.start + i);
          const y = yOf(win.samples[i]);
          i ? g.lineTo(x, y) : g.moveTo(x, y);
        }
        g.stroke();
        if (pxPer >= 5) {
          g.fillStyle = wave;
          for (let i = 0; i < win.samples.length; i++) {
            g.fillRect(toX(win.start + i) - 1.5, yOf(win.samples[i]) - 1.5, 3, 3);
          }
        }
        drew = true;
      } else if (covers) {
        const colLen = win.len / win.min.length;
        g.beginPath();
        for (let i = 0; i < win.min.length; i++) {
          const x = toX(win.start + i * colLen);
          g.moveTo(x, yOf(win.min[i]));
          g.lineTo(x, yOf(win.max[i]));
        }
        g.stroke();
        drew = true;
      } else if (envUsable) {
        // Nothing fetched for this region yet. Draw the envelope columns, dimmed and clipped to
        // what the snapshot actually holds, so the freeze is instant and the trace only sharpens.
        g.strokeStyle = WAVE_FROZEN_DIM;
        drew = drawEnvLane(ch, yOf, cap.valid_start, cap.valid_start + cap.valid_len);
        g.strokeStyle = wave;
        provisional = provisional || drew;
      }
      if (!drew) {
        g.fillStyle = '#8b93a3';
        g.fillText(has ? 'outside the frozen range' : 'loading…', w / 2 - 40, mid);
      }
    } else {
      drawEnvLane(ch, yOf, -Infinity, Infinity);
    }
  });

  if (provisional) {
    g.fillStyle = '#8b93a3';
    g.fillText('5 ms preview — loading samples…', 6, h - 6);
  }

  // Ruler overlay, opt-in (replacing the old ping-emission markers): a time graticule with units
  // across every lane, plus — on a spectrogram lane — a log-frequency graticule with its own units.
  // A gridded scale reads intervals far better than bare markers. Drawn over the lanes (the
  // spectrogram image is opaque) with dim lines and label chips so it stays legible on either.
  if ($('showruler').checked) {
    const chip = (text, tx, ty, right) => {
      const tw = g.measureText(text).width;
      const lx = right ? tx - tw : tx;
      g.fillStyle = 'rgba(14,16,20,0.66)';
      g.fillRect(lx - 2, ty - 10, tw + 4, 13);
      g.fillStyle = '#aeb6c4';
      g.fillText(text, lx, ty);
    };
    g.lineWidth = 1;
    g.strokeStyle = 'rgba(139,147,163,0.22)';

    // Vertical time gridlines, anchored at the left edge (0) so the labels are small offsets.
    const divs = Math.max(4, Math.min(12, Math.round(w / 90)));
    const stepSec = niceStep((view.len / rate) / divs);
    const stepN = stepSec * rate;
    for (let k = 0, s = x0; s <= x1; k++, s = x0 + k * stepN) {
      const x = toX(s);
      g.beginPath(); g.moveTo(x, 0); g.lineTo(x, h); g.stroke();
    }

    // Horizontal frequency gridlines on spectrogram lanes (Y is the same log axis as the hover
    // readout: SG_LOW_HZ at the bottom, Nyquist at the top).
    if (srvFrozen()) {
      const nyq = rate / 2, span = Math.log(nyq / SG_LOW_HZ);
      shown.forEach((ch, row) => {
        if (laneMode[ch] !== 'spectro' || !(sgCache[ch] && sgCache[ch].off)) return;
        const top = row * lh;
        // Log spacing crowds the decade lines near the top; draw every gridline but drop a label
        // that would collide with the last one placed. Walk high freq -> low (top -> bottom, so y
        // grows) and keep a label only once it clears the previous one by ~a line height.
        let lastLabelY = -Infinity;
        for (let i = FREQ_TICKS.length - 1; i >= 0; i--) {
          const f = FREQ_TICKS[i];
          if (f <= SG_LOW_HZ || f >= nyq) continue;
          const y = top + (1 - Math.log(f / SG_LOW_HZ) / span) * lh;
          g.beginPath(); g.moveTo(0, y); g.lineTo(w, y); g.stroke();
          if (y - lastLabelY >= 13) { chip(fmtHz(f), w - 5, y - 2, true); lastLabelY = y; }
        }
      });
    }

    // Time labels last, so every chip sits above the gridlines.
    for (let k = 0, s = x0; s <= x1; k++, s = x0 + k * stepN) {
      chip(fmtTime(k * stepSec), toX(s) + 3, h - 4, false);
    }
  }

  // Ping emission markers, opt-in and independent of the ruler: a vertical line at each ping's
  // emission sample. With a short interval they stripe the whole view and bury the waveform, and
  // when you are not measuring delay they mean nothing — so it is off by default.
  if ($('showpings').checked) {
    g.lineWidth = 1;
    g.strokeStyle = 'rgba(245,166,35,0.7)';
    for (const p of pings) {
      if (p.sample < x0 || p.sample > x1) continue;
      const x = toX(p.sample);
      g.beginPath(); g.moveTo(x, 0); g.lineTo(x, h); g.stroke();
    }

    const a = parseInt($('xa').value, 10), b = parseInt($('xb').value, 10);
    g.font = '11px ui-monospace, monospace';
    g.textAlign = 'left';

    // Per-ping delay for the selected IN a → IN b pair, printed under the wave beneath each marker
    // (decimated by labelablePings so two chips never overlap). Frozen only — measurePingDelays has
    // nothing to correlate live. A pending reading shows '…', a failed one '—', and a low-confidence
    // one (a rival correlation peak nearly as tall) is dimmed and flagged '?'.
    if (srvFrozen() && a && b) {
      const gen = pingGen();
      // Chips are drawn left→right and never allowed to overlap the previous one: the rightmost
      // marker's chip is clamped left to stay on-screen, and if that clamp would land it on its
      // neighbour it is dropped instead (the edge ping is the least trustworthy anyway).
      let lastRight = -Infinity;
      const chip = (lines, cx, color) => {
        let tw = 0;
        for (const ln of lines) tw = Math.max(tw, g.measureText(ln).width);
        let lx = cx + 3;
        if (lx + tw > w) lx = w - tw - 1;              // keep the rightmost chip on-screen
        if (lx - 2 < lastRight) return;                // would collide with the previous chip: skip
        lastRight = lx + tw + 4;
        const base = h - 4 - (lines.length - 1) * 12;  // stack upward from the bottom edge
        g.fillStyle = 'rgba(14,16,20,0.72)';
        g.fillRect(lx - 2, base - 10, tw + 4, lines.length * 12 + 2);
        g.fillStyle = color;
        lines.forEach((ln, i) => g.fillText(ln, lx, base + i * 12));
      };
      for (const lp of labelablePings(w)) {
        const d = pingDelays.get(pingDelayKey(lp.sample, a, b, gen));
        if (d === undefined || d === 'pending') { chip(['…'], lp.x, '#8b93a3'); continue; }
        // A failed request, or a peak too weak to be a real arrival (a ping with nothing captured
        // on this pair), reads as a muted dash rather than a made-up lag.
        if (d === 'fail' || d.peak < PING_MIN_PEAK) { chip(['—'], lp.x, '#8b93a3'); continue; }
        const low = d.confidence < 2;   // a rival correlation peak nearly as tall — cycle-slip risk
        chip([`${d.lag_samples} smp`, `${d.lag_ms.toFixed(2)} ms${low ? ' ?' : ''}`],
             lp.x, low ? '#8b93a3' : '#f5a623');
      }
    }

    // A caption naming the pair the chips belong to (and, live, why there are no numbers yet). Top
    // right, clear of the lane labels (top left) and the delay chips (along the bottom).
    if (a && b) {
      const pair = `${inputText(a - 1)} → ${inputText(b - 1)}`;
      const cap = srvFrozen() ? `Δ ${pair}` : `Δ ${pair} — Analyze to measure`;
      g.textAlign = 'right';
      const tw = g.measureText(cap).width;
      g.fillStyle = 'rgba(14,16,20,0.72)';
      g.fillRect(w - tw - 8, 2, tw + 8, 15);
      g.fillStyle = srvFrozen() ? '#f5a623' : '#8b93a3';
      g.fillText(cap, w - 4, 13);
      g.textAlign = 'left';
    }
  }

  const cursor = (s, color, label) => {
    if (s === null || s < x0 || s > x1) return;
    const x = toX(s);
    g.strokeStyle = color;
    g.beginPath(); g.moveTo(x, 0); g.lineTo(x, h); g.stroke();
    g.fillStyle = color;
    g.fillText(label, x + 3, 12);
  };
  cursor(cursorA, '#4da3ff', 'A');
  cursor(cursorB, '#ef5b5b', 'B');
  cursor(playheadSample(), WAVE_LIVE, '\u25B6');

  updateCursorReadout();
  updateZoomLabel();
  updateBufLabel();
}

// The delta has its own slot and is never concatenated into cursor B's. As part of B's string it
// swung that field from one character to forty, and B's width was what decided where the toolbar
// wrapped. drawScope calls this every animation frame, so unchanged cursors write nothing.
let curKey = null;

function updateCursorReadout() {
  const key = cursorA + '/' + cursorB;
  if (key === curKey) return;
  curKey = key;

  $('curA').textContent = cursorA === null ? '—' : cursorA;
  $('curB').textContent = cursorB === null ? '—' : cursorB;

  const el = $('curD');
  if (cursorA === null || cursorB === null) {
    el.textContent = '—';
    el.title = '';
    return;
  }
  const d = cursorB - cursorA;
  el.textContent = `${d} sa · ${(d / rate * 1000).toFixed(3)} ms`;
  el.title = el.textContent;
}

// How much time the whole canvas width is showing — the one number that says how far in or out
// you are zoomed. Keyed on view.len so drawScope can call it every frame and it writes only on
// an actual zoom, never on a pan.
let zoomKey = null;

function fmtSpan(samples) {
  const sec = samples / rate;
  if (sec >= 1) return sec.toFixed(2) + ' s';
  if (sec >= 0.001) return (sec * 1000).toFixed(sec >= 0.1 ? 1 : 2) + ' ms';
  return Math.round(sec * 1e6) + ' µs';
}

// The smallest "nice" tick step (1/2/5 x 10^n) at or above x — gives the ruler round gridline spacing.
function niceStep(x) {
  const p = Math.pow(10, Math.floor(Math.log10(x)));
  const n = x / p;
  return (n <= 1 ? 1 : n <= 2 ? 2 : n <= 5 ? 5 : 10) * p;
}

// A ruler tick's time offset (seconds), shown in the unit that reads cleanly. Step is always a nice
// number, so the trimmed values stay round (0, 2 ms, 500 µs, 1 s).
function fmtTime(sec) {
  if (!sec) return '0';
  const a = Math.abs(sec);
  if (a >= 1) return +sec.toFixed(3) + ' s';
  if (a >= 1e-3) return +(sec * 1e3).toFixed(3) + ' ms';
  return +(sec * 1e6).toFixed(1) + ' µs';
}

function fmtHz(hz) {
  return hz >= 1000 ? +(hz / 1000).toFixed(hz % 1000 ? 1 : 0) + ' kHz' : Math.round(hz) + ' Hz';
}

function updateZoomLabel() {
  const el = $('zoomlevel');
  if (!el || view.len === zoomKey) return;
  zoomKey = view.len;
  el.textContent = fmtSpan(view.len);
  el.title = `${view.len} samples across the view`;
}

function setVZoom(v) {
  vzoom = Math.max(VZOOM_MIN, Math.min(VZOOM_MAX, v));
  updateVZoomLabel();
  scopeDirty = true;
}
function updateVZoomLabel() {
  const el = $('vzoomlevel');
  if (el) el.textContent = vzoom + '×';
}

// How much live history is held, so zooming out past it is visibly the buffer's edge, not a bug.
// The client backfills the server's 60 s on connect and grows toward MAX_SPAN_S while the page
// stays open. Keyed on the rounded seconds so it writes only when the number moves, not per frame.
let bufKey = null;
function updateBufLabel() {
  const el = $('buflevel');
  if (!el) return;
  const secs = envCols.length >= 2 ? (liveEdge() - envCols[0].sample) / rate : 0;
  const shown = secs >= 1 ? Math.round(secs) + ' s'
    : secs > 0 ? Math.round(secs * 1000) + ' ms' : '—';
  if (shown === bufKey) return;
  bufKey = shown;
  el.textContent = shown;
  el.title = `${envCols.length} live envelope columns held (max ${ENV_KEEP})`;
}

function initScope() {
  const cv = $('scopecanvas');
  const sampleAtX = clientX => {
    const r = cv.getBoundingClientRect();
    return Math.round(view.start + (clientX - r.left) / r.width * view.len);
  };
  const sampleAt = e => sampleAtX(e.clientX);

  // Cursor A is set on release of a click that did not become a pan — see the drag block below.
  // Right-click sets B; the Clear cursors button clears both.
  cv.addEventListener('contextmenu', e => { e.preventDefault(); cursorB = sampleAt(e); scopeDirty = true; });

  // The shared tail of every zoom: clamp the span, place the view, keep-paused follow logic,
  // the min/max-columns hint, and the frozen-window refetch. The wheel pins the sample under
  // the pointer; the buttons pin the live edge or the centre.
  const applyZoom = (len, startOf) => {
    len = Math.max(32, Math.min(MAX_SPAN_S * rate, len));
    view.start = startOf(len);
    view.len = len;
    if (!srvFrozen()) {
      updateFollow(true);
      if (len < envColumnFrames * 8) {
        scopeMsg('The live view is 5 ms min/max columns — press Analyze to zoom down to samples.');
      }
    }
    invalidateWindows();
    scopeDirty = true;
  };

  cv.addEventListener('wheel', e => {
    e.preventDefault();
    const at = sampleAt(e);
    const f = e.deltaY > 0 ? 1.25 : 0.8;
    // keep the sample under the pointer pinned
    applyZoom(Math.round(view.len * f), len => Math.round(at - (at - view.start) * (len / view.len)));
  }, {passive: false});

  // Pointer-driven pan / tap / pinch, unified across mouse, touch and pen. Touch is direction-gated:
  // a horizontal drag pans, a vertical drag is left to the browser to scroll the page (#scopecanvas
  // sets touch-action:pan-y). Without that split, any drag on the tall canvas panned the waveform
  // and the page could never be scrolled from it. Two pointers pinch to zoom, pinning the sample
  // under the gesture midpoint. A press with no travel sets cursor A (decided on release, because a
  // drag also ends in a 'click'). setPointerCapture is taken only once a drag commits to panning, so
  // it never steals a gesture the browser wants for scrolling.
  const pointers = new Map();   // active pointerId -> {x, y}
  let drag = null;              // {x, y, start, moved, axis} — axis: null (deciding) | 'x' | 'scroll'
  let pinch = null;             // {dist} while two pointers zoom
  const distOf = p => Math.hypot(p[0].x - p[1].x, p[0].y - p[1].y);

  cv.addEventListener('pointerdown', e => {
    if (e.pointerType === 'mouse' && e.button !== 0) return;   // right button is cursor B (contextmenu)
    pointers.set(e.pointerId, {x: e.clientX, y: e.clientY});
    if (pointers.size >= 2) {
      drag = null;
      for (const id of pointers.keys()) { try { cv.setPointerCapture(id); } catch (_) { /* not active */ } }
      pinch = {dist: distOf([...pointers.values()])};
    } else {
      // Mouse commits to panning at once; touch stays undecided until it travels far enough to tell
      // a horizontal pan from a vertical page-scroll.
      drag = {x: e.clientX, y: e.clientY, start: view.start, moved: false,
              axis: e.pointerType === 'mouse' ? 'x' : null};
      if (e.pointerType === 'mouse') { try { cv.setPointerCapture(e.pointerId); } catch (_) {} }
    }
  });

  cv.addEventListener('pointermove', e => {
    const p = pointers.get(e.pointerId);
    if (!p) return;
    p.x = e.clientX; p.y = e.clientY;
    if (pinch && pointers.size >= 2) {
      const pts = [...pointers.values()];
      const dist = distOf(pts);
      if (pinch.dist > 0 && dist > 0) {
        const at = sampleAtX((pts[0].x + pts[1].x) / 2);   // pin the sample under the midpoint
        applyZoom(Math.round(view.len * (pinch.dist / dist)),
                  len => Math.round(at - (at - view.start) * (len / view.len)));
      }
      pinch.dist = dist;
      return;
    }
    if (!drag) return;
    const dx = e.clientX - drag.x, dy = e.clientY - drag.y;
    if (drag.axis === null) {                     // touch: decide pan vs page-scroll once it moves
      if (Math.abs(dx) < 8 && Math.abs(dy) < 8) return;
      drag.axis = Math.abs(dx) > Math.abs(dy) ? 'x' : 'scroll';
      if (drag.axis === 'x') { try { cv.setPointerCapture(e.pointerId); } catch (_) {} }
    }
    if (drag.axis !== 'x') return;                // vertical drag: hands off to the browser to scroll
    drag.moved = true;
    const r = cv.getBoundingClientRect();
    view.start = Math.round(drag.start - dx / r.width * view.len);
    updateFollow();
    invalidateWindows();
    scopeDirty = true;
  });

  const endPointer = e => {
    if (!pointers.has(e.pointerId)) return;
    if (drag && !drag.moved && drag.axis !== 'scroll' && pointers.size === 1 &&
        (e.pointerType !== 'mouse' || e.button === 0)) {
      cursorA = sampleAt(e);
      scopeDirty = true;
    }
    pointers.delete(e.pointerId);
    if (pointers.size < 2) pinch = null;
    if (pointers.size === 0) {
      drag = null;
    } else {
      // A finger lifted mid-gesture: resume panning from a remaining pointer, flagged moved so its
      // eventual release can't drop a cursor.
      const [q] = [...pointers.values()];
      drag = {x: q.x, y: q.y, start: view.start, moved: true, axis: 'x'};
    }
  };
  cv.addEventListener('pointerup', endPointer);
  cv.addEventListener('pointercancel', endPointer);

  $('freeze').onclick = () => {
    if (srvFrozen()) {
      post('/capture/resume').then(() => {
        enterLive();
        clearResult();
        if (frozenReturnLen != null) { view.len = frozenReturnLen; frozenReturnLen = null; }
        if (liveEdge() !== null) view.start = liveEdge() - view.len;
      }).catch(e => scopeMsg(e.message));
    } else {
      frozenReturnLen = view.len;
      post('/capture/freeze').then(enterFrozen).catch(e => scopeMsg(e.message));
    }
  };

  $('clear').onclick = () => {
    const done = () => {
      enterLive();
      envCols = [];
      cursorA = cursorB = null;
      curKey = null;
      clearResult();
    };
    if (srvFrozen()) {
      post('/capture/resume').then(done).catch(e => scopeMsg(e.message));
    } else {
      done();
    }
  };

  $('clearcur').onclick = () => {
    cursorA = cursorB = null;
    curKey = null;
    scopeDirty = true;
  };

  // Zoom by a fixed factor. While following the live edge, keep that edge pinned so a zoom never
  // silently drops the view into history; otherwise pin the centre of what is on screen.
  const zoomView = factor => {
    applyZoom(Math.round(view.len * factor), len =>
      (!srvFrozen() && !paused && liveEdge() !== null)
        ? liveEdge() - len
        : Math.round(view.start + view.len / 2 - len / 2));
  };
  $('zoomin').onclick = () => zoomView(0.5);
  $('zoomout').onclick = () => zoomView(2);
  $('vzoomin').onclick = () => setVZoom(vzoom * 2);
  $('vzoomout').onclick = () => setVZoom(vzoom / 2);
  $('vzoomreset').onclick = () => setVZoom(1);
  updateVZoomLabel();
  $('zoomfit').onclick = () => {
    view.len = FIT_SPAN_S * rate;
    if (srvFrozen()) {
      view.start = state.capture.freeze_sample - view.len;
      invalidateWindows();
    } else if (liveEdge() !== null) {
      view.start = liveEdge() - view.len;
    }
    updateFollow();
    scopeDirty = true;
  };

  // Play resumes the live scroll and jumps to the live edge at the current zoom; Pause holds the
  // view where it is and latches it there. Frozen has no live scroll, so the button is disabled.
  $('playpause').onclick = () => {
    if (srvFrozen()) return;
    if (paused) {
      held = false;
      if (liveEdge() !== null) view.start = liveEdge() - view.len;
      updateFollow();
    } else {
      held = true;
      paused = true;
      setCapState('paused');
    }
    scopeDirty = true;
  };

  const playSel = $('playsrc');
  playSel.onchange = () => lsSet('play_src', playSel.value);
  syncPlaySelect();
  $('playcap').onclick = () => { if (playNode || playLoading) stopPlay(); else startPlay(); };
  $('playloop').onchange = e => { if (playNode) playNode.loop = e.target.checked; };

  $('showruler').onchange = () => { scopeDirty = true; };
  $('showpings').onchange = () => { scopeDirty = true; scheduleMeasurePings(); };

  // Changing the delay pair re-labels every ping for the new IN a → IN b; show '…' at once and
  // measure the new pair (cached readings for the old pair stay, so switching back is instant).
  const onPairChange = () => { scopeDirty = true; scheduleMeasurePings(); };
  $('xa').onchange = onPairChange;
  $('xb').onchange = onPairChange;

  $('measure').onclick = () => {
    if (!srvFrozen()) return;   // the button is disabled off a frozen snapshot; guard defensively
    // Both cursors set: measure the bracketed span. Otherwise fall back to the whole visible
    // window, so a quick Measure works without placing cursors first — clamped to the snapshot
    // bounds so a rounded view edge can never spill past [valid_start, valid_end).
    let lo, hi;
    if (cursorA !== null && cursorB !== null) {
      lo = Math.min(cursorA, cursorB);
      hi = Math.max(cursorA, cursorB);
    } else {
      const cap = state.capture;
      lo = Math.max(cap.valid_start, Math.round(view.start));
      hi = Math.min(cap.valid_start + cap.valid_len, Math.round(view.start + view.len));
    }
    const len = Math.max(1024, Math.min(1 << 19, hi - lo));
    const a = parseInt($('xa').value, 10);
    const b = parseInt($('xb').value, 10);
    scopeMsg('');

    post('/capture/xcorr', {ch_a: a - 1, ch_b: b - 1, start: lo, len})
      .then(r => {
        const el = $('xcorrout');
        $('delaybox').classList.add('on');
        // `confidence` is the winning correlation peak over its best rival, not a 0..1
        // probability: 1.0× means the runner-up is just as tall (ambiguous), > 3× is one clear
        // peak. Say so, so the ratio isn't misread as "100% sure".
        const c = r.confidence;
        const verdict = c >= 3 ? 'clear' : c < 2 ? 'ambiguous' : 'fair';
        const warn = c < 2
          ? ' <span class="muted">— low confidence: a rival peak is nearly as tall. Usually the stimulus repeats inside the window (bracket a single ping with the cursors) or is a continuous tone (use a ping instead).</span>'
          : '';
        el.innerHTML =
          `<strong>${inputLabel(a - 1)} &rarr; ${inputLabel(b - 1)}:</strong> ` +
          `<span class="mono">${r.lag_samples} samples = ${r.lag_ms.toFixed(3)} ms</span> ` +
          `<span class="muted">(peak ${c.toFixed(1)}&times; the next rival &mdash; ${verdict})</span>${warn}`;
        fitDelayResult();
      })
      .catch(e => scopeMsg(e.message));
  };

  // Spectrogram controls (shared by every spectro lane). FFT changes the analysis, so it refetches;
  // floor and colour only recolour the cached dB, no network.
  const fftSel = $('sgfft'), floorInp = $('sgfloor'), floorV = $('sgfloorv'), mapSel = $('sgmap');
  if (fftSel) {
    fftSel.value = String(sgFft);
    fftSel.onchange = e => {
      sgFft = parseInt(e.target.value, 10);
      lsSet('sg_fft', sgFft);
      invalidateSpectrograms();
    };
    floorInp.value = String(sgFloorDb);
    floorV.textContent = sgFloorDb + ' dB';
    floorInp.oninput = e => {
      sgFloorDb = parseInt(e.target.value, 10);
      floorV.textContent = sgFloorDb + ' dB';
      lsSet('sg_floor', sgFloorDb);
      recolorSpectrograms();
    };
    mapSel.value = sgMap;
    mapSel.onchange = e => {
      sgMap = e.target.value;
      lsSet('sg_map', sgMap);
      recolorSpectrograms();
    };
  }

  // Hover a spectro lane → frequency (log Y) and level from the cached dB. The scope canvas backing
  // store is 1:1 with CSS pixels (no devicePixelRatio), so the mouse Y maps straight onto a lane.
  cv.addEventListener('mousemove', e => {
    const el = $('sghover');
    if (!el) return;
    const shown = shownInputs();
    const r = cv.getBoundingClientRect();
    const lh = shown.length ? r.height / shown.length : 0;
    const row = lh ? Math.floor((e.clientY - r.top) / lh) : -1;
    const ch = row >= 0 && row < shown.length ? shown[row] : null;
    const sc = ch != null ? sgCache[ch] : null;
    if (!srvFrozen() || ch == null || laneMode[ch] !== 'spectro' || !sc || !sc.db) { el.textContent = '— Hz · — dBFS'; return; }
    const frac = Math.max(0, Math.min(1, 1 - ((e.clientY - r.top) - row * lh) / lh));
    const freq = SG_LOW_HZ * Math.pow((rate / 2) / SG_LOW_HZ, frac);
    const s = view.start + (e.clientX - r.left) / r.width * view.len;
    const col = Math.max(0, Math.min(sc.ncols - 1, Math.round((s - sc.start) / sc.len * (sc.ncols - 1))));
    const bin = Math.max(0, Math.min(SG_NBINS - 1, Math.round(frac * (SG_NBINS - 1))));
    const db = sc.db[col * SG_NBINS + bin];
    const fs = freq >= 1000 ? (freq / 1000).toFixed(2) + ' kHz' : Math.round(freq) + ' Hz';
    el.textContent = `${fs} · ${db.toFixed(1)} dBFS`;
  });
}

// ---------------------------------------------------------------- system

function fmtMB(kb) { return (kb / 1024).toFixed(0) + ' MB'; }

// Per-core bars + memory. Called on every 1 Hz system message, so it only touches the values,
// never the DOM structure, once the bars exist.
function renderHost(s) {
  const cores = s.cpu_cores || [];
  const host = $('cores');
  if (host.childElementCount !== cores.length) {
    host.innerHTML = cores.map((_, i) =>
      `<div class="corerow">
         <span class="corelabel mono">cpu${i}</span>
         <div class="corebar"><div class="corefill" id="corefill${i}"></div></div>
         <span class="coreval mono" id="coreval${i}"></span>
       </div>`).join('');
  }
  cores.forEach((v, i) => {
    const fill = $('corefill' + i);
    if (!fill) return;
    fill.style.width = Math.max(0, Math.min(100, v)).toFixed(1) + '%';
    fill.classList.toggle('hot', v >= 85);
    $('coreval' + i).textContent = v.toFixed(0) + '%';
  });

  const m = s.mem;
  if (m && m.total_kb) {
    const pct = (100 * m.used_kb / m.total_kb);
    $('mem').innerHTML =
      `<div class="corerow">
         <span class="corelabel mono">ram</span>
         <div class="corebar"><div class="corefill${pct >= 90 ? ' hot' : ''}"
              style="width:${pct.toFixed(1)}%"></div></div>
         <span class="coreval mono">${pct.toFixed(0)}%</span>
       </div>
       <p class="muted small">RAM ${fmtMB(m.used_kb)} used of ${fmtMB(m.total_kb)}, ${fmtMB(m.available_kb)} available</p>`;
  }
}

// The firmware's throttle register is the only place a sagging 5 V rail is visible at all —
// Linux cannot see it. Distinguish "happening now" from "happened earlier", because the second
// is a warning about the supply and the first is a reason to distrust the reading on screen.
function renderPower(t) {
  if (!t || !t.available) return;
  const now = t.under_voltage || t.throttled || t.freq_capped;
  const seen = t.under_voltage_seen || t.throttled_seen;
  const banner = $('powerbanner');
  banner.classList.toggle('hidden', !(now || seen));
  if (!(now || seen)) return;
  $('powertext').textContent = now
    ? 'Happening right now' + (t.throttled || t.freq_capped ? ' — the CPU is being throttled.' : '.')
    : 'It happened earlier; the supply is marginal.';
}

function buildSystem() {
  const e = state.engine, s = state.system;
  const syncWatch = state.limits.sync_watch !== false;
  const rows = [
    ['Engine card', e.backend === 'timer' ? 'none — a timer paces the engine' : e.device],
    ['Rate / format', `${e.rate} Hz, ${e.format}`],
    ['Period / buffer', `${e.period} frames x ${e.periods}`],
    ['Capture channels', e.capture_channels],
    ['Xruns', e.xruns],
    ['Timeline generation', e.generation],
    ...(syncWatch ? [['I2S sync errors', s.sync_errors]] : []),
    ['Captured samples', e.samples],
    ['Listen streams', s.listen_streams],
    ['CPU', s.cpu_pct.toFixed(1) + ' %'],
    ['Memory', s.mem && s.mem.total_kb
      ? `${fmtMB(s.mem.used_kb)} / ${fmtMB(s.mem.total_kb)} used`
      : 'n/a'],
    ['Temperature', s.temp_c < 0 ? 'n/a' : s.temp_c.toFixed(1) + ' °C'],
    ['Uptime', (s.uptime_s / 3600).toFixed(2) + ' h'],
    ['Hostname', s.hostname],
    ['Addresses', s.ips.join('<br>')],
    ['Saved config', s.has_saved_config ? 'yes (data partition)' : 'no (image defaults)'],
    ['Loopback offset', s.loopback_offset_samples + ' samples'],
  ];
  sinks.forEach(sink => {
    const h = sinkState[sink.k];
    if (!h) return;
    rows.push([sink.title, !h.enabled ? 'off'
      : `${esc(h.device)}, ${h.device_rate || h.sample_rate} Hz` + (h.format ? ` ${h.format}` : '') +
        (h.playing ? `, latency ${h.latency_ms.toFixed(1)} ms`
          : h.error ? ` — ${esc(h.error)}` : ', starting')]);
  });
  (state.sources || []).forEach(h => {
    rows.push([`${esc(h.label)} (input)`, h.capturing
      ? `${esc(h.device)}, ${h.device_rate} Hz ${h.format}, clock trim ${Math.round(h.trim_ppm)} ppm` +
        (h.xruns || h.late ? `, xruns ${h.xruns}, late ${h.late}` : '')
      : h.present === false ? 'unplugged' : h.error ? esc(h.error) : 'starting']);
  });
  if (e.last_error) rows.push(['Last error', e.last_error]);
  $('systable').innerHTML = rows.map(([k, v]) => `<tr><td>${k}</td><td>${v}</td></tr>`).join('');
  buildDevices();

  renderHost(s);
  renderPower(s.throttle);
  $('databanner').classList.toggle('hidden', s.data_persistent !== false);

  $('save').onclick = () => post('/config/save')
    .then(r => { $('cfgmsg').textContent = 'saved to ' + r.path; })
    .catch(e => { $('cfgmsg').textContent = e.message; });
  $('reset').onclick = () => {
    if (!confirm('Delete the saved settings? The next boot will use the image defaults.')) return;
    post('/config/reset')
      .then(() => { $('sysmsg').textContent = 'saved settings removed'; })
      .catch(e => { $('sysmsg').textContent = e.message; });
  };
  $('reboot').onclick = () => {
    if (!confirm('Reboot the device?')) return;
    post('/system/reboot')
      .then(() => { $('sysmsg').textContent = 'rebooting…'; })
      .catch(e => { $('sysmsg').textContent = e.message; });
  };
  $('shutdown').onclick = () => {
    if (!confirm('Shut the device down? It will have to be powered off and on again by hand.')) return;
    post('/system/shutdown')
      .then(() => {
        $('sysmsg').textContent = 'shutting down — wait for the green LED to stop blinking before pulling power';
      })
      .catch(e => { $('sysmsg').textContent = e.message; });
  };
}

// What the daemon found, as `aplay -l` / `arecord -l` would list it.
function buildDevices() {
  const devs = state.devices || [];
  const dir = d => [d.playback ? 'playback' : '', d.capture ? 'capture' : ''].filter(Boolean).join(' + ');
  const uses = d => {
    if (d.engine) return 'engine card';
    if (d.hidden) return 'not wired to anything on this board';
    const u = [];
    if (d.sink >= 0) u.push('output');
    if (d.input >= 0) {
      const last = d.input + (d.input_channels || 1) - 1;
      u.push(`input (${[...new Set([d.input, last])].map(inputLabel).join(' … ')})`);
    }
    if (d.note) u.push(esc(d.note));
    return u.join(', ') || '—';
  };
  $('devtable').innerHTML = devs.length
    ? '<tr><th>Device</th><th>ALSA</th><th>Direction</th><th>Used as</th></tr>' +
      devs.map(d => `<tr><td>${esc(d.label)}${d.usb ? ' <span class="pill">USB</span>' : ''}` +
        `<br><span class="muted small">${esc(d.card_name)}: ${esc(d.name)}</span></td>` +
        `<td class="mono small">${esc(d.alsa)}</td><td class="small">${dir(d)}</td>` +
        `<td class="small">${uses(d)}</td></tr>`).join('')
    : '<tr><td class="muted">none found</td></tr>';
}

// ---------------------------------------------------------------- telemetry

function onMeters(m) {
  for (let c = 0; c < NIN; c++) {
    if (!inputEnabled[c]) continue;   // disabled inputs keep their "off" placeholder
    const rms = $('rms' + c);
    if (!rms) continue;
    rms.style.width = dbToPct(m.rms_db[c]) + '%';
    $('pk' + c).style.left = dbToPct(m.peak_db[c]) + '%';
    $('rmsv' + c).textContent = `${fmtDb(m.rms_db[c])} dBFS`;
    $('pkv' + c).textContent = `pk ${fmtDb(m.peak_db[c])}`;
  }
}

function onSpectrum(msg) {
  // Text first, canvases second. Interleaving them makes every textContent write a layout the
  // next clientWidth read has to flush — one forced reflow per channel per message.
  for (const c of msg.channels) {
    if (!inputEnabled[c.ch]) continue;
    const t = $('tone' + c.ch);
    if (!t) continue;
    // An invalid tone renders a placeholder of the same width, never an empty string: a signal
    // sitting on the detector's threshold flips valid/invalid every frame, and an empty slot
    // would flicker with it.
    t.textContent = c.tone.valid ? `${pad(c.tone.freq_hz.toFixed(1), 7)} Hz` : `${pad('—', 7)} Hz`;
    $('thd' + c.ch).textContent =
      c.tone.valid ? `THD+N ${fmtThd(c.tone.thd_n_pct)}%` : `THD+N ${pad('—', 6)}%`;
  }
  for (const c of msg.channels) if (inputEnabled[c.ch]) ingestSpectrum(c.ch, c.bins);
}

function onSystem(s) {
  applyNetAvailability(s.net_active, s.net_connected);
  applyNetLinks(s.net);
  setText($('xruns'), `xruns ${s.xruns}`);
  setClass($('xruns'), 'pill ' + (s.xruns ? 'warn' : 'good'));
  setText($('cpu'), `cpu ${s.cpu_pct.toFixed(0)}%` + (s.temp_c > 0 ? ` · ${s.temp_c.toFixed(0)}°C` : ''));
  setText($('engine'), s.engine_running ? 'engine running' : 'engine stopped');
  setClass($('engine'), 'pill ' + (s.engine_running ? 'good' : 'bad'));
  $('syncbanner').classList.toggle('hidden', !s.sync_errors || state.limits.sync_watch === false);
  renderHost(s);
  renderPower(s.throttle);
  if ('bt_request' in s) renderBtRequest(s.bt_request);
  // A device came or went: fetch the state that says where it is, and build its sections.
  if ((Array.isArray(s.sinks) && sinkIds(s.sinks) !== sinkIds(state.sinks)) ||
      (Array.isArray(s.sources) && sourceIds(s.sources) !== sourceIds(state.sources))) {
    pollState();
    return;
  }
  (s.sinks || []).forEach(h => {
    const sink = sinks.find(k => k.id === h.id);
    if (!sink) return;
    renderSink(sink, Object.assign({}, sinkState[sink.k], h));
    // The layout changed somewhere else: fetch the routing for its channels.
    const was = sinkState[sink.k];
    if (h.layout && was && h.layout !== was.layout) {
      api(sink.path).then(r => applySink(sink, r)).catch(() => {});
    }
  });
}

// The single push feed carries every live visual: the waveform envelope, the spectrum, the meters
// and the system telemetry. The socket handle is hoisted so the header's Pause-feed toggle can
// close it to save bandwidth on a slow link; feedStopped gates the auto-reconnect so a deliberate
// close stays closed. The two REST polls are stopped alongside it. Listen audio rides its own
// per-channel sockets and is intentionally left running.
let feedWs = null;
let feedStopped = false;
let statePoll = null;   // 5 s /api/state poll handle
let pingPoll = null;    // 1 s /api/pings/recent poll handle

// A stalled link (a VPN dropping out for a few seconds) does not close the socket, so the pill
// would say "connected" over a page that has stopped moving. The daemon pushes at least a system
// message a second, so a quiet spell well past that is the link, and the pill says so.
const FEED_STALL_MS = 1600;
let feedLastMsg = 0;
let feedStalled = false;
setInterval(() => {
  const stalled = !!feedWs && feedWs.readyState === WebSocket.OPEN &&
                  performance.now() - feedLastMsg > FEED_STALL_MS;
  if (stalled === feedStalled) return;
  feedStalled = stalled;
  if (stalled) noteNetDrop();
  $('conn').textContent = stalled ? 'stalled' : 'connected';
  $('conn').className = stalled ? 'pill warn' : 'pill good';
  $('conn').title = stalled ? 'Nothing has arrived from the Sound Tester for a while: the network '
                              + 'link is stalled. The page catches up once it recovers.' : '';
}, 250);

function connect() {
  if (feedStopped) return;   // a queued reconnect must not reopen a feed the user paused
  if (feedWs) return;        // never run two sockets at once (e.g. a rapid re-toggle)
  const ws = new WebSocket(`ws://${location.host}/api/ws`);
  feedWs = ws;
  ws.binaryType = 'arraybuffer';

  ws.onopen = () => {
    feedLastMsg = performance.now();
    $('conn').textContent = 'connected';
    $('conn').className = 'pill good';
    sendTelemetryMask();   // re-apply the input mask after every (re)connect, incl. a daemon restart
  };
  ws.onclose = () => {
    feedWs = null;
    feedStalled = false;
    $('conn').title = '';
    if (feedStopped) {   // deliberately closed by the Pause-feed toggle — stay closed
      $('conn').textContent = 'paused';
      $('conn').className = 'pill warn';
      return;
    }
    $('conn').textContent = 'reconnecting';
    $('conn').className = 'pill bad';
    setTimeout(connect, 1000);
  };
  ws.onmessage = e => {
    feedLastMsg = performance.now();
    if (e.data instanceof ArrayBuffer) { onEnvelope(e.data); return; }
    const msg = JSON.parse(e.data);
    if (msg.type === 'meters') onMeters(msg);
    else if (msg.type === 'spectrum') onSpectrum(msg);
    else if (msg.type === 'system') onSystem(msg);
  };
}

// The 5 s /state poll: a browser or curl elsewhere may have frozen or resumed the shared capture,
// and it keeps the System table current. Extracted into a named function so it can be stopped and
// restarted with the push feed.
// One at a time: a device that comes or goes asks for one every second until it lands.
let statePending = false;
function pollState() {
  if (statePending) return;
  statePending = true;
  api('/state').then(s2 => {
    const wasFrozen = srvFrozen();
    state.capture = s2.capture;
    // Another browser (or curl) may have frozen or resumed the shared capture.
    if (srvFrozen() !== wasFrozen) {
      if (srvFrozen()) enterFrozen(s2.capture);
      else enterLive();
    }
    applyStructure(s2);
    buildSystem();
    syncInputLevels(s2.inputs);
    syncOutputCards(s2);
  }).catch(() => {}).finally(() => { statePending = false; });
  // Only while the panel is on screen — the same discipline refreshPings() uses, so a background
  // tab costs the daemon nothing.
  if (tabActive('net')) refreshNet();
}

// The engine's outputs follow the daemon like a sink's do (syncSinkCards): another browser, curl or
// a change this page sent that never arrived all leave a card showing a routing that is not
// playing. A control the operator is holding is left alone.
function syncOutputCards(s2) {
  if (!Array.isArray(s2.outputs)) return;
  if (s2.generators) state.generators = s2.generators;   // a ping source's value names the variant
  state.outputs = s2.outputs;
  const idle = x => x && document.activeElement !== x;
  s2.outputs.forEach(o => {
    const src = $('src' + o.ch), gain = $('gain' + o.ch), mute = $('mute' + o.ch);
    if (idle(src)) setAttr(src, 'value', sourceValue(o.source));
    if (idle(gain) && parseFloat(gain.value) !== o.gain_db) {
      gain.value = o.gain_db;
      setText($('gainv' + o.ch), o.gain_db.toFixed(1));
    }
    if (idle(mute)) setAttr(mute, 'checked', !!o.mute);
  });
  syncAllBox($('outputs'));
}

// Gain and mute are not ours alone: alsamixer on a sending machine drives the same two values
// through the control plugin, and a sender can take them out of play altogether. Follow all
// three, but never yank a control out from under a hand that is currently on it.
function syncInputLevels(inputs) {
  if (!Array.isArray(inputs)) return;
  inputs.forEach(i => {
    const g = $('igain' + i.ch);
    if (g && document.activeElement !== g && parseFloat(g.value) !== i.gain_db) {
      g.value = i.gain_db;
      setInputGainLabel(i.ch, i.gain_db);
    }
    const m = $('imute' + i.ch);
    if (m && document.activeElement !== m && m.checked !== !!i.mute) m.checked = !!i.mute;
    const dn = $('idn' + i.ch);
    if (dn && i.denoise && document.activeElement !== dn && dn.value !== i.denoise) dn.value = i.denoise;
    if (dn && i.denoise && dn.dataset.cur !== i.denoise) dn.dataset.cur = i.denoise;
    if (i.denoise) applyDenoiseDim(i.ch, i.denoise);
    applyInputBypass(i);  // after the two above, or restoring the label would undo what it says
  });
}
function startStatePoll() { if (!statePoll) statePoll = setInterval(pollState, 5000); }
function stopStatePoll() { clearInterval(statePoll); statePoll = null; }
function startPingPoll() { if (!pingPoll) pingPoll = setInterval(refreshPings, 1000); }
function stopPingPoll() { clearInterval(pingPoll); pingPoll = null; }

// The header Pause-feed toggle. Stopping closes the push feed and both polls to save bandwidth;
// Listen audio (its own sockets) keeps playing. The choice persists across reloads.
function setFeedStopped(stop) {
  feedStopped = stop;
  lsSet('feed_stopped', stop ? '1' : '0');
  updateFeedButton();
  if (stop) {
    $('conn').textContent = 'paused';
    $('conn').className = 'pill warn';
    if (feedWs) { try { feedWs.close(); } catch (e) { /* already gone */ } }
    stopStatePoll();
    stopPingPoll();
    syncBtPoll(null);
  } else {
    $('conn').textContent = 'connecting';
    $('conn').className = 'pill';
    connect();          // its onopen flips the pill to connected
    startStatePoll();
    startPingPoll();
    syncBtPoll(tabActive('bt') ? 'bt' : null);
  }
}

function updateFeedButton() {
  const b = $('feedtoggle');
  if (!b) return;
  b.textContent = feedStopped ? 'Resume feed' : 'Pause feed';
  b.classList.toggle('paused', feedStopped);
  b.title = feedStopped
    ? 'Live data feed paused to save bandwidth — click to resume. Listen audio is unaffected.'
    : 'Stop the live data feed (waveform, spectrum, meters, telemetry) to save bandwidth. Listen audio keeps playing.';
}

function initFeedToggle() {
  feedStopped = lsGet('feed_stopped') === '1';
  const b = $('feedtoggle');
  if (b) b.onclick = () => setFeedStopped(!feedStopped);
  updateFeedButton();
}

// The analyze/PCM buffer-length control. Shown only when the daemon advertises
// limits.capture_config (older daemons that predate POST /api/capture/config leave it hidden,
// same forward-compatible pattern as the input stream mask). Sets how many seconds of
// full-resolution PCM the device copies on the next Analyze; the reply echoes the clamped value.
function initBufLen() {
  const wrap = $('buflenwrap'), inp = $('buflen'), na = $('buflenna'), maxEl = $('buflenmax');
  if (!wrap || !inp) return;
  const supported = state.limits.capture_config && state.capture.analyze_frames !== undefined;
  wrap.hidden = !supported;
  if (na) na.hidden = supported;
  if (!supported) return;
  const maxS = Math.floor((state.limits.capture_max_frames || 0) / rate);
  inp.max = maxS;
  inp.value = (state.capture.analyze_frames / rate).toFixed(1);
  if (maxEl) maxEl.textContent = `(max ${maxS} s)`;
  inp.onchange = () => {
    const s = parseFloat(inp.value);
    if (!(s > 0)) { inp.value = (state.capture.analyze_frames / rate).toFixed(1); return; }
    post('/capture/config', {seconds: s})
      .then(r => {
        state.capture.analyze_frames = r.analyze_frames;
        inp.value = r.analyze_seconds.toFixed(1);   // reflect the clamp
        if (maxEl) maxEl.textContent = `(max ${Math.floor(r.max_seconds)} s · applies on next Analyze)`;
      })
      .catch(e => { if (maxEl) maxEl.textContent = e.message; });
  };
}

api('/state').then(s => {
  state = s;
  rate = s.engine.rate || 96000;
  envColumnFrames = s.limits.env_column_frames;
  if (s.limits.input_gain_max_db !== undefined) {
    gainMinDb = s.limits.input_gain_min_db;
    gainMaxDb = s.limits.input_gain_max_db;
  }
  opusRate = s.limits.opus_rate || 48000;
  opusAvailable = Array.isArray(s.limits.listen_codecs) &&
                  s.limits.listen_codecs.includes('opus') && !!OpusDecoderClass;
  listenBitrate = s.limits.listen_bitrate_kbps || 96;
  const savedCodec = lsGet('listen_codec');
  listenCodec = (savedCodec === 'opus' || savedCodec === 'pcm')
      ? savedCodec : (s.limits.listen_default_codec || 'pcm');
  if (listenCodec === 'opus' && !opusAvailable) listenCodec = 'pcm';
  view.len = FIT_SPAN_S * rate;

  // Channel counts come from the daemon: an older one reports neither and keeps the six-ADC
  // shape the constants above already assume.
  NIN = s.limits.inputs_total || s.inputs.length || 6;
  NIN_LOCAL = s.limits.inputs_local ?? NIN;
  applyInputMeta(s.inputs);
  applyDeviceGone(s.sources);
  for (let c = 0; c < NIN; c++) {
    if (!isNetInput(c)) continue;
    const inp = s.inputs[c];
    netAvailable[c - NET_BASE] = !inp || inp.active !== false;
  }
  loadLaneMode();

  initMonitorVolume();
  initMonitorLatency();
  initCodec();
  buildInputs();
  buildNet();
  buildOutputs();
  buildBt();
  bindGenerators();
  buildMap();
  $('mapcard').hidden = s.limits.channel_map === false;   // the TDM slots are the engine card's
  buildLanes();
  buildSystem();
  initScope();
  initBufLen();
  initFeedToggle();
  // The capture is shared and outlives a reload: pressing Analyze then reloading finds it
  // already frozen. Reflect that, AND load the snapshot — position the view over the frozen
  // range and fetch its windows. Without this the lanes sit on "loading…" forever, because on a
  // fresh load nothing else pulls the frozen data (the poll only fetches on a live→frozen
  // transition).
  if (srvFrozen()) {
    view.start = state.capture.freeze_sample - view.len;
    enterFrozen(state.capture);
  } else {
    setCapState('live');
    updatePlayPause();
  }
  clearResult();
  // Respect a persisted "feed paused" preference: open no socket and start no polls until resumed.
  if (feedStopped) {
    $('conn').textContent = 'paused';
    $('conn').className = 'pill warn';
  } else {
    connect();          // its onopen re-sends the input mask (no-op unless the daemon supports it)
    startStatePoll();
    startPingPoll();
    refreshPings();
  }
  // Everything is built and the feed state is known, so the restored tab can draw and start its
  // poll. Bluetooth's tab is known to be there or not by now: a #bt on a device without a radio
  // falls back to Inputs.
  openTab(tabFromHash());
  requestAnimationFrame(scopeTick);
  requestAnimationFrame(spectraTick);
}).catch(e => {
  document.body.insertAdjacentHTML('afterbegin',
    `<div class="banner">Cannot reach the daemon: ${e.message}</div>`);
});
