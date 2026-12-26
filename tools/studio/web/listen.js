// SonoForge Studio — listening tests (P0 of the sound-generation refactor).
//
// 2AFC: "which one is synthetic?" (reference recording vs a synthetic
// condition, random order). MUSHRA-style: rate every condition 0-100 for
// "sounds like the real recording"; conditions include the hidden reference
// and a 3.5 kHz low-passed anchor. All clips come loudness-normalised from
// /api/listening/trial; results are stored locally by /api/listening/result.
"use strict";

const $ = (id) => document.getElementById(id);
const state = { ctx: null, src: null, cache: new Map(), items: [], afc: null, mu: null };

function setStatus(text, kind = "idle") {
  $("status").textContent = text;
  $("status").className = `status ${kind}`;
}
function showError(msg) {
  $("ls-error").textContent = msg;
  $("ls-error").hidden = !msg;
}
async function api(path, body) {
  const res = await fetch(path, body ? { method: "POST", headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body) } : undefined);
  const data = await res.json();
  if (!res.ok || data.ok === false) throw new Error(data.error || `HTTP ${res.status}`);
  return data;
}
function shuffle(a) {
  for (let i = a.length - 1; i > 0; i--) {
    const j = Math.floor(Math.random() * (i + 1));
    [a[i], a[j]] = [a[j], a[i]];
  }
  return a;
}
function show(id) {
  for (const s of ["setup", "afc", "mushra", "summary"]) $(s).hidden = s !== id;
}
function listener() {
  const v = $("listener").value.trim();
  try { localStorage.setItem("sf-listener", v); } catch { /* private mode */ }
  return v;
}

// ---------------------------------------------------------------- audio
async function trial(item) {
  if (state.cache.has(item.id)) return state.cache.get(item.id);
  state.ctx = state.ctx || new (window.AudioContext || window.webkitAudioContext)();
  const p = api("/api/listening/trial", { id: item.id }).then(async (data) => {
    const decode = (b64) => {
      const bin = atob(b64);
      const bytes = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      return state.ctx.decodeAudioData(bytes.buffer);
    };
    for (const c of data.conditions) c.buffer = await decode(c.wav);
    return data;
  });
  state.cache.set(item.id, p);
  p.catch(() => state.cache.delete(item.id));
  return p;
}
function stopAudio() {
  if (state.src) { try { state.src.stop(); } catch { /* ended */ } }
  state.src = null;
  document.querySelectorAll(".ls-play.on").forEach((b) => b.classList.remove("on"));
}
function playBuffer(buffer, button) {
  stopAudio();
  state.ctx.resume();
  const s = state.ctx.createBufferSource();
  s.buffer = buffer;
  s.connect(state.ctx.destination);
  s.start();
  state.src = s;
  if (button) {
    button.classList.add("on");
    s.onended = () => button.classList.remove("on");
  }
}

// ---------------------------------------------------------------- 2AFC
async function startAfc() {
  showError("");
  const items = state.items.filter((i) => i.has_reference);
  if (!items.length) return showError(t("There are no reference recordings on this computer"));
  // Every preset twice, in random order.
  state.afc = { queue: shuffle([...items, ...items]), i: 0, results: [], current: null };
  show("afc");
  await nextAfc();
}
async function nextAfc() {
  const a = state.afc;
  if (a.i >= a.queue.length) return finishAfc();
  const item = a.queue[a.i];
  $("afc-progress").textContent = `${a.i + 1} / ${a.queue.length}`;
  $("afc-name").textContent = "";
  setStatus(t("Preparing…"), "busy");
  const data = await trial(item);
  const synth = data.conditions.filter((c) => c.id === "current" || c.id.startsWith("candidate:"));
  const cond = synth[Math.floor(Math.random() * synth.length)];
  const ref = data.conditions.find((c) => c.id === "reference");
  const synthSlot = Math.random() < 0.5 ? 0 : 1;
  a.current = { item, cond, synthSlot, slots: synthSlot === 0 ? [cond, ref] : [ref, cond] };
  setStatus(t("Your answer?"), "ok");
  if (a.i + 1 < a.queue.length) trial(a.queue[a.i + 1]).catch(() => {});   // prefetch
}
function answerAfc(slot) {
  const a = state.afc;
  if (!a || !a.current) return;
  stopAudio();
  a.results.push({ preset: a.current.item.id, condition: a.current.cond.id, correct: slot === a.current.synthSlot });
  a.current = null;
  a.i += 1;
  nextAfc().catch((e) => showError(e.message));
}
async function finishAfc() {
  const a = state.afc;
  await api("/api/listening/result", { mode: "2afc", listener: listener(), trials: a.results });
  const k = a.results.filter((r) => r.correct).length;
  setStatus(t("Done: {k} of {n} right", { k, n: a.results.length }), "ok");
  state.afc = null;
  await showSummary();
}

// ---------------------------------------------------------------- MUSHRA
async function startMushra() {
  showError("");
  const items = state.items.filter((i) => i.has_reference);
  if (!items.length) return showError(t("There are no reference recordings on this computer"));
  state.mu = { queue: shuffle([...items]), i: 0, data: null, order: [] };
  show("mushra");
  await nextMushra();
}
async function nextMushra() {
  const m = state.mu;
  if (m.i >= m.queue.length) {
    state.mu = null;
    setStatus(t("All done"), "ok");
    return showSummary();
  }
  const item = m.queue[m.i];
  $("mu-progress").textContent = `${m.i + 1} / ${m.queue.length}`;
  $("mu-name").textContent = item.name;
  setStatus(t("Preparing…"), "busy");
  const data = await trial(item);
  m.data = data;
  m.order = shuffle([...data.conditions]);
  const box = $("mu-conds");
  box.textContent = "";
  m.order.forEach((c, i) => {
    const row = document.createElement("div");
    row.className = "ls-cond";
    row.innerHTML = `<button class="btn ls-play">${t("Play {n}", { n: i + 1 })}</button><input type="range" min="0" max="100" value="50"><span class="v">50</span>`;
    const btn = row.querySelector("button"), range = row.querySelector("input"), v = row.querySelector(".v");
    btn.addEventListener("click", () => playBuffer(c.buffer, btn));
    range.addEventListener("input", () => { v.textContent = range.value; });
    c.range = range;
    box.appendChild(row);
  });
  setStatus(t("Your scores?"), "ok");
  if (m.i + 1 < m.queue.length) trial(m.queue[m.i + 1]).catch(() => {});
}
async function saveMushra() {
  const m = state.mu;
  if (!m || !m.data) return;
  stopAudio();
  const ratings = {};
  for (const c of m.order) ratings[c.id] = Number(c.range.value);
  await api("/api/listening/result", { mode: "mushra", listener: listener(), preset: m.data.id, ratings });
  m.i += 1;
  await nextMushra();
}

// ---------------------------------------------------------------- summary
const COND_LABEL = { reference: t("recording (hidden)"), anchor: t("low-passed anchor"), current: t("current preset"), "baseline_v0.7": t("v0.7 baseline") };
const label = (id) => COND_LABEL[id] || id.replace("candidate:", `${t("candidate")} `);
async function showSummary() {
  const s = await api("/api/listening/summary");
  const body = $("sum-body");
  const mu = Object.entries(s.mushra).sort((a, b) => b[1].mean - a[1].mean);
  const afc = Object.entries(s.afc);
  let html = `<p class="muted">${t("{n} sessions.", { n: s.sessions })}</p>`;
  html += "<h3>MUSHRA (0–100)</h3>";
  html += mu.length ? `<table class="ls-table"><tr><th>${t("sound")}</th><th>${t("mean")}</th><th>${t("scores")}</th></tr>${mu.map(([id, v]) =>
    `<tr><td>${label(id)}</td><td class="n">${v.mean}</td><td class="n">${v.n}</td></tr>`).join("")}</table>` : `<p class=muted>${t("No scores yet.")}</p>`;
  if (s.score_rating_spearman != null) {
    html += `<p>${t("Spearman ρ between the similarity score and these ratings")}: <b>${s.score_rating_spearman}</b> (${s.score_rating_pairs}). ` +
      `${t("Below about 0.86 the score does not follow the ear.")}</p>`;
  }
  html += "<h3>2AFC</h3>";
  html += afc.length ? `<table class="ls-table"><tr><th>${t("sound")}</th><th>${t("right")}</th><th>${t("trials")}</th><th>${t("p (above chance)")}</th></tr>${afc.map(([id, v]) =>
    `<tr><td>${label(id)}</td><td class="n">${(v.rate * 100).toFixed(0)}%</td><td class="n">${v.n}</td><td class="n">${v.p_above_chance}</td></tr>`).join("")}</table>` +
    `<p class=muted>${t("Near 50 % with a large p: the synthetic one cannot be told.")}</p>` : `<p class=muted>${t("No results yet.")}</p>`;
  body.innerHTML = html;
  show("summary");
}

// ---------------------------------------------------------------- wiring
$("start-afc").addEventListener("click", () => startAfc().catch((e) => showError(e.message)));
$("start-mushra").addEventListener("click", () => startMushra().catch((e) => showError(e.message)));
$("show-summary").addEventListener("click", () => showSummary().catch((e) => showError(e.message)));
$("sum-back").addEventListener("click", () => show("setup"));
document.querySelectorAll("#afc .ls-play").forEach((b) => b.addEventListener("click", () => {
  const a = state.afc;
  if (a && a.current) playBuffer(a.current.slots[Number(b.dataset.slot)].buffer, b);
}));
$("afc-pick0").addEventListener("click", () => answerAfc(0));
$("afc-pick1").addEventListener("click", () => answerAfc(1));
$("mu-ref").addEventListener("click", () => {
  const m = state.mu;
  const ref = m && m.data && m.data.conditions.find((c) => c.id === "reference");
  if (ref) playBuffer(ref.buffer, $("mu-ref"));
});
$("mu-stop").addEventListener("click", stopAudio);
$("mu-next").addEventListener("click", () => saveMushra().catch((e) => showError(e.message)));
document.addEventListener("keydown", (e) => {
  if (e.target.closest("input[type=text]")) return;
  if (!$("afc").hidden) {
    const a = state.afc;
    if (e.key === "1" || e.key === "2") {
      const b = document.querySelector(`#afc .ls-play[data-slot="${Number(e.key) - 1}"]`);
      if (a && a.current) playBuffer(a.current.slots[Number(e.key) - 1].buffer, b);
    } else if (e.key === "q" || e.key === "Q") answerAfc(0);
    else if (e.key === "w" || e.key === "W") answerAfc(1);
  }
});

try { $("listener").value = localStorage.getItem("sf-listener") || ""; } catch { /* private mode */ }
api("/api/compare/list").then((items) => { state.items = items; })
  .catch((e) => showError(`${t("Cannot read the list:")} ${tm(e.message)}`));
