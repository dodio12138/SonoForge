// sf.faust.modal8 — Faust reference modal resonator (8 free-free bar modes).
// Each mode: y = sin(w) A_k x - a1 y' - a2 y''  with a1 = -2 r cos(w), a2 = r^2.
declare name "sf.faust.modal8";
declare sonoforge_category "resonator";
declare sonoforge_input "excitation_in";
declare sonoforge_description "Faust modal resonator with 8 bar modes (T60 decay, high-frequency damping).";

import("stdfaust.lib");

f0      = hslider("fundamental_hz", 420.0, 20.0, 12000.0, 0.1);
t60     = hslider("decay_s", 0.75, 0.005, 30.0, 0.001);
hdamp   = hslider("high_damping", 0.5, 0.0, 1.0, 0.001);
rolloff = hslider("mode_rolloff", 0.5, 0.0, 3.0, 0.001);

M = 8;
// (beta_k / beta_1)^2 for a free-free beam.
beta(k) = ba.take(k + 1, (4.730040745, 7.853204624, 10.99560784, 14.13716549,
                           17.27875966, 20.42035225, 23.56194490, 26.70353756));
ratio(k) = (beta(k) / beta(0)) ^ 2;
ampRaw(k) = 1.0 / ((k + 1) ^ rolloff);
ampSum = sum(k, M, ampRaw(k) * (f0 * ratio(k) < 0.49 * ma.SR));

mode(k) = fi.tf2(b0, 0, 0, a1, a2)
with {
    f   = f0 * ratio(k);
    on  = f < 0.49 * ma.SR;
    t60k = max(0.001, t60 / (ratio(k) ^ (1.5 * hdamp)));
    r   = exp(-6.907755278982137 / (t60k * ma.SR));
    w   = 2.0 * ma.PI * min(f, 0.49 * ma.SR) / ma.SR;
    a1  = -2.0 * r * cos(w);
    a2  = r * r;
    b0  = sin(w) * on * ampRaw(k) / max(ampSum, 1e-9);
};

process = _ <: par(k, M, mode(k)) :> _;
