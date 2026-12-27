// The browser's design.js against python/semantic/design.py: the example sheets
// must give the same graph and the same measurements.   node tools/web/check_design.mjs
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from "node:fs";
import { createRequire } from "node:module";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";

const root = fileURLToPath(new URL("../../", import.meta.url)), require = createRequire(import.meta.url);
const Design = require(join(root, "tools/web/design.js"));
let text = [];
const m = await require(join(root, "build/site/sonoforge.js"))({ print: (s) => text.push(s), printErr() {} });
const nodes = Object.fromEntries(JSON.parse(readFileSync(join(root, "build/site/nodes.json"), "utf8")).map((n) => [n.type, n]));

function channels(bytes) {
  const b = Buffer.from(bytes), n = b.readUInt16LE(22), at = b.indexOf("data") + 8, frames = (b.length - at) / 4 / n;
  return Array.from({ length: n }, (_, c) => Float32Array.from({ length: frames }, (_, i) => b.readFloatLE(at + 4 * (i * n + c))));
}
const engine = {
  async validate(doc) {
    text = [];
    m.FS.writeFile("/v.json", JSON.stringify(doc));
    m.callMain(["validate", "/v.json", "--json"]);
    return JSON.parse(text.join("\n") || "[]");
  },
  async render(doc) {
    m.FS.writeFile("/r.json", JSON.stringify(doc));
    if (m.callMain(["render", "/r.json", "-o", "/r.wav", "--bit-depth", "32f"])) throw new Error("render failed");
    return channels(m.FS.readFile("/r.wav"));
  },
};

// Equal, or numbers no further apart than rounding explains
function near(a, b, where, out) {
  if (typeof a === "number" && typeof b === "number") { if (Math.abs(a - b) > 0.011) out.push(`${where}: ${a} / ${b}`); return; }
  if (a && b && typeof a === "object" && typeof b === "object") { for (const k of new Set([...Object.keys(a), ...Object.keys(b)])) near(a[k], b[k], `${where}.${k}`, out); return; }
  if (a !== b) out.push(`${where}: ${JSON.stringify(a)} / ${JSON.stringify(b)}`);
}
const numbers = (line) => (line.match(/-?\d+(\.\d+)?/g) ?? []).map(Number), words = (line) => line.replace(/[-+]?\d+(\.\d+)?/g, "#");

const tmp = mkdtempSync(join(tmpdir(), "sonoforge-design-")), dir = join(root, ".claude/skills/sound-tuning/examples");
const guide = JSON.parse(readFileSync(join(root, "build/site/guide.json"), "utf8")).all.split("# Example\n")[1].split("\n")[0];
writeFileSync(join(tmp, "guide-example.json"), guide);
const sheets = [join(tmp, "guide-example.json"), ...readdirSync(dir).filter((x) => x.endsWith(".json")).map((x) => join(dir, x))];
let bad = 0;
for (const path of sheets) {
  const out = join(tmp, "g.json"), notes = execFileSync(process.env.PYTHON || "python3", [join(root, "python/semantic/design.py"), "build", path, "-o", out], { encoding: "utf8" }).trim().split("\n");
  const ours = await Design.build(JSON.parse(readFileSync(path, "utf8")), nodes, engine), wrong = [];
  near(JSON.parse(JSON.stringify(ours.doc)), JSON.parse(readFileSync(out, "utf8")), "doc", wrong);
  if (ours.notes.length !== notes.length) wrong.push(`${ours.notes.length} / ${notes.length} notes`);
  notes.forEach((line, i) => {
    const mine = ours.notes[i] ?? "", a = numbers(mine), b = numbers(line);
    if (words(mine) !== words(line) || a.some((v, k) => Math.abs(v - b[k]) > 1)) wrong.push(`\n  js     ${mine}\n  python ${line}`);
  });
  console.log(`${path.split("/").pop()}: ${wrong.length ? wrong.join("\n") : "same graph, same measurements"}`);
  bad += wrong.length;
}
for (const [sheet, message] of [[{ name: "X" }, "name: use snake_case"], [{ name: "a", duration_s: 1, sources: [{ id: "hit", node: "sf.physics.impact", level_db: -6, params: { wobble: 1 } }] }, "source 'hit': sf.physics.impact has no parameter 'wobble'"]]) {
  await Design.build(sheet, nodes, engine).then(() => { bad++; console.log("a broken sheet was accepted"); }, (e) => { if (e.message !== message) { bad++; console.log(`${e.message} / ${message}`); } });
}
rmSync(tmp, { recursive: true });
process.exit(bad ? 1 : 0);
