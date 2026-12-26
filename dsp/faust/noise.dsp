// sf.faust.noise — white noise with a smoothed gain.
// NOTE: Faust's no.noise uses its own fixed seed; it does not follow the
// project seed. Use the native sf.source.noise when reproducible variants
// per project seed are required.
declare name "sf.faust.noise";
declare sonoforge_category "source";
declare sonoforge_description "Faust white noise (fixed internal seed).";

import("stdfaust.lib");

gain = hslider("gain", 0.5, 0.0, 1.0, 0.001) : si.smoo;

process = no.noise * gain;
