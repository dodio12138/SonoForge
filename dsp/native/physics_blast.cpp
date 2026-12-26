// sf.physics.blast — impulsive pressure waves: gunshots, explosions, thunder.
//
// A blast wave reaching a listener has the Friedlander shape
//   p(t) = P (1 - t/T) exp(-b t / T),  t >= 0
// (a sharp rise, a positive phase of duration T, then a weaker negative
// phase). By Hopkinson-Cranz scaling T and the peak grow with the cube root
// of the charge energy W, and the peak falls ~1/r with distance; on the way,
// air and the wave's own non-linear ageing remove high frequencies, and the
// ground adds a delayed image.
//   gunshot    small W (muzzle blast, T ~ 1 ms); optional supersonic bullet
//              crack (an N-wave); short room/outdoor tail. A bullet of speed
//              V > c drags a Mach cone. For a listener x down range and m to
//              the side of the trajectory (x^2 + m^2 = distance^2) the cone
//              arrives at x / V + m sqrt(1/c^2 - 1/V^2), the muzzle blast at
//              distance / c. Whitham's far field: peak ~ m^-3/4, duration
//              1.82 M m^1/4 d / (c (M^2 - 1)^3/8 l^1/4) for calibre d, length l
//              (0.18 ms at m = 3 m, M = 2.3, 7.8 x 28 mm).
//   explosion  large W (T tens of ms), a low rumble that decays over seconds
//              and falling debris
//   thunder    hundreds of N-waves from points along a tortuous lightning
//              channel `channel_km` long, each arriving after r/c with
//              amplitude ~1/r and low-passed by its distance: the rolling
//              rumble of thunder (Few 1969; Ribner & Roy 1982)
// No two shots are alike (`variation`): the charge and burn vary, turbulence on
// the path scatters the front into a few arrivals within ~0.2 ms x
// sqrt(distance / 25 m) and scintillates its level, the ground hop changes.
// `reflections` adds echoes off the surroundings; their geometry is fixed per
// node seed (the same place), with a small shot-to-shot spread.
// Triggered; seeded; block-size independent; no allocation after construction.

#include <algorithm>
#include <array>
#include <cmath>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

constexpr int kMaxPulses = 512;
constexpr int kMaxReflections = 12;
constexpr double kC = 343.0;

enum Kind : int { kGunshot, kExplosion, kThunder };
enum P : uint32_t { kKind, kEnergy, kDistance, kHeight, kGround, kCrackDb, kRumbleDb, kRumbleS, kDebris, kChannelKm,
                    kPulses, kGainDb, kVariation, kReflections, kReflectDb, kBulletSpeed, kMissDistance, kParamCount };

class Blast final : public SegmentedNode {
public:
    explicit Blast(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        n_ = 0;
        clock_ = 0;
        rng_.reseed(derive_seed(seed_, 0x626c6173ull));
        lp1_ = lp2_ = rl1_ = rl2_ = 0.0;
        rumble_env_ = rumble_att_ = 0.0;
        hp_x_ = hp_y_ = 0.0;
        debris_left_ = 0;
        debris_amp_ = 0.0;
        roll_.configure(1.5, sample_rate());
        roll_.reset(derive_seed(seed_, 0x726f6c6cull));
    }

    void on_trigger(uint32_t, uint64_t event_id) noexcept override {
        Random r(derive_seed(seed_, event_id));
        const double sr = sample_rate();
        const int kind = static_cast<int>(param(kKind));
        const double w = param(kEnergy);                    // kg TNT equivalent
        const double dist = std::max(1.0, param(kDistance));
        if (kind == kThunder) {
            // Points along a tortuous channel: distances from `distance` to
            // distance + channel length (the far end is heard last).
            const int np = std::clamp(static_cast<int>(param(kPulses)), 10, kMaxPulses - 8);
            const double len = param(kChannelKm) * 1000.0;
            for (int i = 0; i < np; ++i) {
                // Tortuosity: clusters of segments at similar distance.
                const double u = std::pow(r.next_unit(), 1.5);
                const double ri = dist + len * u * (0.7 + 0.3 * r.next_unit());
                const double t = (ri - dist) / kC;
                const double dur = 0.004 + 0.02 * r.next_unit();          // N-wave length (s)
                add(static_cast<double>(clock_) + t * sr, dur * sr, (dist / ri) * (0.3 + 0.7 * r.next_unit()), kNWave, air_cutoff(ri));
            }
            rumble_env_ += 0.6;
            rumble_att_ = 0.0;
            return;
        }
        // Shot-to-shot spread. Level: 1 dB of scintillation on top of the
        // charge; the burn also changes the duration and the decay constant b.
        const double var = param(kVariation);
        auto g = [&] { return std::clamp(next_gaussian(r), -2.5, 2.5); };
        const double cube_w = std::cbrt(w) * std::exp(0.03 * var * g());
        // Hopkinson-Cranz: durations ~ (W / W0)^(1/3); W0 = 1 g (small arms,
        // T ~ 0.9 ms) or 1 kg (explosives, T ~ 6 ms); the positive phase
        // lengthens slowly with distance as the wave ages.
        const double ref = kind == kGunshot ? 10.0 * cube_w : cube_w;
        const double T = (kind == kGunshot ? 0.0009 : 0.006) * ref * std::pow(dist / 10.0, 0.15) * std::exp(0.15 * var * g()) * sr;
        const double b = 1.5 * std::exp(0.2 * var * g());
        const double peak = ref * 10.0 / dist * std::exp(0.115 * var * g());
        double at = static_cast<double>(clock_);
        if (kind == kGunshot && param(kCrackDb) > -79.0) {
            const double V = std::max(1.02 * kC, param(kBulletSpeed) * std::exp(0.01 * var * g()));
            const double miss = std::min(0.95 * dist, param(kMissDistance) * std::exp(0.15 * var * g()));
            const double mach = V / kC, beta2 = mach * mach - 1.0;
            const double x = std::sqrt(dist * dist - miss * miss);
            const double lead = dist / kC - x / V - miss * std::sqrt(1.0 / (kC * kC) - 1.0 / (V * V));
            // The cone reaches the listener only if the ray (at the Mach angle)
            // left the trajectory after the muzzle.
            if (x > miss / std::sqrt(beta2)) {
                const double dur = 1.82 * mach * std::pow(miss, 0.25) * 0.0078 / (kC * std::pow(beta2, 0.375) * std::pow(0.028, 0.25));
                // Level: crack_db is relative to the muzzle blast at 30 m, for
                // a bullet passing at 3 m.
                const double amp = ref * (10.0 / 30.0) * std::pow(3.0 / miss, 0.75) * std::pow(10.0, param(kCrackDb) / 20.0);
                add(at + std::max(0.0, -lead) * sr, dur * sr, amp, kNWave, air_cutoff(miss));
                at += std::max(0.0, lead) * sr;
            }
        }
        at += 0.0003 * var * r.next_unit() * sr;
        // Direct wave, split by turbulence into a main and two weak arrivals.
        const double scatter = 0.0002 * std::sqrt(std::min(dist, 2500.0) / 25.0) * sr;
        double rest = 1.0;
        for (int k = 0; k < 2; ++k) {
            const double share = 0.3 * std::min(1.5, var) * r.next_unit();
            const double late = -std::log(1.0 - r.next_unit());
            rest -= share;
            if (share > 0.0) add(at + scatter * std::min(5.0, late), T, peak * share, kFriedlander, 0.0, b);
        }
        add(at, T, peak * rest, kFriedlander, 0.0, b);
        // Ground image: path difference for source / listener at `height`.
        const double h = param(kHeight) * std::exp(0.05 * var * g());
        const double ground = std::min(1.0, param(kGround) * std::exp(0.12 * var * g()));
        const double extra = std::sqrt(dist * dist + 4.0 * h * h) - dist;
        if (ground > 0.0) add(at + extra / kC * sr, T, peak * ground, kFriedlander, 0.0, b);
        // Echoes: extra path 4 .. 120 m, 1/r, duller and smeared by rough
        // surfaces (walls, trees, slopes).
        const int nr = std::clamp(static_cast<int>(param(kReflections)), 0, kMaxReflections);
        if (param(kReflectDb) > -79.0) {
            Random place(derive_seed(seed_, 0x706c616365ull));
            for (int k = 0; k < nr; ++k) {
                const double path = 4.0 * std::pow(30.0, place.next_unit()) * std::exp(0.02 * var * g());
                const double db = param(kReflectDb) - 8.0 * place.next_unit() + 3.0 * var * g();
                const double fc = 1500.0 * std::pow(4.0, place.next_unit());
                const double smear = 1.0 + 1.5 * place.next_unit();
                add(at + path / kC * sr, T * smear, peak * dist / (dist + path) * std::pow(10.0, db / 20.0),
                    kFriedlanderEcho, fc, b);
            }
        }
        rumble_env_ += peak * (kind == kExplosion ? 1.0 : 0.15) * std::exp(0.17 * var * g());   // 1.5 dB
        rumble_att_ = 0.0;
        if (kind == kExplosion) {
            debris_left_ = std::clamp(static_cast<int>(param(kDebris)), 0, 400);
            debris_clock_ = 0;
            // Fragments land around the crater: their sound follows the blast
            // (cube-root energy, 1/r); 0.06 = -24 dB re its peak.
            debris_amp_ = 0.06 * peak;
        }
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        float* out = output_channel(io, 0, 0);
        if (out == nullptr) return;
        const double sr = sample_rate();
        const double dist = std::max(1.0, param(kDistance));
        // Distance low-pass (air absorption and ageing of the shock).
        const double fc = std::clamp(18000.0 / (1.0 + dist / 40.0), 150.0, 0.45 * sr);
        const double a = 1.0 - std::exp(-kTwoPi * fc / sr);
        const double rumble_g = param(kRumbleDb) <= -79.0 ? 0.0 : std::pow(10.0, param(kRumbleDb) / 20.0);
        const double rdecay = std::exp(-6.9 / (std::max(0.05, param(kRumbleS)) * sr));
        const double ratt = 1.0 - std::exp(-1.0 / (0.03 * sr));
        const double ra = 1.0 - std::exp(-kTwoPi * (static_cast<int>(param(kKind)) == kGunshot ? 1800.0 : 250.0) / sr);
        const double hp = std::exp(-kTwoPi * 20.0 / sr);   // microphone: no DC
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        const double ng = white_noise_gain(sr);
        const double roll_db = 3.0 * param(kVariation);   // rolling of the rumble
        for (uint32_t i = 0; i < count; ++i) {
            double y = 0.0;
            for (int k = 0; k < n_; ++k) {
                Pulse& p = pulses_[static_cast<size_t>(k)];
                const double t = (static_cast<double>(clock_) - p.at) / p.len;   // in units of T
                if (t < 0.0) continue;
                double v = p.kind == kNWave ? (t < 1.0 ? p.amp * (1.0 - 2.0 * t) : 0.0)   // +P .. -P
                                            : p.amp * (1.0 - t) * std::exp(-p.b * t);
                if (p.kind != kFriedlander) {   // low-passed per pulse by its path
                    p.lp += p.a * (v - p.lp);
                    v = p.lp;
                }
                y += v;
                if (t > 8.0) p.done = true;
            }
            compact();
            const double roll = roll_.next();
            // Rumble: low-passed noise with a 30 ms swell and a long decay
            // (heard through the same distance low-pass as the blast).
            if (rumble_g > 0.0 && (rumble_env_ > 1e-7)) {
                rumble_att_ += ratt * (1.0 - rumble_att_);
                const double w = ng * static_cast<double>(rng_.next_bipolar());
                rl1_ += ra * (w - rl1_);
                rl2_ += ra * (rl1_ - rl2_);
                y += rumble_g * rumble_env_ * rumble_att_ * rl2_ * 4.0 * (roll_db > 0.0 ? lognormal_gain(roll_db, roll) : 1.0);
                rumble_env_ *= rdecay;
            }
            lp1_ += a * (y - lp1_);
            lp2_ += a * (lp1_ - lp2_);
            const double out_v = lp2_;
            // Falling debris after an explosion.
            if (debris_left_ > 0) {
                const double t = static_cast<double>(debris_clock_++) / sr;
                const double p = debris_left_ / (1.5 * sr) * std::exp(-t / 1.2);
                if (rng_.next_unit() < p) {
                    // Scattered +-30 % in distance.
                    const double near = 0.7 + 0.6 * rng_.next_unit();
                    const double len = (0.0003 + 0.001 * rng_.next_unit()) * sr;
                    add(static_cast<double>(clock_) + 1.0, len, debris_amp_ / near * (0.2 + rng_.next_unit()), kFriedlander, 0.0);
                    --debris_left_;
                }
                if (t > 6.0) debris_left_ = 0;
            }
            hp_y_ = hp * (hp_y_ + out_v - hp_x_);
            hp_x_ = out_v;
            out[offset + i] = static_cast<float>(soft_ceiling(hp_y_ * gain));
            ++clock_;
        }
        if (std::fabs(lp2_) < 1e-25) lp1_ = lp2_ = 0.0;
        if (std::fabs(rl2_) < 1e-25) rl1_ = rl2_ = 0.0;
        if (std::fabs(hp_y_) < 1e-25) hp_x_ = hp_y_ = 0.0;
    }

private:
    enum PulseKind : int { kFriedlander, kNWave, kFriedlanderEcho };
    struct Pulse {
        double at = 0;   // arrival (samples, fractional)
        double len = 1, amp = 0, b = 1.5, lp = 0, a = 1;
        int kind = kFriedlander;
        bool done = false;
    };
    static double air_cutoff(double dist) noexcept { return 12000.0 / (1.0 + dist / 300.0); }
    void add(double at, double len, double amp, PulseKind kind, double cutoff_hz, double b = 1.5) noexcept {
        if (n_ >= kMaxPulses) return;
        Pulse& p = pulses_[static_cast<size_t>(n_++)];
        p = Pulse{};
        p.at = at;
        p.len = std::max(1.0, len);
        p.amp = amp;
        p.b = b;
        p.kind = kind;
        p.a = 1.0 - std::exp(-kTwoPi * std::clamp(cutoff_hz, 60.0, 0.45 * sample_rate()) / sample_rate());
    }
    void compact() noexcept {
        int j = 0;
        for (int k = 0; k < n_; ++k) {
            if (!pulses_[static_cast<size_t>(k)].done) pulses_[static_cast<size_t>(j++)] = pulses_[static_cast<size_t>(k)];
        }
        n_ = j;
    }

    uint64_t seed_;
    std::array<Pulse, kMaxPulses> pulses_{};
    int n_ = 0;
    uint64_t clock_ = 0;
    Random rng_;
    double lp1_ = 0, lp2_ = 0, rl1_ = 0, rl2_ = 0, rumble_env_ = 0, rumble_att_ = 0, hp_x_ = 0, hp_y_ = 0;
    int debris_left_ = 0;
    uint64_t debris_clock_ = 0;
    double debris_amp_ = 0.0;
    SlowNoise roll_;
};

}  // namespace

NodeDescriptor make_physics_blast_descriptor() {
    NodeDescriptor d;
    d.type = "sf.physics.blast";
    d.node_version = 1;
    d.label = "Blast wave";
    d.category = "physics";
    d.description = "Friedlander blast waves with cube-root energy scaling: gunshot (+ bullet crack), explosion "
                    "(+ rumble, debris), thunder (N-waves along a tortuous channel).";
    d.ports = {event_in("trigger"), audio_out("audio_out", 1)};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        enum_param("kind", "Type", {"gunshot", "explosion", "thunder"}, 0, false),
        f("energy_kg", "Energy (TNT)", "kg", 0.001, 1e-5, 1000.0, "log", "Charge energy; durations scale with its cube root."),
        f("distance_m", "Distance", "m", 30.0, 1.0, 20000.0, "log"),
        f("height_m", "Height", "m", 1.5, 0.0, 100.0, "linear", "Source / listener height for the ground reflection."),
        f("ground_reflect", "Ground reflection", "ratio", 0.6, 0.0, 1.0),
        f("crack_db", "Bullet crack", "dB", -80.0, -80.0, 12.0, "linear", "gunshot: supersonic bullet N-wave re the muzzle blast at 30 m (-80 = subsonic)."),
        f("rumble_db", "Rumble", "dB", -12.0, -80.0, 24.0),
        f("rumble_s", "Rumble decay", "s", 1.5, 0.05, 20.0, "log"),
        int_param("debris", "Debris", "count", 60, 0, 400, false),
        f("channel_km", "Channel length", "km", 3.0, 0.1, 20.0, "log", "thunder"),
        int_param("pulses", "N-waves", "count", 300, 10, 500, false, "thunder"),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 40.0),
        f("variation", "Shot-to-shot variation", "ratio", 1.0, 0.0, 3.0, "linear", "Shot-to-shot spread of charge, waveform, turbulence, ground hop and echoes (0 = identical)."),
        int_param("reflections", "Echoes", "count", 5, 0, kMaxReflections, false, "gunshot / explosion: echoes off the surroundings (geometry fixed by the seed)."),
        f("reflect_db", "Echo level", "dB", -14.0, -80.0, 0.0, "linear", "Level of the strongest echo re the direct wave (-80 = off)."),
        f("bullet_mps", "Bullet speed", "m/s", 800.0, 350.0, 1500.0, "log", "gunshot with crack: mean bullet speed; sets how early the crack arrives."),
        f("miss_m", "Miss distance", "m", 3.0, 0.3, 500.0, "log", "gunshot with crack: closest distance of the trajectory to the listener."),
    };
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<Blast>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
