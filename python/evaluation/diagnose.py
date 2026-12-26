#!/usr/bin/env python3
"""Signal-level diagnosis: real recordings of a class vs. a preset's renders.

For every ESC-50 class mapped in esc50_bench.MAPPING (or a single class),
compares all 40 real clips with N renders of a preset and reports where the
synthesis differs systematically:

  spectrum      long-term average spectrum, 1/12-octave, dB re total (median
                and inter-quartile range over clips)
  tonality      per-frame spectral crest (peak / mean of 1/3-oct band) and
                spectral flatness: is the synthesis too tonal (ringing modes)
                or too noisy compared with the recordings?
  modulation    spectrum of the broadband envelope, 0.5-200 Hz: rhythm,
                roughness, flutter
  envelope      attack time (10 -> 90 % of each event), decay rate, crest
                factor, background floor (quietest 10 % of frames re peak)
  events        inter-onset interval regularity (coefficient of variation)

Writes one PNG per class and a JSON summary.

    python3 python/evaluation/diagnose.py [--classes clock_tick ...] [--candidates DIR] [--out renders/diagnosis]
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python" / "optimization"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import esc50_bench as EB  # noqa: E402
import fit_reference as fr  # noqa: E402

SR = fr.SAMPLE_RATE
F12 = 40.0 * 2.0 ** (np.arange(0, 12 * 9 + 1) / 12.0)          # 40 Hz .. 20 kHz, 1/12 octave
MOD = 0.5 * 2.0 ** (np.arange(0, 3 * 9) / 3.0)                  # 0.5 .. ~200 Hz


def _bands(P: np.ndarray, f: np.ndarray, centres: np.ndarray, width: float) -> np.ndarray:
    """Mean power in log-spaced bands; bands narrower than the FFT resolution
    take the interpolated spectrum at their centre."""
    out = np.empty(len(centres))
    for i, a in enumerate(centres):
        sel = (f >= a / width) & (f < a * width)
        out[i] = P[sel].mean() if sel.sum() >= 1 else np.interp(a, f, P)
    return out


def ltas(m: np.ndarray) -> np.ndarray:
    n = 16384
    if len(m) < n:
        m = np.pad(m, (0, n - len(m)))
    hop = n // 4
    win = np.hanning(n)
    P = np.mean([np.abs(np.fft.rfft(m[i:i + n] * win)) ** 2 for i in range(0, len(m) - n + 1, hop)], axis=0)
    out = _bands(P, np.fft.rfftfreq(n, 1 / SR), F12, 2 ** (1 / 24))
    return 10 * np.log10(out / out.sum() + 1e-30)


def frame_stats(m: np.ndarray) -> dict:
    n, hop = 2048, 512
    if len(m) < n:
        m = np.pad(m, (0, n - len(m)))
    win = np.hanning(n)
    S = np.stack([np.abs(np.fft.rfft(m[i:i + n] * win)) ** 2 for i in range(0, len(m) - n + 1, hop)])
    e = S.sum(1)
    loud = e > e.max() * 10 ** (-3.0)          # frames within 30 dB of the loudest
    S = S[loud] if loud.any() else S
    f = np.fft.rfftfreq(n, 1 / SR)
    band = (f > 100) & (f < 16000)
    Sb = S[:, band] + 1e-20
    flat = np.exp(np.mean(np.log(Sb), 1)) / np.mean(Sb, 1)
    # Spectral crest within 1/3-octave bands: max bin / mean bin (tonal peaks stick out).
    crest = []
    for a in 100 * 2 ** (np.arange(0, 24) / 3):
        sel = (f >= a) & (f < a * 2 ** (1 / 3))
        if sel.sum() >= 4:
            crest.append(np.max(S[:, sel], 1) / (np.mean(S[:, sel], 1) + 1e-30))
    crest = np.median(np.array(crest), 0) if crest else np.ones(len(S))
    return {"flatness": float(np.median(flat)), "crest_db": float(10 * np.log10(np.median(crest)))}


def envelope_stats(m: np.ndarray) -> dict:
    env = EB.R.envelope(m, 2.0)
    db = 20 * np.log10(env / (env.max() + 1e-12) + 1e-9)
    on = fr.onsets(m)
    rises, decays = [], []
    for o in on:
        k = o // 96
        seg = env[k:k + 100]
        if len(seg) < 10:
            continue
        p = int(np.argmax(seg))
        pk = seg[p]
        pre = env[max(0, k - 5):k + p + 1]
        i10 = np.nonzero(pre >= 0.1 * pk)[0]
        i90 = np.nonzero(pre >= 0.9 * pk)[0]
        if len(i10) and len(i90):
            rises.append(max(0.5, (i90[0] - i10[0]) * 2.0))
        tail = 20 * np.log10(seg[p:] / (pk + 1e-12) + 1e-9)
        below = np.nonzero(tail < -20)[0]
        if len(below):
            decays.append(20.0 / (below[0] * 0.002 + 1e-3))
    iois = np.diff(on) / SR if len(on) > 2 else np.array([])
    s = np.sort(db)
    return {"attack_ms": float(np.median(rises)) if rises else float("nan"),
            "decay_db_per_s": float(np.median(decays)) if decays else float("nan"),
            "crest_db": float(20 * np.log10(np.max(np.abs(m)) / (np.sqrt(np.mean(m ** 2)) + 1e-12))),
            "floor_db": float(np.mean(s[: max(1, len(s) // 10)])),
            "events": len(on), "ioi_cv": float(np.std(iois) / np.mean(iois)) if len(iois) > 1 else float("nan")}


def modulation(m: np.ndarray) -> np.ndarray:
    env = EB.R.envelope(m, 1.0)
    env = np.log(env + 1e-6)
    env = env - env.mean()
    E = np.abs(np.fft.rfft(env * np.hanning(len(env)))) ** 2
    fe = np.fft.rfftfreq(len(env), 0.001)
    out = _bands(E, fe, MOD, 2 ** (1 / 6)) + 1e-20
    return 10 * np.log10(out / out.sum())


def describe(clips: list[np.ndarray]) -> dict:
    L, M, T, E = [], [], [], []
    for x in clips:
        m = fr.highpass(EB.active(x))
        L.append(ltas(m))
        M.append(modulation(m))
        T.append(frame_stats(m))
        E.append(envelope_stats(m))
    agg = lambda rows, k: float(np.nanmedian([r[k] for r in rows]))  # noqa: E731
    return {"ltas": np.array(L), "mod": np.array(M),
            "flatness": agg(T, "flatness"), "spectral_crest_db": agg(T, "crest_db"),
            "attack_ms": agg(E, "attack_ms"), "decay_db_per_s": agg(E, "decay_db_per_s"), "crest_db": agg(E, "crest_db"),
            "floor_db": agg(E, "floor_db"), "events": agg(E, "events"), "ioi_cv": agg(E, "ioi_cv")}


def plot(cat: str, preset: str, real: dict, syn: dict, out: Path) -> None:
    import matplotlib  # noqa: PLC0415
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt  # noqa: PLC0415
    plt.rcParams["font.family"] = ["Hiragino Sans GB", "Heiti TC", "sans-serif"]
    fig, ax = plt.subplots(1, 3, figsize=(15, 4.2))
    for d, c, lab in ((real, "#2f7fd1", "真实录音 (ESC-50)"), (syn, "#d86b1c", f"合成 ({preset})")):
        q = np.percentile(d["ltas"], [25, 50, 75], axis=0)
        ax[0].semilogx(F12, q[1], color=c, label=lab)
        ax[0].fill_between(F12, q[0], q[2], color=c, alpha=0.2)
        q = np.percentile(d["mod"], [25, 50, 75], axis=0)
        ax[1].semilogx(MOD, q[1], color=c, label=lab)
        ax[1].fill_between(MOD, q[0], q[2], color=c, alpha=0.2)
    ax[0].set_title("长期平均频谱（1/12 倍频程）")
    ax[0].set_xlabel("Hz")
    ax[0].set_ylabel("dB（相对总能量）")
    ax[0].set_ylim(-80, None)
    ax[0].legend(fontsize=8)
    ax[1].set_title("包络调制谱（节奏、起伏）")
    ax[1].set_xlabel("调制频率 Hz")
    keys = [("flatness", "频谱平坦度"), ("spectral_crest_db", "频谱峰度 dB"), ("attack_ms", "起音 ms"),
            ("decay_db_per_s", "衰减 dB/s"), ("crest_db", "峰均比 dB"), ("floor_db", "底噪 dB"), ("ioi_cv", "间隔变化")]
    rows = [[lab, f"{real[k]:.3g}", f"{syn[k]:.3g}"] for k, lab in keys]
    ax[2].axis("off")
    t = ax[2].table(cellText=rows, colLabels=["指标", "真实", "合成"], loc="center")
    t.scale(1, 1.6)
    ax[2].set_title(cat)
    fig.tight_layout()
    fig.savefig(out, dpi=110)
    plt.close(fig)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--classes", nargs="*", default=None)
    ap.add_argument("--candidates", default=str(ROOT / "python" / "evaluation" / "candidates" / "esc50"))
    ap.add_argument("--renders", type=int, default=24)
    ap.add_argument("--out", default=str(ROOT / "renders" / "diagnosis"))
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    binary = fr.find_binary(None)
    rend = fr.Renderer(binary)
    summary = {}
    for cat, preset in EB.MAPPING.items():
        if args.classes and cat not in args.classes:
            continue
        real = describe([x for _, x in EB.real_clips(cat)])
        path = Path(args.candidates) / f"{preset}.sfgraph.json"
        doc = json.loads((path if path.is_file() else ROOT / "presets" / f"{preset}.sfgraph.json").read_text(encoding="utf-8"))
        # Through the stored recording chain: diagnosis compares with recordings.
        clips = [y for y in rend.render_seeds(EB.RC.wrap(doc, EB.RC.load(path) if path.is_file() else None), 5 * SR,
                                              fr.REPORT_SEED_BASE, args.renders) if y is not None and np.any(y)]
        syn = describe(clips)
        plot(cat, preset, real, syn, out / f"{cat}.png")
        dl = np.median(syn["ltas"], 0) - np.median(real["ltas"], 0)
        dm = np.median(syn["mod"], 0) - np.median(real["mod"], 0)
        def bands(d, freqs, unit):
            i = np.argsort(-np.abs(d))[:3]
            return [f"{freqs[k]:.0f}{unit} {d[k]:+.0f}dB" for k in sorted(i)]
        summary[cat] = {k: [round(real[k], 3), round(syn[k], 3)] for k in
                        ("flatness", "spectral_crest_db", "attack_ms", "decay_db_per_s", "crest_db", "floor_db", "ioi_cv")}
        summary[cat]["spectrum_worst"] = bands(dl, F12, "Hz")
        summary[cat]["modulation_worst"] = bands(dm, MOD, "Hz")
        print(cat, json.dumps(summary[cat], ensure_ascii=False), flush=True)
    (out / "summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
