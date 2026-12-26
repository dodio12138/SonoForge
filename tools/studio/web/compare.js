// SonoForge Studio — real recording vs synthesis comparison.
//
// Both clips are rendered / trimmed by the server, loudness matched (same rms)
// and played sample-synchronously through two gain nodes, so switching A/B
// changes only what you hear, not where you are in the sound.
"use strict";

const $ = (id) => document.getElementById(id);
const css = (name) => getComputedStyle(document.documentElement).getPropertyValue(name).trim();

const state = {
  items: [],
  current: null,      // list entry
  data: null,         // /api/compare response
  buffers: null,      // {real, synth} AudioBuffer
  ctx: null,
  playing: null,      // {sources, gains, startedAt, offset, seq}
  side: "real",       // which one is audible
  raf: 0,
};

function setStatus(text, kind = "idle") {
  const el = $("status");
  el.textContent = text;
  el.className = `status ${kind}`;
}

async function api(path, body) {
  const res = await fetch(path, body ? { method: "POST", headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body) } : undefined);
  const data = await res.json();
  if (!res.ok || data.ok === false) throw new Error(data.error || `HTTP ${res.status}`);
  return data;
}

function scoreClass(s) {
  return s == null ? "" : s >= 65 ? "good" : s >= 50 ? "mid" : "low";
}

// ---------------------------------------------------------------- list
async function loadList() {
  state.items = await api("/api/compare/list");
  const box = $("cmp-items");
  box.textContent = "";
  for (const it of state.items) {
    const b = document.createElement("button");
    b.className = "cmp-item";
    b.disabled = !it.has_reference;
    b.title = it.has_reference ? t(it.description) : t("The recording {id} is not on this computer", { id: it.reference });
    b.innerHTML = `<span class="nm"></span><span class="cmp-badge ${scoreClass(it.score)}"></span><span class="sub"></span>`;
    b.querySelector(".nm").textContent = it.name;
    b.querySelector(".cmp-badge").textContent = it.score == null ? "—" :
      it.normalised == null ? it.score.toFixed(1) : `${it.score.toFixed(1)} · ${it.normalised.toFixed(0)}`;
    b.querySelector(".sub").textContent = `${it.reference}${it.segment === "first" ? ` · ${t("first hit")}` : ""}`;
    b.addEventListener("click", () => select(it));
    it.el = b;
    box.appendChild(b);
  }
  const scored = state.items.filter((i) => i.score != null);
  if (scored.length) {
    const mean = scored.reduce((a, i) => a + i.score, 0) / scored.length;
    $("cmp-mean").textContent = `${t("mean")} ${mean.toFixed(1)}`;
  }
  const wanted = decodeURIComponent(location.hash.slice(1));
  const first = state.items.find((i) => i.id === wanted && i.has_reference) || state.items.find((i) => i.has_reference);
  if (first) select(first);
}

// ---------------------------------------------------------------- select / fetch
async function select(item) {
  stop();
  state.current = item;
  for (const it of state.items) it.el.classList.toggle("active", it === item);
  history.replaceState(null, "", `#${encodeURIComponent(item.id)}`);
  $("cmp-title").textContent = item.name;
  $("cmp-desc").textContent = t(item.description || "");
  $("cmp-score").textContent = "…";
  $("cmp-error").hidden = true;
  setControls(false);
  setStatus(t("Rendering and measuring…"), "busy");
  try {
    const data = await api("/api/compare", { id: item.id });
    if (state.current !== item) return;
    state.data = data;
    state.ctx = state.ctx || new (window.AudioContext || window.webkitAudioContext)();
    const decode = (b64) => {
      const bin = atob(b64);
      const bytes = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      return state.ctx.decodeAudioData(bytes.buffer);
    };
    const [real, synth] = await Promise.all([decode(data.real_wav), decode(data.synth_wav)]);
    state.buffers = { real, synth };
    $("cmp-score").textContent = data.score.toFixed(1);
    $("cmp-norm").textContent = data.normalised == null ? "—" : data.normalised.toFixed(1);
    $("cmp-norm").className = scoreClass(data.normalised == null ? null : data.normalised - 15);
    $("cmp-score").className = `cmp-score-num ${scoreClass(data.score)}`;
    item.el.querySelector(".cmp-badge").textContent =
      data.normalised == null ? data.score.toFixed(1) : `${data.score.toFixed(1)} · ${data.normalised.toFixed(0)}`;
    item.el.querySelector(".cmp-badge").className = `cmp-badge ${scoreClass(data.score)}`;
    renderParts(data.parts);
    drawAll();
    setControls(true);
    setStatus(`${data.seconds.toFixed(2)} s · ${t("loudness matched")}`, "ok");
  } catch (err) {
    $("cmp-error").textContent = err.message;
    $("cmp-error").hidden = false;
    $("cmp-score").textContent = "—";
    setStatus(t("Error"), "err");
  }
}

function setControls(on) {
  for (const id of ["btn-play", "btn-a", "btn-b"]) $(id).disabled = !on;
}

function renderParts(parts) {
  const box = $("cmp-parts");
  box.textContent = "";
  const max = Math.max(0.5, ...parts.map((p) => p.loss));
  for (const p of [...parts].sort((a, b) => b.loss - a.loss)) {
    const row = document.createElement("div");
    row.className = "cmp-part";
    row.title = t("distance {a} × weight {b}", { a: p.distance, b: p.weight });
    row.innerHTML = `<span></span><div class="cmp-bar"><span></span></div><span class="v"></span>`;
    row.children[0].textContent = t(p.label);
    row.querySelector(".cmp-bar > span").style.width = `${(100 * p.loss) / max}%`;
    row.querySelector(".v").textContent = p.loss.toFixed(2);
    box.appendChild(row);
  }
}

// ---------------------------------------------------------------- playback
function play(offset = 0) {
  const ctx = state.ctx;
  if (!ctx || !state.buffers) return;
  ctx.resume();
  stop(false);
  const seq = $("chk-seq").checked;
  const loop = $("chk-loop").checked;
  const dur = state.buffers.real.duration;
  const t0 = ctx.currentTime + 0.03;
  const sources = {}, gains = {};
  for (const side of ["real", "synth"]) {
    const src = ctx.createBufferSource();
    src.buffer = state.buffers[side];
    const g = ctx.createGain();
    src.connect(g).connect(ctx.destination);
    sources[side] = src;
    gains[side] = g;
  }
  if (seq) {
    // A then B, each once (looping repeats the pair).
    gains.real.gain.value = 1;
    gains.synth.gain.value = 1;
    const gap = 0.35;
    sources.real.start(t0);
    sources.synth.start(t0 + dur + gap);
    state.playing = { sources, gains, startedAt: t0, offset: 0, seq: true, gap };
    sources.synth.onended = () => {
      if (state.playing && state.playing.sources === sources) loop ? play(0) : stop();
    };
  } else {
    for (const side of ["real", "synth"]) {
      gains[side].gain.value = side === state.side ? 1 : 0;
      sources[side].loop = loop;
      sources[side].start(t0, offset % dur);
    }
    state.playing = { sources, gains, startedAt: t0 - (offset % dur), offset, seq: false };
    sources.real.onended = () => {
      if (state.playing && state.playing.sources === sources) stop();
    };
  }
  $("btn-play").textContent = t("Stop");
  tick();
}

function stop(resetButton = true) {
  const p = state.playing;
  state.playing = null;
  if (p) for (const s of Object.values(p.sources)) { try { s.onended = null; s.stop(); } catch { /* not started */ } }
  cancelAnimationFrame(state.raf);
  if (resetButton) {
    $("btn-play").textContent = t("Play");
    drawWave(null);
  }
}

function setSide(side) {
  state.side = side;
  $("btn-a").classList.toggle("active", side === "real");
  $("btn-b").classList.toggle("active", side === "synth");
  const p = state.playing;
  if (p && !p.seq && state.ctx) {
    const t = state.ctx.currentTime;
    for (const s of ["real", "synth"]) {
      const g = p.gains[s].gain;
      g.cancelScheduledValues(t);
      g.setValueAtTime(g.value, t);
      g.linearRampToValueAtTime(s === side ? 1 : 0, t + 0.012);   // click-free switch
    }
  }
}

function position() {
  const p = state.playing;
  if (!p || !state.ctx || !state.buffers) return null;
  const dur = state.buffers.real.duration;
  let t = state.ctx.currentTime - p.startedAt;
  if (p.seq) {
    if (t < dur) return { t: Math.max(0, t), side: "real" };
    return { t: Math.min(dur, Math.max(0, t - dur - p.gap)), side: "synth" };
  }
  return { t: ((t % dur) + dur) % dur, side: state.side };
}

function tick() {
  drawWave(position());
  state.raf = requestAnimationFrame(tick);
}

// ---------------------------------------------------------------- drawing
function prep(canvas) {
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.height / (canvas._dpr || 1);
  canvas._dpr = dpr;
  canvas.width = Math.round(w * dpr);
  canvas.height = Math.round(h * dpr);
  canvas.style.height = `${h}px`;
  const g = canvas.getContext("2d");
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  g.font = `11px ${css("--font")}`;
  return { g, w, h };
}

function legend(g, w) {
  g.textAlign = "right";
  g.fillStyle = css("--real");
  g.fillText(`━ ${t("recording")}`, w - 52, 12);
  g.fillStyle = css("--synth");
  g.fillText(`━ ${t("synthesis")}`, w - 6, 12);
}

// Generic overlay line chart. xs: array of x values (or null = index), log: log-x.
function chart(canvas, series, { xs = null, log = false, yMin, yMax, xLabel, yLabel, xTicks = [], yStep = 10, bars = false }) {
  const { g, w, h } = prep(canvas);
  const L = 38, R = 8, T = 18, B = 20;
  const pw = w - L - R, ph = h - T - B;
  const n = Math.max(...series.map((s) => s.data.length));
  const X = xs || [...Array(n).keys()];
  const fx = log ? (v) => Math.log(v) : (v) => v;
  const x0 = fx(X[0]), x1 = fx(X[X.length - 1]) || 1;
  const px = (v) => L + ((fx(v) - x0) / (x1 - x0 || 1)) * pw;
  const py = (v) => T + (1 - (Math.min(yMax, Math.max(yMin, v)) - yMin) / (yMax - yMin)) * ph;
  g.strokeStyle = css("--grid");
  g.fillStyle = css("--muted");
  g.lineWidth = 1;
  g.textAlign = "right";
  for (let v = Math.ceil(yMin / yStep) * yStep; v <= yMax; v += yStep) {
    g.beginPath(); g.moveTo(L, py(v)); g.lineTo(w - R, py(v)); g.stroke();
    g.fillText(yLabel ? yLabel(v) : String(v), L - 4, py(v) + 4);
  }
  g.textAlign = "center";
  for (const v of xTicks) {
    g.beginPath(); g.moveTo(px(v), T); g.lineTo(px(v), T + ph); g.stroke();
    g.fillText(xLabel ? xLabel(v) : String(v), px(v), h - 5);
  }
  for (const s of series) {
    g.strokeStyle = s.color;
    g.fillStyle = s.color;
    g.lineWidth = 1.6;
    if (bars) {
      const bw = pw / n / 3;
      s.data.forEach((v, i) => {
        if (v == null) return;
        const x = L + (i + 0.5) * (pw / n) + (s.offset || 0) * bw - bw / 2;
        g.fillRect(x, py(v), bw, py(yMin) - py(v));
      });
      continue;
    }
    g.beginPath();
    let pen = false;
    s.data.forEach((v, i) => {
      if (v == null) { pen = false; return; }
      const x = px(X[i]), y = py(v);
      pen ? g.lineTo(x, y) : g.moveTo(x, y);
      pen = true;
    });
    g.stroke();
  }
  legend(g, w);
}

function niceTimeTicks(seconds) {
  const step = seconds > 3 ? 1 : seconds > 1.5 ? 0.5 : seconds > 0.6 ? 0.2 : seconds > 0.25 ? 0.1 : 0.05;
  const out = [];
  for (let t = 0; t <= seconds + 1e-9; t += step) out.push(+t.toFixed(3));
  return out;
}
const fmtS = (t) => (t >= 1 ? `${t}s` : `${Math.round(t * 1000)}ms`);
const fmtHz = (f) => (f >= 1000 ? `${f / 1000}k` : `${f}`);

function drawWave(pos) {
  const canvas = $("cv-wave");
  const { g, w, h } = prep(canvas);
  if (!state.buffers) return;
  const lanes = [["real", t("A Recording")], ["synth", t("B Synthesis")]];
  const lh = h / 2;
  lanes.forEach(([side, label], li) => {
    const buf = state.buffers[side];
    const a = buf.getChannelData(0), b = buf.numberOfChannels > 1 ? buf.getChannelData(1) : a;
    const mid = li * lh + lh / 2;
    const active = pos ? pos.side === side : state.side === side;
    g.fillStyle = css(side === "real" ? "--real" : "--synth");
    g.globalAlpha = active ? 0.95 : 0.35;
    const per = Math.max(1, Math.floor(a.length / w));
    for (let x = 0; x < w; x++) {
      let lo = 1, hi = -1;
      const s0 = Math.floor((x / w) * a.length);
      for (let i = s0; i < Math.min(a.length, s0 + per); i++) {
        const v = 0.5 * (a[i] + b[i]);
        if (v < lo) lo = v;
        if (v > hi) hi = v;
      }
      if (hi < lo) continue;
      g.fillRect(x, mid - hi * (lh / 2 - 6), 1, Math.max(1, (hi - lo) * (lh / 2 - 6)));
    }
    g.globalAlpha = 1;
    g.fillStyle = css("--muted");
    g.textAlign = "left";
    g.fillText(label, 6, li * lh + 13);
  });
  g.strokeStyle = css("--border");
  g.beginPath(); g.moveTo(0, lh); g.lineTo(w, lh); g.stroke();
  if (pos) {
    const x = (pos.t / state.buffers.real.duration) * w;
    g.strokeStyle = css("--text");
    g.lineWidth = 1.5;
    g.beginPath(); g.moveTo(x, 0); g.lineTo(x, h); g.stroke();
  }
}

function heat(v) {
  // -60..0 dB -> dark blue .. orange .. pale yellow
  const t = Math.max(0, Math.min(1, (v + 60) / 60));
  const stops = [[12, 14, 30], [40, 52, 120], [150, 60, 120], [240, 138, 60], [255, 236, 170]];
  const p = t * (stops.length - 1), i = Math.min(stops.length - 2, Math.floor(p)), f = p - i;
  const c = stops[i].map((a, k) => Math.round(a + (stops[i + 1][k] - a) * f));
  return `rgb(${c[0]},${c[1]},${c[2]})`;
}

function drawSgram() {
  const canvas = $("cv-sgram");
  const { g, w, h } = prep(canvas);
  const P = state.data.plots;
  const L = 38, gap = 16, lane = (h - gap - 16) / 2;
  const nb = P.band_hz.length;
  [["real", t("recording")], ["synth", t("synthesis")]].forEach(([side, label], li) => {
    const rows = P.bands[side];
    const n = rows.length;
    const y0 = li * (lane + gap);
    const cw = (w - L) / n, ch = lane / nb;
    for (let i = 0; i < n; i++) {
      for (let k = 0; k < nb; k++) {
        g.fillStyle = heat(rows[i][k]);
        g.fillRect(L + i * cw, y0 + lane - (k + 1) * ch, Math.ceil(cw), Math.ceil(ch));
      }
    }
    g.fillStyle = css("--muted");
    g.textAlign = "right";
    for (const f of [100, 1000, 10000]) {
      const k = P.band_hz.findIndex((c) => c >= f);
      if (k >= 0) g.fillText(fmtHz(f), L - 4, y0 + lane - (k + 0.5) * ch + 4);
    }
    g.textAlign = "left";
    g.fillStyle = css(side === "real" ? "--real" : "--synth");
    g.fillText(label, L + 4, y0 + 12);
  });
  g.fillStyle = css("--muted");
  g.textAlign = "center";
  const seconds = (P.bands.real.length * P.frame_ms) / 1000;
  for (const t of niceTimeTicks(seconds)) g.fillText(fmtS(t), L + (t / seconds) * (w - L), h - 3);
}

function drawAll() {
  if (!state.data) return;
  const P = state.data.plots;
  const real = css("--real"), synth = css("--synth");
  drawWave(position());
  const envT = P.envelope.real.map((_, i) => (i * P.envelope_ms) / 1000);
  chart($("cv-env"), [{ data: P.envelope.real, color: real }, { data: P.envelope.synth, color: synth }],
    { xs: envT, yMin: -70, yMax: 0, xTicks: niceTimeTicks(envT[envT.length - 1]), xLabel: fmtS });
  chart($("cv-spec"), [{ data: P.spectrum.real, color: real }, { data: P.spectrum.synth, color: synth }],
    { xs: P.band_hz, log: true, yMin: -60, yMax: 0, xTicks: [100, 300, 1000, 3000, 10000], xLabel: fmtHz });
  const cT = P.centroid_hz.real.map((_, i) => (i * P.frame_ms) / 1000);
  chart($("cv-cent"), [{ data: P.centroid_hz.real.map(Math.log2), color: real },
    { data: P.centroid_hz.synth.map(Math.log2), color: synth }],
  { xs: cT, yMin: 6.6, yMax: 14.2, yStep: 1, yLabel: (v) => fmtHz([125, 250, 500, 1000, 2000, 4000, 8000, 16000][v - 7] || ""),
    xTicks: niceTimeTicks(cT[cT.length - 1]), xLabel: fmtS });
  const aT = P.attack_env.real.map((_, i) => i);
  chart($("cv-attack"), [{ data: P.attack_env.real, color: real }, { data: P.attack_env.synth, color: synth }],
    { xs: aT, yMin: -40, yMax: 0, xTicks: [0, 5, 10, 15, 20, 25], xLabel: (v) => `${v}ms` });
  if (P.stereo.real.length) {
    chart($("cv-stereo"), [{ data: P.stereo.real, color: real, offset: -0.6 }, { data: P.stereo.synth, color: synth, offset: 0.6 }],
      { bars: true, yMin: -30, yMax: 6, yStep: 6 });
    const g = $("cv-stereo").getContext("2d");
    const w = $("cv-stereo").clientWidth, h = $("cv-stereo").height / $("cv-stereo")._dpr;
    g.fillStyle = css("--muted");
    g.textAlign = "center";
    P.stereo_bands.forEach((lab, i) => g.fillText(lab, 38 + (i + 0.5) * ((w - 46) / 4), h - 5));
  }
  drawSgram();
}

// ---------------------------------------------------------------- events
$("btn-play").addEventListener("click", () => (state.playing ? stop() : play(0)));
$("btn-a").addEventListener("click", () => setSide("real"));
$("btn-b").addEventListener("click", () => setSide("synth"));
$("chk-seq").addEventListener("change", () => { if (state.playing) play(0); });
$("chk-loop").addEventListener("change", () => { if (state.playing) play(0); });
$("cv-wave").addEventListener("click", (e) => {
  if (!state.buffers) return;
  const r = e.currentTarget.getBoundingClientRect();
  $("chk-seq").checked = false;
  play(((e.clientX - r.left) / r.width) * state.buffers.real.duration);
});
document.addEventListener("keydown", (e) => {
  if (e.target.closest("input, textarea, select")) return;
  if (e.code === "Space") { e.preventDefault(); if (state.buffers) state.playing ? stop() : play(0); }
  else if (e.key === "a" || e.key === "A") setSide("real");
  else if (e.key === "b" || e.key === "B") setSide("synth");
  else if (e.key === "Tab" && state.buffers) { e.preventDefault(); setSide(state.side === "real" ? "synth" : "real"); }
});
let resizeTimer = 0;
window.addEventListener("resize", () => { clearTimeout(resizeTimer); resizeTimer = setTimeout(drawAll, 120); });
window.matchMedia("(prefers-color-scheme: light)").addEventListener("change", drawAll);

loadList().catch((err) => {
  $("cmp-error").textContent = `${t("Cannot read the list:")} ${tm(err.message)}`;
  $("cmp-error").hidden = false;
});

window.addEventListener("hashchange", () => {
  const wanted = decodeURIComponent(location.hash.slice(1));
  const item = state.items.find((i) => i.id === wanted && i.has_reference);
  if (item && item !== state.current) select(item);
});
