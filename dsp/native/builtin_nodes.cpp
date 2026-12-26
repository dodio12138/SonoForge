#include "native_nodes.hpp"
#include "sonoforge/registry.hpp"
#include "sonoforge/version.hpp"

#if SONOFORGE_WITH_FAUST
namespace sonoforge {
void register_faust_nodes(NodeRegistry& registry);  // generated/faust_nodes.cpp
}
#endif

namespace sonoforge {

void register_builtin_nodes(NodeRegistry& registry) {
    using namespace dsp;
    registry.add(make_sine_descriptor());
    registry.add(make_noise_descriptor());
    registry.add(make_impact_exciter_descriptor());
    registry.add(make_modal_resonator_descriptor());
    registry.add(make_envelope_ad_descriptor());
    registry.add(make_svf_descriptor());
    registry.add(make_mix_descriptor());
    registry.add(make_mono_to_stereo_descriptor());
    registry.add(make_output_descriptor());
    registry.add(make_friction_descriptor());
    registry.add(make_wind_descriptor());
    registry.add(make_crackle_descriptor());
    registry.add(make_periodic_descriptor());
    registry.add(make_room_descriptor());
    registry.add(make_mode_table_descriptor());
    registry.add(make_noise_bank_descriptor());
    registry.add(make_stereo_width_descriptor());
    registry.add(make_graphic_eq_descriptor());
    registry.add(make_physics_impact_descriptor());
    registry.add(make_physics_friction_descriptor());
    registry.add(make_space_descriptor());
    registry.add(make_third_octave_eq_descriptor());
    registry.add(make_physics_liquid_descriptor());
    registry.add(make_physics_aero_descriptor());
    registry.add(make_physics_blast_descriptor());
    registry.add(make_physics_engine_descriptor());
    registry.add(make_texture_descriptor());
    registry.add(make_tone_descriptor());
    registry.add(make_motion_descriptor());
    registry.add(make_recorder_descriptor());
    registry.add(make_drift_descriptor());
#if SONOFORGE_WITH_FAUST
    register_faust_nodes(registry);
#endif
}

}  // namespace sonoforge
