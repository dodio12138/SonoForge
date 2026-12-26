// sf.faust.resonlp — resonant lowpass (Faust fi.resonlp).
declare name "sf.faust.resonlp";
declare sonoforge_category "filter";
declare sonoforge_description "Faust resonant lowpass filter.";

import("stdfaust.lib");

cutoff = hslider("cutoff_hz", 2000.0, 20.0, 20000.0, 0.1) : min(0.49 * ma.SR) : si.smoo;
q      = hslider("resonance", 0.707, 0.5, 20.0, 0.001);

process = fi.resonlp(cutoff, q, 1.0);
