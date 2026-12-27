// Renders every preset with the browser's engine (in Node) and the native one
// and compares the samples. Stick-slip friction is chaotic: a rounding difference
// of 1e-9 grows into another take of the same sound, as it does between two kinds
// of computer. There the loudness is compared instead.   node tools/web/check.mjs [part/parts]
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, readdirSync, rmSync } from "node:fs";
import { createRequire } from "node:module";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";

const root = fileURLToPath(new URL("../../", import.meta.url));
const create = createRequire(import.meta.url)(join(root, "build/site/sonoforge.js"));
const [part, parts] = (process.argv[2] || "0/1").split("/").map(Number);
const tmp = mkdtempSync(join(tmpdir(), "sonoforge-web-"));
const samples = (b) => new Float32Array(b.buffer.slice(b.byteOffset + b.indexOf("data") + 8, b.byteOffset + b.length));
const m = await create({ print() {}, printErr() {} });
const takes = [];
let bad = 0, worst = [-999, ""], slow = 0, fast = 0;
for (const f of readdirSync(join(root, "presets")).filter((f) => f.endsWith(".sfgraph.json")).filter((_, i) => i % parts === part)) {
  const path = join(root, "presets", f), out = join(tmp, "n.wav");
  let t = performance.now();
  execFileSync(join(root, "build/release/sonoforge"), ["render", path, "-o", out, "--bit-depth", "32f"], { stdio: "ignore" });
  fast += performance.now() - t;
  m.FS.writeFile("/p.json", readFileSync(path));
  t = performance.now();
  const code = m.callMain(["render", "/p.json", "-o", "/o.wav", "--bit-depth", "32f"]);
  slow += performance.now() - t;
  if (code) { console.log(`${f}: exit ${code}`); bad++; continue; }
  const a = samples(readFileSync(out)), b = samples(Buffer.from(m.FS.readFile("/o.wav")));
  let d = 0, p = 0;
  for (let i = 0; i < a.length; i++) { d = Math.max(d, Math.abs(a[i] - b[i])); p = Math.max(p, Math.abs(a[i])); }
  const db = d ? 20 * Math.log10(d / p) : -999;
  const rms = (x) => 10 * Math.log10(x.reduce((s, v) => s + v * v, 0) / x.length);
  if (a.length === b.length && db >= -60 && /sf\.(physics|excitation)\.friction/.test(readFileSync(path, "utf8")) && Math.abs(rms(a) - rms(b)) < 2) { takes.push(f.split(".")[0]); continue; }
  if (a.length !== b.length || !(db < -60)) { bad++; console.log(`${f}: ${a.length} / ${b.length} samples, difference ${db.toFixed(0)} dB`); }
  if (db > worst[0]) worst = [db, f];
}
rmSync(tmp, { recursive: true });
if (takes.length) console.log(`another take (friction): ${takes.join(", ")}`);
console.log(`largest difference ${worst[0].toFixed(0)} dB below the peak (${worst[1]}); browser engine ${(slow / 1000).toFixed(1)} s, native ${(fast / 1000).toFixed(1)} s`);
process.exit(bad ? 1 : 0);
