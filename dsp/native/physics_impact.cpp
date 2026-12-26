// sf.physics.impact — a "physics island" for struck, dropped, rattling and
// breaking solid objects (docs/research report, P1 + P2 + P4).
//
// Inside one node, every (over)sample:
//   strikers (rigid mass m_h, velocity v)  --Hunt-Crossley contact-->  object
//   object  = bank of state-space modes with modal mass (sf.resonator.modes-
//             style table measured from a recording, or a parametric model)
//   support = optional second modal body in series under the object (table,
//             floor, door frame); the same contact force drives it
//   the contact force also drives a high-frequency noise continuum whose
//   octave bands decay with the object's own damping law (fitted to the
//   modes), and a rigid-body "acceleration click" ~ force.
// The contact step conserves energy at any step length (physics_core.hpp). A
// striker stays until it moves away and the ringing surface cannot reach it any
// more; until then weight and hand push it back, so an object that swings back
// is hit again. Every landing draws its own position, hardness and noise.
// The graph stays acyclic: the feedback loop lives inside this node.
//
// Process layer (`pattern`), all seeded per event:
//   bounce   — first impact at `velocity`; each rebound leaves with the speed
//              the contact gave it (at most restitution x the impact speed,
//              x irregularity), flies 2 v / g and lands with that speed
//   periodic — escapement / gear: hits at rate_hz with jitter, accents, swing
//              and clusters of micro-contacts (clocks, sewing machines);
//              runs continuously, triggers are ignored
//   crumple  — a stream of micro-impacts with exponentially distributed
//              energies (crushing, rattling, settling)
//   break    — a short, hard crack into the object, which then loses most of
//              its ring, plus fragments: smaller copies of the object
//              (frequency / size, decay x sqrt(size)) that fall and bounce
// Old heuristics map onto physics: contact_ms -> stiffness k (contact time at
// 1 m/s), bounce_softening -> automatic (contact time ~ v^-1/5 for Hertz),
// polarity_seed -> mode-shape sign at the contact, glide -> tension
// modulation driven by the modal energy, debris -> crumple / break.

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "physics_core.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp {
namespace {

using physics::DampingLaw;
using physics::kJRef;
using physics::Striker;

constexpr int kTable = 64;           // table modes
constexpr int kObjModes = 2 * kTable; // + doublet partners
constexpr int kPool = 8;               // strikers that can be at the object at once
constexpr int kFragModes = 8;
constexpr int kMaxFrags = 12;
constexpr int kMaxSup = 8;
constexpr int kBands = 9;
constexpr int kQueue = 320;

enum Pattern : int { kBounce = 0, kPeriodic = 1, kCrumple = 2, kBreak = 3 };
enum Source : int { kSrcTable = 0, kSrcHarmonic = 1, kSrcBar = 2, kSrcMembrane = 3, kSrcBell = 4 };

enum P : uint32_t {
    kPattern, kVelocity, kVelocityJitter, kContactMs, kAlpha, kDissipation, kHammerMass, kObjectMass, kClickDb,
    kBounces, kRestitution, kIrregularity, kGapScale, kPositionJitter,
    kSource, kFundamental, kModeCount, kBaseT60, kInharm, kPitch, kDecay, kDampSlope, kTilt, kPolarity, kGlide,
    kBeatHz, kBeatDepth, kRadiation,
    kNoiseDb, kNoiseDecay, kEarlyDb, kEarlyMs,
    kSupDb, kSupHz, kSupT60, kSupMass, kSupModes,
    kRate, kRateJitter, kAccentEvery, kAccentGain, kSwing, kCluster, kClusterMs, kClusterShape,
    kGrains, kGrainMs, kFragments, kFragSpread,
    kGainDb,
    kTimingJitter, kContactJitter, kModeJitter, kWobbleCents, kWobbleHz, kRateWander,
    kNoiseJitter, kPress, kHoldMs,
    kBand0,                               // 9 x (noise band level dB, T60 ms; 0 = damping law)
    kTable0 = kBand0 + 3 * kBands,        // 64 x (hz, t60, db)
    kParamCount = kTable0 + 3 * kTable
};
inline uint32_t mode_hz(int k) { return kTable0 + 3 * static_cast<uint32_t>(k); }

bool affects_modes(uint32_t i) {
    return i == kObjectMass || (i >= kSource && i <= kRadiation) || i >= kTable0 ||
           (i >= kSupDb && i <= kSupModes);
}
bool affects_noise(uint32_t i) { return (i >= kNoiseDb && i <= kEarlyMs) || (i >= kBand0 && i < kTable0); }

class PhysicsImpact final : public SegmentedNode {
public:
    explicit PhysicsImpact(uint64_t seed) : SegmentedNode(kParamCount), seed_(seed) {}

protected:
    void on_reset() noexcept override {
        hit_.clear();
        for (auto& fr : frag_) fr.clear();
        queue_n_ = 0;
        clock_ = 0;
        periodic_countdown_ = 0.0;
        hit_index_ = 0;
        noise_.reset(derive_seed(seed_, 0x6e6f697365ull));
        wob_rng_.reseed(derive_seed(seed_, 0x776f62ull));
        wob1_ = wob2_ = wander_ = 0.0;
        lag_ = 0;
        hit_.obj.detune.fill(1.0);
        hit_.obj.freq_factor = 1.0;
        click_hp_ = click_x1_ = 0.0;
        e_peak_ = 0.0;
        v_gesture_ = 1.0;
        broken_ = false;
        frags_active_ = 0;
        update_modes();
        update_noise();
    }
    void on_parameter(uint32_t i, double) noexcept override {
        if (affects_modes(i)) modes_dirty_ = true;
        if (affects_noise(i)) noise_dirty_ = true;
    }

    void on_trigger(uint32_t, uint64_t event_id) noexcept override {
        const int pattern = static_cast<int>(param(kPattern));
        if (pattern == kPeriodic) return;
        lag_ = 0;
        const uint64_t gesture = derive_seed(seed_, event_id);
        Random r(gesture);
        const double v0 = param(kVelocity) * (1.0 + param(kVelocityJitter) * (r.next_unit() - 0.5));
        v_gesture_ = v0;
        e_peak_ = 0.0;
        if (broken_) {   // a new gesture gets a whole object again
            broken_ = false;
            modes_dirty_ = true;
        }
        if (modes_dirty_) update_modes();   // the hits and fragments below are cut from the current object
        rehit(r);
        if (param(kTimingJitter) > 0.0) lag_ = static_cast<uint64_t>(param(kTimingJitter) / 1000.0 * sample_rate() * r.next_unit());
        if (pattern == kBounce) {
            // Touch-down cluster: a real object rarely meets the surface at one
            // point; `cluster` micro-contacts over `cluster_ms` (shape > 0:
            // light touches before the main contact, < 0: the main contact
            // first, then rattles). The loudest one carries the rebounds.
            const int n = std::clamp(static_cast<int>(param(kCluster)), 1, 32);
            const double span = param(kClusterMs) * sample_rate() / 1000.0;
            const double shape = param(kClusterShape);
            for (int k = 0; k < n; ++k) {
                double p = n > 1 ? static_cast<double>(k) / (n - 1) : 0.0;
                if (k > 0 && k < n - 1) p += (r.next_unit() - 0.5) * 0.6 / (n - 1);
                const double lv = shape >= 0.0 ? std::pow(8.0, shape * (p - 1.0)) : std::pow(8.0, shape * p);
                const bool main = n == 1 || (shape >= 0.0 ? k == n - 1 : k == 0);
                const double amp = main ? 1.0 : lv * (0.6 + 0.4 * r.next_unit());
                push(clock_ + static_cast<uint64_t>(std::max(0.0, p * span)), 0, v0 * std::sqrt(amp),
                     main ? static_cast<int>(param(kBounces)) : 0, derive_seed(gesture, static_cast<uint64_t>(k)));
            }
        } else if (pattern == kCrumple) {
            const int n = std::clamp(static_cast<int>(param(kGrains)), 1, 256);
            const double span = param(kGrainMs) * sample_rate() / 1000.0;
            for (int i = 0; i < n; ++i) {
                const double u = r.next_unit();
                const double t = i == 0 ? 0.0 : span * u;
                // Exponentially distributed energy (mean 1/1.45), clipped as in crumpling models.
                const double e = std::clamp(-std::log(std::max(1e-9, 1.0 - r.next_unit())) / 1.45, 0.1, 10.0);
                const double vel = v0 * std::sqrt(e) * (1.0 - 0.6 * t / std::max(1.0, span)) * (i == 0 ? 1.4 : 0.6);
                push(clock_ + static_cast<uint64_t>(t), 0, vel, 0, derive_seed(gesture, static_cast<uint64_t>(i)));
            }
        } else if (pattern == kBreak) {
            start_break(r, v0, gesture);
        }
        lag_ = 0;   // later pushes (rebounds) are timed from their own contacts
    }

    void render(const NodeIO& io, uint32_t offset, uint32_t count) noexcept override {
        if (modes_dirty_) update_modes();
        if (noise_dirty_) update_noise();
        float* out = output_channel(io, 0, 0);
        float* fout = output_channel(io, 1, 0);
        const double sr = sample_rate();
        const int pattern = static_cast<int>(param(kPattern));
        const double click = param(kClickDb) <= -79.0 ? 0.0 : std::pow(10.0, param(kClickDb) / 20.0);
        const double gain = std::pow(10.0, param(kGainDb) / 20.0);
        const double glide = param(kGlide);
        const double wobble = param(kWobbleCents);
        const double wob_a = 1.0 - std::exp(-kTwoPi * param(kWobbleHz) * 32.0 / sr);
        const double wob_norm = std::sqrt(3.0 / std::max(1e-9, wob_a));
        const double fnorm = 1e-3 / kJRef;   // force normalisation: F * 1 ms / (0.05 kg * 1 m/s)
        const double hp = std::exp(-kTwoPi * 120.0 / sr);
        for (uint32_t i = 0; i < count; ++i) {
            if (pattern == kPeriodic) periodic_tick(sr);
            while (queue_n_ > 0 && queue_[0].at <= clock_) start_impact(pop(), sr);

            double fn = hit_.tick(sr);
            if (hit_.active > 0) {
                for (int s = 0; s < kPool; ++s) {
                    if (hit_.departed(s)) end_contact(0, s);
                }
            }
            double y = hit_.obj.output();
            if (hit_.sup_on) y += hit_.sup.output();
            // Fragments: each falls onto a rigid floor.
            for (int fi = 0; fi < frags_active_; ++fi) {
                auto& fr = frag_[static_cast<size_t>(fi)];
                fn += fr.tick(sr);
                if (fr.departed(0)) end_contact(fi + 1, 0);
                y += fr.obj.output();
            }
            fn *= fnorm;   // normalised contact force (mean over the sample)

            // Acceleration noise of the rigid bodies: a compact body radiates
            // ~ volume x acceleration = force / density, so it follows the force
            // (high-passed: poor radiation at low frequencies).
            if (click > 0.0) {
                click_hp_ = hp * (click_hp_ + fn - click_x1_);
                click_x1_ = fn;
                y += click * click_hp_;
            }
            if (noise_.on()) y += noise_.sample(fn);
            if (!(std::fabs(y) < kInsane)) {   // also catches NaN
                silence();
                y = fn = 0.0;
            }
            if (out != nullptr) out[offset + i] = static_cast<float>(physics::output_guard(y * gain));
            if (fout != nullptr) fout[offset + i] = static_cast<float>(physics::output_guard(fn));

            // Tension modulation (frequencies rise with the stored modal energy,
            // relative to the gesture's peak, scaled by velocity^2) and slow
            // random pitch wobble (no real resonance is a perfectly steady sine).
            if ((glide != 0.0 || wobble > 0.0) && (clock_ & 31u) == 0) {
                double cents = 0.0;
                if (glide != 0.0) {
                    const double e = hit_.obj.energy();
                    e_peak_ = std::max(e_peak_, e);
                    cents = e_peak_ > 0 ? glide * std::min(4.0, e / e_peak_ * v_gesture_ * v_gesture_) : 0.0;
                }
                if (wobble > 0.0) {
                    wob1_ += wob_a * (static_cast<double>(wob_rng_.next_bipolar()) - wob1_);
                    wob2_ += wob_a * (wob1_ - wob2_);
                    cents += wobble * wob2_ * wob_norm;
                }
                const double factor = std::pow(2.0, cents / 1200.0);
                if (std::fabs(factor - hit_.obj.freq_factor) > 3e-5) hit_.retune(factor, kJRef, sr);
            }
            ++clock_;
            if ((clock_ & 255u) == 0) {   // on the node's own clock: independent of the block size
                hit_.obj.flush_denormals();
                hit_.sup.flush_denormals();
                for (int fi = 0; fi < frags_active_; ++fi) frag_[static_cast<size_t>(fi)].obj.flush_denormals();
                noise_.flush();
            }
        }
    }

private:
    static constexpr double kInsane = 1e12;
    struct Pending {
        uint64_t at = 0;
        int target = 0;      // 0 = object, 1.. = fragment index + 1
        double velocity = 0;
        int bounces = 0;
        uint64_t id = 0;     // random stream of this landing
        bool crack = false;  // fracture: 30x stiffer, one contact
    };

    // Last resort: drop every moving part, keep the settings and the queue.
    void silence() noexcept {
        hit_.clear();
        for (auto& fr : frag_) fr.clear();
        noise_.clear();
        click_hp_ = click_x1_ = 0.0;
        e_peak_ = 0.0;
    }

    // ------------------------------------------------------------ event queue
    void push(uint64_t at, int target, double velocity, int bounces, uint64_t id, bool crack = false) noexcept {
        if (queue_n_ >= kQueue || velocity <= 1e-5) return;
        at += lag_;   // timing jitter of the current gesture
        int i = queue_n_++;
        while (i > 0 && queue_[static_cast<size_t>(i - 1)].at > at) {
            queue_[static_cast<size_t>(i)] = queue_[static_cast<size_t>(i - 1)];
            --i;
        }
        queue_[static_cast<size_t>(i)] = Pending{at, target, velocity, bounces, id, crack};
    }
    Pending pop() noexcept {
        Pending p = queue_[0];
        for (int i = 1; i < queue_n_; ++i) queue_[static_cast<size_t>(i - 1)] = queue_[static_cast<size_t>(i)];
        --queue_n_;
        return p;
    }

    // ------------------------------------------------------------ contacts
    // A free striker, or the least busy one (its rebounds are kept).
    int free_slot() noexcept {
        int best = 0;
        double cost = 1e300;
        for (int s = 0; s < kPool; ++s) {
            const Striker& k = hit_.strikers[static_cast<size_t>(s)];
            if (!k.active) return s;
            const double c = !k.touched ? 1e200 : k.c.d <= 0.0 ? 0.0 : k.c.pot + 0.5 * k.mass * k.v * k.v;
            if (c < cost) {
                cost = c;
                best = s;
            }
        }
        end_contact(0, best);
        return best;
    }

    void start_impact(const Pending& p, double sr) noexcept {
        if (p.target > frags_active_) return;
        const double alpha = param(kAlpha);
        Random r(p.id);
        const double soft = 1.0 + param(kContactJitter) * (2.0 * r.next_unit() - 1.0);   // hit-to-hit contact variation
        const double t_ref = param(kContactMs) / 1000.0 * soft / (p.crack ? std::pow(30.0, 1.0 / (alpha + 1.0)) : 1.0);
        const int slot = p.target == 0 ? free_slot() : 0;
        Striker& s = p.target == 0 ? hit_.strikers[static_cast<size_t>(slot)]
                                   : frag_[static_cast<size_t>(p.target - 1)].strikers[0];
        s.mass = p.target == 0 ? param(kHammerMass) : frag_[static_cast<size_t>(p.target - 1)].obj.mass;
        s.law = physics::ContactLaw{physics::hc_stiffness(t_ref, alpha, s.mass), alpha, param(kDissipation)};
        s.v = s.v_in = p.velocity;
        s.bounces_left = p.bounces;
        s.id = p.id;
        s.one_shot = p.crack;
        // Gravity (and the hand) keep pushing the striker towards the object,
        // so that it stays for micro-collisions; after `hold_ms` it is lifted.
        s.accel = physics::kGravity + (p.target == 0 ? param(kPress) / s.mass : 0.0);
        double hold = param(kHoldMs) / 1000.0;
        if (static_cast<int>(param(kPattern)) == kPeriodic) hold = std::min(hold, 0.5 / param(kRate));
        s.hold = static_cast<uint64_t>(hold * sr);
        s.max_life = s.hold + static_cast<uint64_t>(0.25 * sr);
        const double j = param(kPositionJitter);
        if (p.target == 0) {
            // Where it lands: uniform in a disc around the nominal point.
            const double rad = j * physics::StrikeShapes<kObjModes>::kReach * std::sqrt(r.next_unit());
            const double ang = kTwoPi * r.next_unit();
            s.dx = rad * std::cos(ang);
            s.dy = rad * std::sin(ang);
            fill_shape(slot);
            hit_.land(slot, t_ref, sr);
            vary_noise(slot, r);
        } else {
            auto& fr = frag_[static_cast<size_t>(p.target - 1)];
            for (int k = 0; k < fr.obj.n; ++k) {   // a tumbling fragment lands on another edge every time
                const size_t i = static_cast<size_t>(k);
                fr.shape[0][i] = fr.obj.phi[i] * (1.0 + j * (2.0 * r.next_unit() - 1.0));
            }
            fr.land(0, t_ref, sr);
        }
    }

    // The striker has left (or its time is over). Rebound: it leaves with the
    // speed the contact really gave it; `restitution` caps the ratio to the
    // impact speed (losses outside the contact model), 1 = the contact alone.
    void end_contact(int target, int slot) noexcept {
        Striker& s = target == 0 ? hit_.strikers[static_cast<size_t>(slot)] : frag_[static_cast<size_t>(target - 1)].strikers[0];
        const Striker k = s;
        if (target == 0) hit_.remove(slot);
        else frag_[static_cast<size_t>(target - 1)].remove(0);
        if (k.one_shot) {
            broken_ = true;
            update_modes();   // the whole object stops ringing as a whole ...
            update_noise();   // ... now, not at the next block
            return;
        }
        if (k.bounces_left <= 0 || k.contacts == 0 || k.c.d > 0.0) return;
        const uint64_t id = derive_seed(k.id, 0x626f756e6365ull);
        Random r(derive_seed(id, 1));
        const double v_next = std::min(k.v_out, param(kRestitution) * k.v_in) * (1.0 - param(kIrregularity) * r.next_unit());
        if (v_next < 2e-3) return;   // settled
        const double flight = param(kGapScale) * 2.0 * v_next / k.accel * sample_rate();
        const double since = static_cast<double>(k.life - k.t_out);   // already in the air
        push(clock_ + static_cast<uint64_t>(std::max(1.0, flight - since)), target, v_next, k.bounces_left - 1, id);
    }

    // Contact weights of one landing: mode-shape sign x change with the position.
    void fill_shape(int slot) noexcept {
        const Striker& s = hit_.strikers[static_cast<size_t>(slot)];
        auto& ph = hit_.shape[static_cast<size_t>(slot)];
        const bool moved = s.dx != 0.0 || s.dy != 0.0;
        for (int k = 0; k < hit_.obj.n; ++k) {
            const size_t i = static_cast<size_t>(k);
            ph[i] = hit_.obj.phi[i] * (moved ? shapes_.ratio(k, s.dx, s.dy) : 1.0);
        }
    }

    // The noise bands follow the strike position like the resolved modes in
    // the same octave (a strike on their node silences both), plus a draw for
    // the modes that are not resolved.
    void vary_noise(int slot, Random& r) noexcept {
        if (!noise_.on()) return;
        std::array<double, kBands> num{}, den{}, known{};
        const auto& ph = hit_.shape[static_cast<size_t>(slot)];
        for (int k = 0; k < hit_.obj.n; ++k) {
            const size_t i = static_cast<size_t>(k);
            const int b = static_cast<int>(std::lround(std::log2(hit_.obj.f[i] / 1000.0))) + 4;
            if (b < 0 || b >= kBands) continue;
            const size_t bi = static_cast<size_t>(b);
            const double l2 = hit_.obj.level[i] * hit_.obj.level[i];
            num[bi] += l2 * ph[i] * ph[i];
            den[bi] += l2;
            known[bi] += 1.0;
        }
        for (size_t b = 0; b < kBands; ++b) num[b] = den[b] > 0.0 ? num[b] / den[b] : 1.0;
        noise_.vary(r, param(kNoiseJitter), num, known);
    }

    // Per-hit micro variation of the object: every mode a few cents off
    // (the object is held, supported or struck slightly differently).
    void rehit(Random& r) noexcept {
        const double c = param(kModeJitter);
        if (c <= 0.0) return;
        const auto held = hit_.hold_contacts();
        const auto w_before = hit_.obj.w;
        for (int k = 0; k < hit_.obj.n; ++k) hit_.obj.detune[static_cast<size_t>(k)] = std::exp2(c * (2.0 * r.next_unit() - 1.0) / 1200.0);
        hit_.obj.compute(sample_rate());
        hit_.obj.compute_output(kJRef);
        hit_.obj.keep_energy(w_before);
        hit_.release_contacts(held);
    }

    // ------------------------------------------------------------ patterns
    void periodic_tick(double sr) noexcept {
        if (periodic_countdown_ > 0.0) {
            periodic_countdown_ -= 1.0;
            return;
        }
        const uint64_t tick = derive_seed(seed_, 0x7469636bull + hit_index_);
        Random r(tick);
        const int every = std::max(1, static_cast<int>(param(kAccentEvery)));
        const bool accent = hit_index_ % static_cast<uint64_t>(every) == 0;
        const double level = accent ? 1.0 : 1.0 - param(kAccentGain);
        const double v0 = param(kVelocity) * (1.0 + param(kVelocityJitter) * (r.next_unit() - 0.5));
        v_gesture_ = v0;
        lag_ = 0;
        if (param(kTimingJitter) > 0.0) {   // never later than a quarter of a period
            lag_ = static_cast<uint64_t>(std::min(param(kTimingJitter) / 1000.0, 0.25 / param(kRate)) * sr * r.next_unit());
        }
        rehit(r);
        // The mechanism has one moving part: whatever still hovers from the last tick is back in its hand.
        for (int k = 0; k < kPool; ++k) {
            const Striker& h = hit_.strikers[static_cast<size_t>(k)];
            if (h.active && h.touched && h.c.d <= 0.0) hit_.remove(k);
        }
        // Tempo wander: a slowly drifting (smoothed random walk) rate.
        if (param(kRateWander) > 0.0) wander_ = 0.92 * wander_ + 0.08 * (2.0 * r.next_unit() - 1.0) * 3.0;
        const int n = std::clamp(static_cast<int>(param(kCluster)), 1, 32);
        const double span = param(kClusterMs) * sr / 1000.0;
        const double shape = param(kClusterShape);
        for (int k = 0; k < n; ++k) {
            double p = n > 1 ? static_cast<double>(k) / (n - 1) : 0.0;
            if (k > 0 && k < n - 1) p += (r.next_unit() - 0.5) * 0.6 / (n - 1);
            const double lv = shape >= 0.0 ? std::pow(8.0, shape * (p - 1.0)) : std::pow(8.0, shape * p);
            const double amp = lv * (k == 0 || n == 1 ? 1.0 : 0.6 + 0.4 * r.next_unit());
            push(clock_ + static_cast<uint64_t>(std::max(0.0, p * span)), 0, v0 * std::sqrt(level * amp), 0,
                 derive_seed(tick, static_cast<uint64_t>(k)));
        }
        const double swing = param(kSwing) * (hit_index_ % 2 == 0 ? 1.0 : -1.0);
        const double jit = 1.0 + 0.3 * param(kRateJitter) * (2.0 * r.next_unit() - 1.0);
        periodic_countdown_ = std::max(1.0, sr / param(kRate) * (1.0 + swing) * jit * (1.0 + param(kRateWander) * wander_)) - 1.0;
        ++hit_index_;
        lag_ = 0;
    }

    void start_break(Random& r, double v0, uint64_t gesture) noexcept {
        // Crack: short, very stiff contact (fracture impulse) into the whole object.
        push(clock_, 0, v0, 0, derive_seed(gesture, 0), true);
        // Fragments: scaled copies of the object's loudest modes.
        const int nf = std::clamp(static_cast<int>(param(kFragments)), 0, kMaxFrags);
        frags_active_ = nf;
        const double sr = sample_rate();
        const double spread = param(kFragSpread);
        // Loudest table modes (by |level|), up to kFragModes.
        std::array<int, kFragModes> pick{};
        int np = 0;
        for (int k = 0; k < table_n_ && np < kFragModes; ++k) pick[static_cast<size_t>(np++)] = k;
        for (int k = np; k < table_n_; ++k) {
            int weakest = 0;
            for (int a = 1; a < np; ++a) {
                if (std::fabs(hit_.obj.level[static_cast<size_t>(pick[static_cast<size_t>(a)])]) <
                    std::fabs(hit_.obj.level[static_cast<size_t>(pick[static_cast<size_t>(weakest)])])) weakest = a;
            }
            if (std::fabs(hit_.obj.level[static_cast<size_t>(k)]) > std::fabs(hit_.obj.level[static_cast<size_t>(pick[static_cast<size_t>(weakest)])])) {
                pick[static_cast<size_t>(weakest)] = k;
            }
        }
        const double span = param(kGrainMs) * sr / 1000.0;
        for (int fi = 0; fi < nf; ++fi) {
            frag_[static_cast<size_t>(fi)].clear();
            auto& b = frag_[static_cast<size_t>(fi)].obj;
            const double size = std::clamp((1.0 - spread * r.next_unit()) * (0.35 + 0.5 * r.next_unit()), 0.08, 1.0);
            b.mass = std::max(1e-4, param(kObjectMass) * size * size * size);
            b.freq_factor = 1.0;
            int n = 0;
            for (int a = 0; a < np; ++a) {
                const size_t src = static_cast<size_t>(pick[static_cast<size_t>(a)]);
                const double f = hit_.obj.f[src] / size;
                if (f >= 0.45 * sr) continue;
                const size_t d = static_cast<size_t>(n++);
                b.f[d] = f;
                b.t60[d] = std::max(0.003, hit_.obj.t60[src] * std::sqrt(size) * 0.7);
                b.level[d] = hit_.obj.level[src] * size;
                b.phi[d] = (r.next_unit() < 0.5 ? -1.0 : 1.0);
            }
            b.n = n;
            b.compute(sr);
            b.compute_output(kJRef);
            // Fall: first landing after a seeded delay, then a few bounces.
            const double delay = span * (0.08 + 0.92 * r.next_unit() * r.next_unit());
            const double vel = v0 * (0.25 + 0.5 * r.next_unit());
            push(clock_ + static_cast<uint64_t>(delay), fi + 1, vel, 1 + static_cast<int>(3.0 * r.next_unit()),
                 derive_seed(gesture, 1000 + static_cast<uint64_t>(fi)));
        }
    }

    // ------------------------------------------------------------ modes
    void update_modes() noexcept {
        modes_dirty_ = false;
        const double sr = sample_rate();
        physics::ObjectSpec spec;
        spec.source = static_cast<int>(param(kSource));
        spec.count = static_cast<int>(param(kModeCount));
        spec.fundamental = param(kFundamental);
        spec.base_t60 = param(kBaseT60);
        spec.inharm = param(kInharm);
        spec.pitch = param(kPitch);
        spec.decay = param(kDecay);
        spec.slope = param(kDampSlope);
        spec.tilt = param(kTilt);
        spec.radius = param(kRadiation);
        spec.beat_hz = param(kBeatHz);
        spec.beat_depth = param(kBeatDepth);
        spec.mass = param(kObjectMass);
        spec.polarity = static_cast<uint64_t>(param(kPolarity));
        spec.decay_factor = broken_ ? 0.12 : 1.0;
        const auto held = hit_.hold_contacts();
        const auto w_before = hit_.obj.w;
        const int n_before = hit_.obj.n;
        table_n_ = physics::build_object(hit_.obj, sign_, spec, [this](int k) {
            return physics::TableMode{param(mode_hz(k)), param(mode_hz(k) + 1), param(mode_hz(k) + 2)};
        }, sr);
        hit_.obj.compute(sr);
        hit_.obj.compute_output(kJRef);
        if (hit_.obj.n == n_before) hit_.obj.keep_energy(w_before);
        else hit_.obj.clear_beyond(std::min(n_before, hit_.obj.n));
        physics::SupportSpec sup;
        sup.db = param(kSupDb);
        sup.hz = param(kSupHz);
        sup.t60 = param(kSupT60);
        sup.mass = param(kSupMass);
        sup.modes = static_cast<int>(param(kSupModes));
        physics::build_support(hit_.sup, sup, sr, kJRef);
        hit_.sup_on = sup.on();
        shapes_.prepare(hit_.obj, spec.source, table_n_, derive_seed(seed_, 0x73706f74ull));
        for (int s = 0; s < kPool; ++s) {
            if (hit_.strikers[static_cast<size_t>(s)].active) fill_shape(s);
        }
        hit_.release_contacts(held);
        law_.fit(hit_.obj);
        noise_dirty_ = true;
    }

    void update_noise() noexcept {
        noise_dirty_ = false;
        physics::NoiseLayer::Settings s;
        for (int k = 0; k < kBands; ++k) {
            s.db[static_cast<size_t>(k)] = param(kBand0 + 3 * static_cast<uint32_t>(k));
            s.ms[static_cast<size_t>(k)] = param(kBand0 + 3 * static_cast<uint32_t>(k) + 1);
            s.early[static_cast<size_t>(k)] = param(kBand0 + 3 * static_cast<uint32_t>(k) + 2);
        }
        s.level_db = param(kNoiseDb);
        s.decay_scale = param(kNoiseDecay);
        s.early_db = param(kEarlyDb);
        s.early_ms = param(kEarlyMs);
        noise_.update(s, law_, sample_rate());
    }

    uint64_t seed_;
    physics::ContactIsland<kObjModes, kMaxSup, kPool> hit_;   // object, support, strikers
    std::array<physics::ContactIsland<kFragModes, 1, 1>, kMaxFrags> frag_{};
    physics::StrikeShapes<kObjModes> shapes_;
    std::array<double, kObjModes> sign_{};
    std::array<Pending, kQueue> queue_{};
    int queue_n_ = 0;
    int table_n_ = 0;
    int frags_active_ = 0;
    uint64_t clock_ = 0;
    double periodic_countdown_ = 0.0;
    uint64_t hit_index_ = 0;
    bool modes_dirty_ = true, noise_dirty_ = true;
    bool broken_ = false;
    double e_peak_ = 0.0, v_gesture_ = 1.0;
    DampingLaw law_;
    physics::NoiseLayer noise_;
    double click_hp_ = 0.0, click_x1_ = 0.0;
    uint64_t lag_ = 0;
    double wander_ = 0.0, wob1_ = 0.0, wob2_ = 0.0;
    Random wob_rng_;
};

}  // namespace

NodeDescriptor make_physics_impact_descriptor() {
    NodeDescriptor d;
    d.type = "sf.physics.impact";
    d.node_version = 1;
    d.label = "Physical Impact";
    d.category = "physics";
    d.description =
        "Physics island: a striker hits a modal object through a Hunt-Crossley contact computed every sample from both "
        "states (+ optional support body, noise continuum with the object's damping law, rigid-body click). Patterns: "
        "bounce, periodic mechanism, crumple, break.";
    d.ports = {event_in("trigger"), audio_out("audio_out", 1),
               audio_out("force_out", 1, "Normalised contact force (drive other layers from the same event)")};
    auto f = [](const char* id, const char* label, const char* unit, double def, double lo, double hi,
                const char* map = "linear", const char* desc = "") {
        return float_param(id, label, unit, def, lo, hi, map, 0.0, UpdateRate::Block, desc);
    };
    d.parameters = {
        enum_param("pattern", "Process", {"bounce", "periodic", "crumple", "break"}, 0, false,
                   "bounce: drop/hit with rebounds; periodic: clockwork; crumple: micro-impact stream; break: crack + fragments"),
        f("velocity", "Impact speed", "m/s", 1.0, 0.01, 10.0, "log", "Impact velocity of the first contact."),
        f("velocity_jitter", "Speed randomness", "normalized", 0.5, 0.0, 1.0, "linear", "Hit-to-hit velocity spread: +-half of this (0.5 = +-25 %, about 1.3 dB rms)."),
        f("contact_ms", "Contact duration", "ms", 1.0, 0.01, 50.0, "log",
          "Contact time of a 1 m/s hit on a rigid object (sets the contact stiffness). Real contact time follows velocity and compliance."),
        f("contact_alpha", "Contact exponent", "ratio", 1.5, 1.0, 4.0, "linear", "1.5 = Hertz (hard spheres), 2-3 = felt, rubber, flesh."),
        f("dissipation", "Contact dissipation", "s/m", 0.5, 0.0, 10.0, "linear", "Hunt-Crossley damping (energy lost in the contact)."),
        f("hammer_mass", "Striker mass", "kg", 0.05, 0.0005, 20.0, "log", "Moving mass: stick, knuckle, or the dropped object itself."),
        f("object_mass", "Object mass", "kg", 0.5, 0.001, 100.0, "log", "Modal mass of the struck object (its compliance at the contact)."),
        f("click_db", "Rigid-body click", "dB", -24.0, -80.0, 20.0, "linear", "Acceleration noise of the colliding bodies (-80 = off)."),
        int_param("bounces", "Bounces", "count", 0, 0, 32, false),
        f("restitution", "Restitution", "ratio", 0.4, 0.05, 1.0, "linear",
          "Upper limit of rebound speed / impact speed. The contact itself decides the rebound; this adds the losses outside "
          "it (rotation, second body). 1 = the contact alone."),
        f("irregularity", "Bounce irregularity", "normalized", 0.2, 0.0, 1.0),
        f("gap_scale", "Flight time scale", "ratio", 1.0, 0.05, 10.0, "log", "1 = free flight under gravity (2 v / g)."),
        f("position_jitter", "Strike point variation", "normalized", 0.4, 0.0, 1.0, "linear", "Every landing hits another point, up to 1/4 of the object's size away at 1; mode weights follow the mode shapes."),
        enum_param("source", "Mode source", {"table", "harmonic", "bar", "membrane", "bell"}, 0, false),
        f("fundamental_hz", "Fundamental", "Hz", 440.0, 20.0, 12000.0, "log", "Parametric sources only."),
        int_param("mode_count", "Modes", "count", 16, 0, kTable, false, "0 = a rigid object: no modal sound, only noise, click and support."),
        f("base_t60", "Base T60", "s", 1.0, 0.005, 30.0, "log", "Parametric sources: T60 before the damping slope."),
        f("inharmonicity", "Inharmonicity", "normalized", 0.0, 0.0, 1.0),
        f("pitch_scale", "Pitch scale", "ratio", 1.0, 0.25, 4.0, "log", "Object size."),
        f("decay_scale", "Decay scale", "ratio", 1.0, 0.05, 20.0, "log"),
        f("damping_slope", "Damping slope", "1/s per kHz", 0.0, 0.0, 200.0, "linear",
          "Material damping law: adds slope * f/1kHz to 1/T60 (higher modes die faster)."),
        f("tilt_db_oct", "Spectral tilt", "dB/oct", 0.0, -12.0, 12.0),
        int_param("polarity_seed", "Mode shape signs", "seed", 1, 0, 999, false, "Sign of each mode shape at the contact (0 = all +)."),
        f("glide_cents", "Tension glide", "cents", 0.0, -1200.0, 1200.0, "linear",
          "Pitch offset per unit of stored energy (tension modulation): louder = higher, settling as it decays."),
        f("beat_hz", "Beat rate", "Hz", 0.0, 0.0, 20.0),
        f("beat_depth", "Beat depth", "normalized", 1.0, 0.0, 1.0),
        f("radiation_size_m", "Radiating size", "m", 0.0, 0.0, 2.0, "linear",
          "Object radius for the radiation efficiency (ka)^2/(1+(ka)^2); 0 = off (measured tables already include it)."),
        f("noise_db", "Noise layer level", "dB", 0.0, -60.0, 40.0),
        f("noise_decay_scale", "Noise decay scale", "ratio", 1.0, 0.05, 20.0, "log",
          "Multiplies the band T60s given by the object's damping law."),
        f("noise_early_db", "Noise transient level", "dB", -80.0, -80.0, 40.0, "linear", "Short residual transient on top (-80 = off)."),
        f("noise_early_ms", "Noise transient T60", "ms", 6.0, 0.5, 80.0, "log"),
        f("support_db", "Support level", "dB", -80.0, -80.0, 40.0, "linear", "-80 = no support body (rigid)."),
        f("support_hz", "Support fundamental", "Hz", 150.0, 20.0, 4000.0, "log"),
        f("support_t60", "Support T60", "s", 0.15, 0.005, 10.0, "log"),
        f("support_mass", "Support mass", "kg", 20.0, 0.01, 1000.0, "log"),
        int_param("support_modes", "Support modes", "count", 6, 1, kMaxSup, false),
        f("rate_hz", "Mechanism rate", "Hz", 4.0, 0.25, 200.0, "log", "periodic: hits per second."),
        f("rate_jitter", "Timing jitter", "normalized", 0.1, 0.0, 1.0),
        int_param("accent_every", "Accent every", "count", 4, 1, 16, false),
        f("accent_gain", "Unaccented level", "normalized", 0.5, 0.0, 1.0),
        f("swing", "Swing", "ratio", 0.0, 0.0, 0.5),
        int_param("cluster", "Cluster hits", "count", 1, 1, 32, false),
        f("cluster_ms", "Cluster duration", "ms", 20.0, 0.1, 300.0, "log", "periodic: per hit; bounce: touch-down micro-contacts."),
        f("cluster_shape", "Cluster shape", "normalized", 0.0, -1.0, 1.0),
        int_param("grains", "Grains", "count", 40, 1, 256, false, "crumple: number of micro-impacts."),
        f("grain_ms", "Grain / fragment duration", "ms", 400.0, 5.0, 5000.0, "log", "crumple span / fragment landing spread."),
        int_param("fragments", "Fragments", "count", 6, 0, kMaxFrags, false),
        f("fragment_spread", "Fragment size spread", "normalized", 0.5, 0.0, 1.0),
        f("gain_db", "Gain", "dB", 0.0, -60.0, 60.0),
        f("timing_jitter_ms", "Time jitter", "ms", 0.0, 0.0, 200.0, "linear", "Each gesture / tick starts up to this much late (periodic: at most a quarter of the period). 0 by default: it is latency for a live trigger."),
        f("contact_jitter", "Hardness variation", "ratio", 0.25, 0.0, 0.9, "linear", "Hit-to-hit variation of the contact time."),
        f("mode_jitter_cents", "Pitch change per hit", "cents", 4.0, 0.0, 100.0, "linear", "Every mode is detuned by up to this much per hit."),
        f("wobble_cents", "Pitch drift", "cents", 0.0, 0.0, 100.0, "linear", "Slow random pitch wander of the ringing object."),
        f("wobble_hz", "Drift rate", "Hz", 3.0, 0.1, 40.0, "log"),
        f("rate_wander", "Tempo drift", "ratio", 0.0, 0.0, 0.5, "linear", "periodic: slow random wander of the tempo."),
        f("noise_jitter_db", "Noise variation", "dB", 2.0, 0.0, 12.0, "linear",
          "Hit-to-hit standard deviation of every noise band's level (its decay follows: 6 % per dB)."),
        f("press_n", "Press force", "N", 0.0, 0.0, 200.0, "linear",
          "Hand force that keeps pushing the striker towards the object, on top of its weight (more micro-collisions, damping)."),
        f("hold_ms", "Hold time", "ms", 30.0, 0.0, 500.0, "linear",
          "Weight and hand force act this long after the landing, then the striker is lifted."),
    };
    static const char* bands[kBands] = {"63", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"};
    for (int k = 0; k < kBands; ++k) {
        const std::string n = bands[k];
        d.parameters.push_back(float_param("noise" + n + "_db", "Noise " + n + " Hz", "dB", -80.0, -80.0, 20.0, "linear", 0.0,
                                           UpdateRate::Block, "-80 = band off"));
        d.parameters.push_back(float_param("noise" + n + "_ms", "Noise " + n + " Hz T60", "ms", 0.0, 0.0, 5000.0, "linear", 0.0,
                                           UpdateRate::Block, "0 = follow the object's damping law"));
        d.parameters.push_back(float_param("noise" + n + "_early_db", "Noise " + n + " Hz transient", "dB", 0.0, -40.0, 40.0, "linear",
                                           0.0, UpdateRate::Block, "Offset of this band's early residual (on top of noise_early_db)"));
    }
    for (int k = 0; k < kTable; ++k) {
        const std::string n = std::to_string(k + 1);
        d.parameters.push_back(float_param("mode" + n + "_hz", "Mode " + n + " frequency", "Hz", std::min(440.0 * (k + 1), 18000.0), 20.0, 20000.0,
                                           "log", 0.0, UpdateRate::Block));
        d.parameters.push_back(float_param("mode" + n + "_t60", "Mode " + n + " T60", "s", 0.5, 0.002, 30.0, "log", 0.0,
                                           UpdateRate::Block));
        d.parameters.push_back(float_param("mode" + n + "_db", "Mode " + n + " level", "dB", std::max(-80.0, -3.0 * k), -80.0,
                                           20.0, "linear", 0.0, UpdateRate::Block));
    }
    d.factory = [](const NodeCreateContext& ctx) { return std::make_unique<PhysicsImpact>(ctx.node_seed); };
    return d;
}

}  // namespace sonoforge::dsp
