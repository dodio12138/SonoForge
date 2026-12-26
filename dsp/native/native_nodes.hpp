#pragma once
// Descriptor builders for the native C++ node library.

#include <string>
#include <vector>

#include "sonoforge/registry.hpp"

namespace sonoforge::dsp {

// ---- descriptor helpers -----------------------------------------------------

inline ParameterDescriptor float_param(std::string id, std::string label, std::string unit, double def, double min,
                                       double max, std::string mapping = "linear", double smoothing_ms = 0.0,
                                       UpdateRate rate = UpdateRate::Block, std::string description = {}) {
    ParameterDescriptor p;
    p.id = std::move(id);
    p.label = std::move(label);
    p.description = std::move(description);
    p.type = ParameterType::Float;
    p.unit = std::move(unit);
    p.default_value = def;
    p.min_value = min;
    p.max_value = max;
    p.display_mapping = std::move(mapping);
    p.smoothing_ms = smoothing_ms;
    p.update_rate = rate;
    p.automatable = true;
    return p;
}

inline ParameterDescriptor int_param(std::string id, std::string label, std::string unit, int def, int min, int max,
                                     bool rebuild_required, std::string description = {}) {
    ParameterDescriptor p;
    p.id = std::move(id);
    p.label = std::move(label);
    p.description = std::move(description);
    p.type = ParameterType::Int;
    p.unit = std::move(unit);
    p.default_value = def;
    p.min_value = min;
    p.max_value = max;
    p.step = 1.0;
    p.update_rate = rebuild_required ? UpdateRate::Static : UpdateRate::Block;
    p.automatable = false;
    p.rebuild_required = rebuild_required;
    return p;
}

inline ParameterDescriptor enum_param(std::string id, std::string label, std::vector<std::string> values, int def,
                                      bool rebuild_required, std::string description = {}) {
    ParameterDescriptor p;
    p.id = std::move(id);
    p.label = std::move(label);
    p.description = std::move(description);
    p.type = ParameterType::Enum;
    p.enum_values = std::move(values);
    p.default_value = def;
    p.min_value = 0;
    p.max_value = static_cast<double>(p.enum_values.size() - 1);
    p.step = 1.0;
    p.update_rate = rebuild_required ? UpdateRate::Static : UpdateRate::Block;
    p.automatable = false;
    p.rebuild_required = rebuild_required;
    return p;
}

inline PortDescriptor audio_in(std::string id, uint32_t channels = 1, bool multi_input = false,
                               std::string description = {}) {
    return PortDescriptor{std::move(id), PortKind::Audio, channels, true, multi_input, std::move(description)};
}

inline PortDescriptor audio_out(std::string id, uint32_t channels = 1, std::string description = {}) {
    return PortDescriptor{std::move(id), PortKind::Audio, channels, false, false, std::move(description)};
}

inline PortDescriptor event_in(std::string id, std::string description = {}) {
    return PortDescriptor{std::move(id), PortKind::Event, 0, true, false, std::move(description)};
}

// ---- node library -----------------------------------------------------------

NodeDescriptor make_sine_descriptor();
NodeDescriptor make_noise_descriptor();
NodeDescriptor make_impact_exciter_descriptor();
NodeDescriptor make_modal_resonator_descriptor();
NodeDescriptor make_envelope_ad_descriptor();
NodeDescriptor make_svf_descriptor();
NodeDescriptor make_mix_descriptor();
NodeDescriptor make_mono_to_stereo_descriptor();
NodeDescriptor make_output_descriptor();
NodeDescriptor make_friction_descriptor();
NodeDescriptor make_wind_descriptor();
NodeDescriptor make_crackle_descriptor();
NodeDescriptor make_periodic_descriptor();
NodeDescriptor make_room_descriptor();
NodeDescriptor make_mode_table_descriptor();
NodeDescriptor make_noise_bank_descriptor();
NodeDescriptor make_stereo_width_descriptor();
NodeDescriptor make_graphic_eq_descriptor();
NodeDescriptor make_physics_impact_descriptor();
NodeDescriptor make_physics_friction_descriptor();
NodeDescriptor make_space_descriptor();
NodeDescriptor make_third_octave_eq_descriptor();
NodeDescriptor make_physics_liquid_descriptor();
NodeDescriptor make_physics_aero_descriptor();
NodeDescriptor make_physics_blast_descriptor();
NodeDescriptor make_physics_engine_descriptor();
NodeDescriptor make_texture_descriptor();
NodeDescriptor make_tone_descriptor();
NodeDescriptor make_motion_descriptor();
NodeDescriptor make_recorder_descriptor();
NodeDescriptor make_drift_descriptor();

// Mode-frequency model shared by the modal resonator and its validator.
enum class ModeModel : int { Harmonic = 0, Bar = 1, Membrane = 2, Bell = 3 };
inline constexpr int kMaxModes = 32;
double modal_base_ratio(ModeModel model, int k) noexcept;            // k = 0..kMaxModes-1
double modal_ratio(ModeModel model, int k, double inharmonicity) noexcept;

}  // namespace sonoforge::dsp
