// sf.faust.impact — Faust reference implementation of the impact exciter.
// Mirrors dsp/native/impact_exciter.cpp (pulse part only): a half-sine contact
// pulse of `contact_ms`, unit area x energy, started by the `trigger` button.
declare name "sf.faust.impact";
declare sonoforge_category "excitation";
declare sonoforge_description "Faust impact exciter: half-sine contact pulse (unit area x energy).";

import("stdfaust.lib");

trig       = button("trigger");
contact_ms = hslider("contact_ms", 8.0, 0.1, 50.0, 0.01);
energy     = hslider("energy", 0.7, 0.0, 1.0, 0.001);

N     = max(1.0, rint(contact_ms * ma.SR / 1000.0));  // same rounding as the native node
start = trig : ba.impulsify;
armed = start : (+ ~ _) : >(0);            // true after the first trigger
n     = ba.countup(2147483647, start);      // samples since the last trigger
inside = (n < N) * armed;
pulse = inside * sin(ma.PI * (n + 0.5) / N) * energy * ma.PI / (2.0 * N);

process = pulse;
