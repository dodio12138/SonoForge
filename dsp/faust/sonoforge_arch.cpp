// Faust architecture file for SonoForge (used with `faust -a sonoforge_arch.cpp`).
// The Faust compiler replaces the markers below with the generated DSP class.
// Generated code refers to unqualified `dsp`, `UI` and `Meta`; they are
// aliased to the minimal interfaces in adapter/faust_base.hpp. Every Faust
// processor is compiled in its own translation unit with a unique class name.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "faust_base.hpp"

#ifndef RESTRICT
#define RESTRICT __restrict__
#endif

using dsp = sonoforge::faust::dsp;
using UI = sonoforge::faust::UI;
using Meta = sonoforge::faust::Meta;
using Soundfile = sonoforge::faust::Soundfile;

<<includeIntrinsic>>

<<includeclass>>
