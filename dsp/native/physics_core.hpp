#pragma once
// Physical building blocks shared by the sf.physics.* "physics island" nodes
// (docs/research report, P1/P2): an object is a bank of state-space modes with
// physical modal mass, a striker is a rigid mass that touches the object
// through a Hunt-Crossley contact law, and the contact force is computed every
// (over)sample from the *state* of both - so contact time, attack brightness,
// micro-collisions and re-strikes of a ringing object follow from hardness,
// mass and velocity instead of being drawn as fixed pulses. The contact step
// conserves energy at any step length (see solve_contact).
//
// Implemented from the published equations (Hunt & Crossley 1975; Avanzini &
// Rocchesso DAFx-01; Papetti et al. IEEE TASLP 2011; exact zero-order-hold
// discretisation of the damped oscillator). No code from GPL projects.
//
// Everything here is allocation free after construction (real-time safe).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "native_nodes.hpp"
#include "node_base.hpp"
#include "slow_noise.hpp"
#include "sonoforge/random.hpp"

namespace sonoforge::dsp::physics {

inline constexpr double kLn1000 = 6.907755278982137;  // T60 -> amplitude decay rate: gamma = ln(1000) / T60
inline constexpr double kGravity = 9.81;

// Exact ZOH discretisation of  q'' + 2 gamma q' + w^2 q = F / m  with state
// (q, q'). Holding F constant over dt:
//   [q; v]' = A [q; v] + B F
struct ModeStep {
    double a11 = 1, a12 = 0, a21 = 0, a22 = 1, b1 = 0, b2 = 0;
};

inline ModeStep zoh(double w, double gamma, double dt, double inv_m) noexcept {
    ModeStep s;
    gamma = std::min(gamma, 0.999 * w);
    const double wd = std::sqrt(std::max(1e-12, w * w - gamma * gamma));
    const double e = std::exp(-gamma * dt), c = std::cos(wd * dt), sn = std::sin(wd * dt);
    s.a11 = e * (c + gamma / wd * sn);
    s.a12 = e * sn / wd;
    s.a21 = -e * w * w / wd * sn;
    s.a22 = e * (c - gamma / wd * sn);
    s.b2 = s.a12 * inv_m;
    s.b1 = (-2.0 * gamma * s.a12 - (s.a22 - 1.0)) * inv_m / (w * w);
    return s;
}

// Oversampling levels: 1x, 2x, 4x ... 32x the sample rate.
inline constexpr int kOsLevels = 6;

// Step matrices of N modes for one step length (structure of arrays, so the
// compiler can vectorise the mode loops).
template <int N>
struct StepTable {
    std::array<double, N> a11{}, a12{}, a21{}, a22{}, b1{}, b2{};
    int os = 0;
    uint32_t stamp = 0;   // ModalBody::stamp this table was computed for
};

// Reduction in four lanes: the same result everywhere, and vectorisable
// without relaxed floating-point rules.
inline double dot(const double* a, const double* b, int n) noexcept {
    double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    int k = 0;
    for (; k + 3 < n; k += 4) {
        s0 += a[k] * b[k];
        s1 += a[k + 1] * b[k + 1];
        s2 += a[k + 2] * b[k + 2];
        s3 += a[k + 3] * b[k + 3];
    }
    for (; k < n; ++k) s0 += a[k] * b[k];
    return (s0 + s1) + (s2 + s3);
}

// A body made of N modes. Mode k: frequency f, decay T60, output weight g
// (set so that an impulse J into a unit contact weight gives an output
// amplitude level_k * J / j_ref), nominal contact weight phi (+-1: sign of the
// mode shape at the contact point), modal mass m.
template <int N>
struct ModalBody {
    int n = 0;
    double mass = 1.0;
    std::array<double, N> f{}, t60{}, level{}, phi{}, g{}, q{}, v{};
    std::array<double, N> detune = [] { std::array<double, N> a{}; a.fill(1.0); return a; }();   // per-hit micro detune
    std::array<double, N> w{}, inv_w{};   // actual angular frequency (detune and glide included)
    std::array<StepTable<N>, kOsLevels> tables{};
    uint32_t stamp = 1;
    double rate = 48000.0;
    double freq_factor = 1;  // tension modulation (pitch glide)

    void clear_state() noexcept {
        q.fill(0.0);
        v.fill(0.0);
    }

    // Scales the deflections with 1/w, so that every mode keeps its energy when
    // its frequency changes: stretching the springs of a ringing object with its
    // own energy (glide) must not pump it up. The output weights are ~ w, so
    // the output does not step.
    void keep_energy(const std::array<double, N>& w_before) noexcept {
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            if (w_before[i] > 0.0) q[i] *= w_before[i] * inv_w[i];
        }
    }
    // Modes from `first` on fall silent (they did not exist, or no longer do).
    void clear_beyond(int first) noexcept {
        for (size_t i = static_cast<size_t>(std::max(0, first)); i < q.size(); ++i) q[i] = v[i] = 0.0;
    }

    // Call after changing f, t60, mass, detune or freq_factor: the step
    // matrices are recomputed when they are next needed.
    void compute(double sr) noexcept {
        rate = sr;
        ++stamp;
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            w[i] = kTwoPi * f[i] * detune[i] * freq_factor;
            inv_w[i] = 1.0 / w[i];
        }
    }
    // Step matrices for `os` x the sample rate (os = 1..32), cached.
    const StepTable<N>& table(int os) noexcept {
        size_t slot = 0;
        while ((1 << slot) < os && slot + 1 < tables.size()) ++slot;
        StepTable<N>& t = tables[slot];
        if (t.stamp != stamp || t.os != os) {
            const double dt = 1.0 / (rate * os), inv_m = 1.0 / mass;
            for (int k = 0; k < n; ++k) {
                const size_t i = static_cast<size_t>(k);
                const ModeStep s = zoh(w[i], kLn1000 / std::max(1e-4, t60[i]), dt, inv_m);
                t.a11[i] = s.a11; t.a12[i] = s.a12; t.a21[i] = s.a21; t.a22[i] = s.a22;
                t.b1[i] = s.b1; t.b2[i] = s.b2;
            }
            t.stamp = stamp;
            t.os = os;
        }
        return t;
    }
    // Output weights (call after compute()): impulse J at the contact gives
    // level * phi * J / j_ref.
    void compute_output(double j_ref) noexcept {
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            g[i] = level[i] * mass * w[i] / j_ref;
        }
    }

    double disp(const std::array<double, N>& shape) const noexcept { return dot(shape.data(), q.data(), n); }
    double vel(const std::array<double, N>& shape) const noexcept { return dot(shape.data(), v.data(), n); }
    double disp() const noexcept { return disp(phi); }
    double vel() const noexcept { return vel(phi); }
    double output() const noexcept { return dot(g.data(), q.data(), n); }
    // Mechanical energy stored in the modes (J).
    double energy() const noexcept {
        double e = 0.0;
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            e += v[i] * v[i] + w[i] * w[i] * q[i] * q[i];
        }
        return 0.5 * mass * e;
    }
    // One step without force ...
    void free_step(const StepTable<N>& t) noexcept {
        // Local non-aliasing pointers: lets the compiler vectorise the loop.
        const double *__restrict a11 = t.a11.data(), *__restrict a12 = t.a12.data();
        const double *__restrict a21 = t.a21.data(), *__restrict a22 = t.a22.data();
        double *__restrict qk = q.data(), *__restrict vk = v.data();
        for (int k = 0; k < n; ++k) {
            const double q0 = qk[k], v0 = vk[k];
            qk[k] = a11[k] * q0 + a12[k] * v0;
            vk[k] = a21[k] * q0 + a22[k] * v0;
        }
    }
    // ... plus the effect of a force held constant over that step.
    void push(const StepTable<N>& t, const std::array<double, N>& shape, double force) noexcept {
        const double *__restrict b1 = t.b1.data(), *__restrict b2 = t.b2.data(), *__restrict sh = shape.data();
        double *__restrict qk = q.data(), *__restrict vk = v.data();
        for (int k = 0; k < n; ++k) {
            const double fk = force * sh[k];
            qk[k] += b1[k] * fk;
            vk[k] += b2[k] * fk;
        }
    }
    // Displacement at `a` after one step per unit of force held at `b` (m/N).
    double compliance(const StepTable<N>& t, const std::array<double, N>& a, const std::array<double, N>& b) const noexcept {
        double c = 0.0;
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            c += a[i] * b[i] * t.b1[i];
        }
        return c;
    }
    // Upper bounds of the displacement and speed the contact point can reach
    // while the body rings freely.
    void reach(const std::array<double, N>& shape, double& x_max, double& v_max) const noexcept {
        double x = 0.0, s = 0.0;
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            const double a = std::fabs(shape[i]), aq = std::fabs(q[i]), av = std::fabs(v[i]);
            x += a * (aq + av * inv_w[i]);
            s += a * (av + aq * w[i]);
        }
        x_max += x;
        v_max += s;
    }
    void flush_denormals() noexcept {
        for (int k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(k);
            if (std::fabs(q[i]) < 1e-30 && std::fabs(v[i]) < 1e-26) q[i] = v[i] = 0.0;
        }
    }
};

// Hunt-Crossley contact: f = k x^alpha (1 + mu x') for compression x > 0.
//
// The stiffness k is set from the contact time the user hears: t_ref = contact
// duration of an undamped hit at 1 m/s against a rigid, immovable object. For
// f = k x^alpha the contact time is t0 = 2 (x_max / v) I(alpha) with
// I = sqrt(pi) Gamma(1 + 1/(alpha+1)) / Gamma(1/2 + 1/(alpha+1)) and
// x_max = ((alpha+1) m v^2 / (2k))^(1/(alpha+1)), hence
//   k = (alpha+1) m / (2 (t_ref / (2 I))^(alpha+1)).
// The real contact time then varies as v^((1-alpha)/(1+alpha)) and grows when
// the object itself is compliant, as in the physics.
inline double hc_integral(double alpha) noexcept {
    const double p = 1.0 / (alpha + 1.0);
    return std::sqrt(kPi) * std::tgamma(1.0 + p) / std::tgamma(0.5 + p);
}
inline double hc_stiffness(double t_ref_s, double alpha, double mass) noexcept {
    const double xmax = t_ref_s / (2.0 * hc_integral(alpha));
    return (alpha + 1.0) * mass / (2.0 * std::pow(xmax, alpha + 1.0));
}
// Expected contact time (s) at velocity v (rigid target).
inline double hc_contact_time(double t_ref_s, double alpha, double v) noexcept {
    return t_ref_s * std::pow(std::max(1e-4, v), (1.0 - alpha) / (1.0 + alpha));
}

// ---------------------------------------------------------------------------
// Energy-conserving contact step.
//
// Over one step the force f is constant, the modes and the striker follow their
// exact solutions, and the compression d moves by exactly d1 = d_free - B f
// (d_free: compression after the step without contact force, B: compliance of
// everything that yields, B = dt^2/(2 m_h) + sum phi^2 b1). With the potential
// V(d) = k d^(alpha+1) / (alpha+1) for d > 0, the force is the discrete
// gradient
//   f = (V(d1) - V(d0)) / (d1 - d0) * max(0, 1 + mu (d1 - d0) / dt).
// The work done on striker + modes is -f (d1 - d0), so per step
//   d(E_modes + E_striker + V) = -mu (dV)(d1 - d0)/dt - modal damping <= 0
// for ANY step length: the contact can never create energy, however light the
// object or stiff the contact (cf. Chatziioannou & van Walstijn, JSV 2015;
// Bilbao et al., Acta Acustica 2015). The step length only decides accuracy.
// The scalar equation is monotone in d1 and has exactly one root.
struct ContactLaw {
    double k = 1e8, alpha = 1.5, mu = 0.5;
    double potential(double d) const noexcept {
        if (d <= 0.0) return 0.0;
        const double p = alpha == 1.5 ? d * d * std::sqrt(d) : alpha == 1.0 ? d * d : std::pow(d, alpha + 1.0);
        return k / (alpha + 1.0) * p;
    }
};
struct ContactState {
    double d = 0.0;    // compression (m, < 0 = gap)
    double pot = 0.0;  // potential V(d) (J)
    double f = 0.0;    // force of the last step (N)
};

inline ContactState solve_contact(const ContactLaw& law, const ContactState& s, double d_free, double B, double dt) noexcept {
    ContactState r;
    r.d = d_free;
    if (s.d <= 0.0 && d_free <= 0.0) return r;   // apart all the time (chord above the gap)
    // G(d1) and its slope.
    auto force = [&](double d1, double v1, double& slope) noexcept {
        const double dd = d1 - s.d;
        const double damp = 1.0 + law.mu * dd / dt;
        if (damp <= 0.0) {
            slope = 0.0;
            return 0.0;
        }
        const double f1 = d1 > 0.0 ? (law.alpha + 1.0) * v1 / d1 : 0.0;   // V'(d1)
        double h, dh;
        if (std::fabs(dd) > 1e-4 * std::fabs(s.d) || s.d <= 0.0) {
            if (dd == 0.0) { slope = 0.0; return 0.0; }
            h = (v1 - s.pot) / dd;
            dh = (f1 - h) / dd;
        } else {   // V'(d0) + V'' dd/2 + V''' dd^2/6, free of cancellation
            const double x = dd / s.d, f0 = (law.alpha + 1.0) * s.pot / s.d;
            h = f0 * (1.0 + law.alpha * x * (0.5 + (law.alpha - 1.0) * x / 6.0));
            dh = f0 * law.alpha / s.d * (0.5 + (law.alpha - 1.0) * x / 3.0);
        }
        slope = dh * damp + h * law.mu / dt;
        return h * damp;
    };
    double slope = 0.0;
    double hi = d_free;
    const double g_free = force(d_free, law.potential(d_free), slope);
    if (!(g_free > 0.0)) {
        r.pot = law.potential(d_free);
        return r;
    }
    double lo = d_free - B * g_free;
    double u = d_free - B * std::min(s.f, g_free);
    double pot = 0.0;
    bool done = false;
    for (int it = 0; it < 60; ++it) {
        pot = law.potential(u);
        const double res = d_free - u - B * force(u, pot, slope);   // decreasing in u
        if (res > 0.0) lo = u; else hi = u;
        double next = u + res / (1.0 + B * slope);
        if (!(next >= lo && next <= hi)) next = 0.5 * (lo + hi);
        const double step = next - u;
        if (std::fabs(step) <= 1e-6 * (std::fabs(next) + std::fabs(s.d))) {   // Newton: the next error is ~ 1e-12
            pot = u > 0.0 && next > 0.0 ? pot * (1.0 + (law.alpha + 1.0) * step / u) : law.potential(next);
            u = next;
            done = true;
            break;
        }
        u = next;
    }
    r.d = u;
    r.pot = done ? pot : law.potential(u);
    r.f = std::max(0.0, (d_free - u) / B);
    return r;
}

struct Striker {
    bool active = false;    // flying towards, touching or still near the object
    bool one_shot = false;  // gone after its first contact (fracture)
    bool touched = false;
    double x = 0.0, v = 0.0;          // position / velocity (m, m/s), +x into the object
    double mass = 0.05;
    ContactLaw law;
    ContactState c;
    double accel = 0.0;               // constant push towards the object / mass (gravity + hand, m/s^2)
    double v_in = 0.0;                // impact velocity of this landing
    double v_out = 0.0;               // rebound velocity at the end of the last contact
    uint64_t life = 0, t_out = 0;     // samples since the start / at the end of the last contact
    uint64_t hold = 0, max_life = 0;  // samples until the push turns into a lift / until removal
    int contacts = 0;                 // number of separate touches so far
    int level = 0;                    // log2 of the oversampling that resolves its contact
    int bounces_left = 0;
    uint64_t id = 0;                  // random stream of this landing
    double dx = 0.0, dy = 0.0;        // strike position offset
    double push() const noexcept { return life < hold ? accel : -4.0 * accel; }
};

// One vibrating object (+ optional support body in series) and up to S
// strikers that touch it, each at its own contact point.
template <int N, int M, int S>
struct ContactIsland {
    ModalBody<N> obj;
    ModalBody<M> sup;
    bool sup_on = false;
    std::array<Striker, S> strikers{};
    std::array<std::array<double, N>, S> shape{};   // mode shapes at each contact point
    static constexpr int kMaxWork = 3100;           // modes x (1 + strikers) x steps per sample
    double steps_per_contact = 10.0;
    int active = 0;                                 // number of active strikers

    void clear() noexcept {
        obj.clear_state();
        sup.clear_state();
        for (auto& s : strikers) s = Striker{};
        active = 0;
    }
    double surface(int s) const noexcept {
        return obj.disp(shape[static_cast<size_t>(s)]) + (sup_on ? sup.disp() : 0.0);
    }
    // Energy of modes, strikers and compressed contacts (J).
    double energy() const noexcept {
        double e = obj.energy() + (sup_on ? sup.energy() : 0.0);
        for (const auto& s : strikers) {
            if (s.active) e += 0.5 * s.mass * s.v * s.v + s.c.pot;
        }
        return e;
    }

    // Puts a striker (mass, law, velocity ... already set) on the surface, just
    // touching, and picks its oversampling.
    void land(int slot, double t_ref, double sr) noexcept {
        Striker& s = strikers[static_cast<size_t>(slot)];
        if (!s.active) ++active;
        s.active = true;
        s.touched = false;
        s.contacts = 0;
        s.life = s.t_out = 0;
        s.v_out = 0.0;
        s.x = surface(slot);
        s.c = ContactState{};
        s.level = pick_level(slot, t_ref, sr);
        c_valid_ = false;
    }
    void remove(int slot) noexcept {
        Striker& s = strikers[static_cast<size_t>(slot)];
        if (s.active) --active;
        s.active = false;
        s.c = ContactState{};
    }
    // Changes to a ringing, touched object (glide, parameter edits) go between
    // hold_contacts() and release_contacts(): the strikers move along with the
    // surface, so that compressions - and the energy in them - stay as they are.
    using Offsets = std::array<double, S>;
    Offsets hold_contacts() const noexcept {
        Offsets y{};
        for (int s = 0; s < S; ++s) {
            if (strikers[static_cast<size_t>(s)].active) y[static_cast<size_t>(s)] = surface(s);
        }
        return y;
    }
    void release_contacts(const Offsets& y) noexcept {
        c_valid_ = false;
        for (int s = 0; s < S; ++s) {
            Striker& k = strikers[static_cast<size_t>(s)];
            if (k.active) k.x += surface(s) - y[static_cast<size_t>(s)];
        }
    }
    // Pitch glide: all mode frequencies x factor (relative to nominal).
    void retune(double factor, double j_ref, double sr) noexcept {
        const Offsets y = hold_contacts();
        const auto w = obj.w;
        obj.freq_factor = factor;
        obj.compute(sr);
        obj.compute_output(j_ref);
        obj.keep_energy(w);
        release_contacts(y);
    }

    // The contact oscillates with the reduced mass 1 / (1/m_h + sum phi^2/m):
    // modes slower than the contact yield like free masses, faster ones act as
    // springs. The contact time scales as mass^(1/(alpha+1)).
    int pick_level(int slot, double t_ref, double sr) const noexcept {
        const Striker& s = strikers[static_cast<size_t>(slot)];
        const auto& ph = shape[static_cast<size_t>(slot)];
        const double t0 = hc_contact_time(t_ref, s.law.alpha, std::fabs(s.v));
        double tau = 0.0;
        for (int it = 0; it < 4; ++it) {
            double inv = 1.0 / s.mass;
            for (int k = 0; k < obj.n; ++k) {
                const size_t i = static_cast<size_t>(k);
                const double r = obj.w[i] * tau / kTwoPi;
                inv += ph[i] * ph[i] / obj.mass / (1.0 + r * r * r * r);
            }
            if (sup_on) {
                for (int k = 0; k < sup.n; ++k) {
                    const size_t i = static_cast<size_t>(k);
                    const double r = sup.w[i] * tau / kTwoPi;
                    inv += sup.phi[i] * sup.phi[i] / sup.mass / (1.0 + r * r * r * r);
                }
            }
            tau = t0 * std::pow(inv * s.mass, -1.0 / (s.law.alpha + 1.0));
        }
        const double need = steps_per_contact / std::max(1e-9, tau * sr);
        return std::clamp(static_cast<int>(std::ceil(std::log2(need) - 0.25)), 0, kOsLevels - 1);
    }

    // Advances everything by one audio sample; returns the contact force
    // summed over the strikers and averaged over the sample (N).
    double tick(double sr) noexcept {
        if (active == 0) {
            obj.free_step(obj.table(1));
            if (sup_on) sup.free_step(sup.table(1));
            return 0.0;
        }
        // Fine steps are only needed while a contact is closed or can close
        // within this sample.
        int level = 0;
        bool close = false;
        for (int s = 0; s < S; ++s) {
            const Striker& k = strikers[static_cast<size_t>(s)];
            if (!k.active) continue;
            if (k.c.d <= 0.0) {
                double xr = 0.0, vr = std::fabs(k.v) + std::fabs(k.push()) / sr;
                if (-k.c.d > vr / sr) {   // cheap test first: the striker alone
                    obj.reach(shape[static_cast<size_t>(s)], xr, vr);
                    if (sup_on) sup.reach(sup.phi, xr, vr);
                }
                if (-k.c.d > vr / sr) continue;
            }
            close = true;
            level = std::max(level, k.level);
        }
        if (!close) level = 0;
        // Work limit for the real-time engine: many strikers on many modes get
        // coarser steps. That costs accuracy only, never stability.
        while (level > 0 && (obj.n + 8) * (1 + active) << level > kMaxWork) --level;
        const int os = 1 << level;
        const StepTable<N>& to = obj.table(os);
        const StepTable<M>* ts = sup_on ? &sup.table(os) : nullptr;
        const double dt = 1.0 / (sr * os);
        if (!c_valid_ || c_os_ != os || c_obj_ != obj.stamp || c_sup_ != sup.stamp) couple(to, ts, os);
        double sum = 0.0;
        for (int i = 0; i < os; ++i) sum += step(to, ts, dt);
        for (auto& s : strikers) {
            if (s.active) ++s.life;
        }
        return sum / os;
    }

    // The striker has left for good: it moves away and the ringing surface
    // cannot catch up with it any more (or its time is over).
    bool departed(int slot) const noexcept {
        const Striker& s = strikers[static_cast<size_t>(slot)];
        if (!s.active) return false;
        if (s.life >= s.max_life) return true;
        if (!s.touched || s.c.d > 0.0) return false;
        if (s.one_shot) return true;
        if (s.v >= 0.0 || s.x >= 0.0) return false;
        double xr = 0.0, vr = 0.0;
        obj.reach(shape[static_cast<size_t>(slot)], xr, vr);
        if (sup_on) sup.reach(sup.phi, xr, vr);
        return s.x < -xr;
    }

private:
    void couple(const StepTable<N>& to, const StepTable<M>* ts, int os) noexcept {
        const double cs = ts != nullptr ? sup.compliance(*ts, sup.phi, sup.phi) : 0.0;
        for (int a = 0; a < S; ++a) {
            if (!strikers[static_cast<size_t>(a)].active) continue;
            for (int b = a; b < S; ++b) {
                if (!strikers[static_cast<size_t>(b)].active) continue;
                const double c = obj.compliance(to, shape[static_cast<size_t>(a)], shape[static_cast<size_t>(b)]) + cs;
                c_[static_cast<size_t>(a)][static_cast<size_t>(b)] = c_[static_cast<size_t>(b)][static_cast<size_t>(a)] = c;
            }
        }
        c_valid_ = true;
        c_os_ = os;
        c_obj_ = obj.stamp;
        c_sup_ = sup.stamp;
    }

    double step(const StepTable<N>& to, const StepTable<M>* ts, double dt) noexcept {
        obj.free_step(to);
        if (ts != nullptr) sup.free_step(*ts);
        const double ys = ts != nullptr ? sup.disp() : 0.0;
        std::array<int, S> who{};
        std::array<double, S> d_free{};
        std::array<ContactState, S> next{};
        int n = 0;
        bool touch = false;
        for (int s = 0; s < S; ++s) {
            Striker& k = strikers[static_cast<size_t>(s)];
            if (!k.active) continue;
            const double a = k.push();
            k.x += (k.v + 0.5 * a * dt) * dt;
            k.v += a * dt;
            const size_t i = static_cast<size_t>(n);
            who[i] = s;
            d_free[i] = k.x - obj.disp(shape[static_cast<size_t>(s)]) - ys;
            touch = touch || k.c.d > 0.0 || d_free[i] > 0.0;
            next[i].d = d_free[i];
            ++n;
        }
        double total = 0.0;
        if (touch) {
            // Several strikers couple through the object: coordinate descent on
            // a convex problem (positive semi-definite compliance), converges.
            for (int sweep = 0; sweep < 24; ++sweep) {
                double change = 0.0, scale = 0.0;
                for (int a = 0; a < n; ++a) {
                    const size_t i = static_cast<size_t>(a), si = static_cast<size_t>(who[i]);
                    const Striker& k = strikers[si];
                    double d = d_free[i];
                    for (int b = 0; b < n; ++b) {
                        if (b != a) d -= c_[si][static_cast<size_t>(who[static_cast<size_t>(b)])] * next[static_cast<size_t>(b)].f;
                    }
                    const double before = next[i].f;
                    next[i] = solve_contact(k.law, k.c, d, 0.5 * dt * dt / k.mass + c_[si][si], dt);
                    change = std::max(change, std::fabs(next[i].f - before));
                    scale = std::max(scale, next[i].f);
                }
                if (n == 1 || change <= 1e-7 * scale) break;
            }
        }
        for (int a = 0; a < n; ++a) {
            const size_t i = static_cast<size_t>(a), si = static_cast<size_t>(who[i]);
            Striker& k = strikers[si];
            const double f = next[i].f;
            if (f > 0.0) {
                obj.push(to, shape[si], f);
                if (ts != nullptr) sup.push(*ts, sup.phi, f);
                k.v -= f / k.mass * dt;
                k.x -= 0.5 * f / k.mass * dt * dt;
                total += f;
            }
            const bool closed = next[i].d > 0.0;
            if ((closed || f > 0.0) && !(k.c.d > 0.0)) ++k.contacts;
            if (closed || f > 0.0) k.touched = true;
            if (!closed && (k.c.d > 0.0 || f > 0.0)) {   // just let go
                k.v_out = -k.v;
                k.t_out = k.life;
            }
            k.c = next[i];
        }
        return total;
    }

    std::array<std::array<double, S>, S> c_{};   // displacement at contact a per force at contact b
    bool c_valid_ = false;
    int c_os_ = 0;
    uint32_t c_obj_ = 0, c_sup_ = 0;
};

// Second-order state-variable band-pass (TPT form), used by the noise layer.
struct Svf {
    double a1 = 0, a2 = 0, a3 = 0, k = 1, ic1 = 0, ic2 = 0;
    void set(double fc, double q, double sr) noexcept {
        const double g = std::tan(kPi * std::min(fc, 0.45 * sr) / sr);
        k = 1.0 / q;
        a1 = 1.0 / (1.0 + g * (g + k));
        a2 = g * a1;
        a3 = g * a2;
    }
    double band(double x) noexcept {
        const double v3 = x - ic2;
        const double v1 = a1 * ic1 + a2 * v3;
        const double v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;
        return k * v1;  // unity peak gain
    }
    void flush() noexcept {
        if (std::fabs(ic1) < 1e-25) ic1 = 0.0;
        if (std::fabs(ic2) < 1e-25) ic2 = 0.0;
    }
};

// ---------------------------------------------------------------------------
// Strike position. A hit at p0 + d instead of the nominal point p0 changes the
// weight of mode k from phi_k(p0) to phi_k(p0 + d): low modes a little, high
// ones (short waves) a lot, and through zero where the point crosses a nodal
// line. Mode levels in the parameters already belong to the nominal point, so
// only the ratio matters. Mode shapes, normalised to rms 1:
//   harmonic  string, sqrt2 sin((k+1) pi x)
//   bar       free-free beam (Euler-Bernoulli)
//   membrane  J_m(j_mn r) cos(m theta + phase)
//   bell      cos(m theta + phase) round the rim (hum/prime m = 2, tierce/quint 3, ...)
//   table     unknown object: random plane-wave field (Berry), wavenumber
//             ~ sqrt(f) as for bending waves in plates and shells
double bar_shape(int k, double x) noexcept;                       // modal_resonator.cpp
double membrane_shape(int k, double r, double theta) noexcept;    // modal_resonator.cpp

template <int N>
class StrikeShapes {
public:
    static constexpr double kReach = 0.25;    // jitter 1 = up to a quarter of the object's size
    // source as ObjectSpec::source; base_n = modes before doublet partners.
    void prepare(const ModalBody<N>& b, int source, int base_n, uint64_t seed) noexcept {
        n_ = b.n;
        source_ = source;
        double f1 = 1e9;
        for (int k = 0; k < b.n; ++k) f1 = std::min(f1, b.f[static_cast<size_t>(k)]);
        for (int k = 0; k < b.n; ++k) {
            const size_t i = static_cast<size_t>(k);
            Random r(derive_seed(seed + 0x7368617065ull, static_cast<uint64_t>(k)));
            index_[i] = k % std::max(1, base_n);
            const double dir = kTwoPi * r.next_unit();
            // Lowest mode of a plate of side 1, (1,1): wavenumber sqrt2 pi.
            double wave = std::sqrt(2.0) * kPi * std::sqrt(b.f[i] / std::max(1.0, f1));
            double ux = std::cos(dir), uy = std::sin(dir);
            if (source_ == 4) {
                static constexpr std::array<int, 10> kM = {2, 2, 3, 3, 4, 5, 5, 6, 6, 7};
                const int m = index_[i] < 10 ? kM[static_cast<size_t>(index_[i])] : 3 + index_[i] / 2;
                wave = 2.0 * m;   // offset 1 = one radius along the rim, doubled: the rim is pi diameters long
                ux = 1.0;
                uy = 0.0;
            }
            kx_[i] = wave * ux;
            ky_[i] = wave * uy;
            // The mode is audible at the nominal point, so that is no node.
            phase_[i] = (2.0 * r.next_unit() - 1.0) * 1.2;
            nominal_[i] = shape_at(k, 0.0, 0.0);
        }
    }
    // Weight of mode k at offset (dx, dy) relative to the nominal point; 1 at
    // the nominal point. Regularised so that a mode that is weak at p0 does not
    // blow up when the strike moves off its node.
    double ratio(int k, double dx, double dy) const noexcept {
        const double p0 = nominal_[static_cast<size_t>(k)];
        constexpr double eps = 0.35 * 0.35;
        return std::clamp((shape_at(k, dx, dy) * p0 + eps) / (p0 * p0 + eps), -2.5, 2.5);
    }

private:
    double shape_at(int k, double dx, double dy) const noexcept {
        const size_t i = static_cast<size_t>(k);
        const int m = index_[i];
        switch (source_) {
            case 1: return std::sqrt(2.0) * std::sin((m + 1) * kPi * (0.23 + dx));
            case 2: return bar_shape(m, 0.36 + dx);
            case 3: {
                const double x = 0.4 + 2.0 * dx, y = 2.0 * dy;   // radius 1
                const double r = std::sqrt(x * x + y * y);
                return membrane_shape(m, r, std::atan2(y, x) + phase_[i] / 3.0);
            }
            default: return std::sqrt(2.0) * std::cos(kx_[i] * dx + ky_[i] * dy + phase_[i]);
        }
    }
    int n_ = 0, source_ = 0;
    std::array<int, N> index_{};
    std::array<double, N> kx_{}, ky_{}, phase_{}, nominal_{};
};

// Normal deviate, limited to +-2.5 so that a rare draw cannot stand out as an error.
inline double next_normal(Random& r) noexcept { return std::clamp(next_gaussian(r), -2.5, 2.5); }

// Power-law damping fit T60(f) = T0 (f / 1 kHz)^p over the modes (weighted by
// level), used to give the high-frequency noise continuum the same material
// damping as the resolved modes.
struct DampingLaw {
    double t0 = 0.5, p = -0.5;
    double t60(double f) const noexcept { return std::clamp(t0 * std::pow(f / 1000.0, p), 0.002, 30.0); }
    template <int N>
    void fit(const ModalBody<N>& b) noexcept {
        *this = DampingLaw{};   // no (audible) modes: a generic mid-damped solid
        double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (int k = 0; k < b.n; ++k) {
            const size_t i = static_cast<size_t>(k);
            const double w = std::max(1e-6, std::fabs(b.level[i]));
            const double x = std::log(b.f[i] / 1000.0), y = std::log(b.t60[i]);
            sw += w; sx += w * x; sy += w * y; sxx += w * x * x; sxy += w * x * y;
        }
        if (sw <= 0) return;
        const double den = sw * sxx - sx * sx;
        if (b.n >= 2 && std::fabs(den) > 1e-9 * sw * sw) {
            p = std::clamp((sw * sxy - sx * sy) / den, -2.0, 0.5);
        } else {
            p = -0.5;
        }
        t0 = std::exp((sy - p * sx) / sw);
    }
};

// Reference momentum (kg m/s) of all output levels: 0 dB = the response to an
// impulse of 0.05 kg x 1 m/s. Fixed, so that a heavier or faster striker is
// louder by what it really transfers.
inline constexpr double kJRef = 0.05;

// Output guard: the identity up to 1000 (+60 dBFS, far above any fitted preset),
// then a smooth approach to 10000. Legal settings can add up to more than
// 200 dB (20 kg at 10 m/s, +40 dB noise, +20 dB bands, +12 dB/oct tilt ...).
inline double output_guard(double y) noexcept {
    constexpr double knee = 1e3, room = 9e3;
    const double a = std::fabs(y);
    return a <= knee ? y : std::copysign(knee + room * std::tanh((a - knee) / room), y);
}

// ---------------------------------------------------------------------------
// Object description shared by the physics nodes.
struct ObjectSpec {
    int source = 0;              // 0 = table, 1.. = ModeModel + 1 (harmonic, bar, membrane, bell)
    int count = 16;
    double fundamental = 440, base_t60 = 1, inharm = 0;
    double pitch = 1, decay = 1, slope = 0, tilt = 0, radius = 0;
    double beat_hz = 0, beat_depth = 1;
    double mass = 0.5;
    uint64_t polarity = 1;
    double decay_factor = 1;     // extra multiplier (broken object)
};
struct TableMode {
    double hz, t60, db;
};

// Fills `b` (frequencies, T60s, levels, signs) from the spec. `table(k)`
// returns mode k of an explicit table. Returns the number of base modes
// (before doublet partners).
template <int N, size_t M, class Table>
int build_object(ModalBody<N>& b, std::array<double, M>& sign, const ObjectSpec& s, Table table, double sr) {
    int n = 0;
    const int count = std::clamp(s.count, 0, N / 2);   // 0 = a rigid object without modal sound
    for (int k = 0; k < count; ++k) {
        double f, t60, db;
        if (s.source == 0) {
            const TableMode m = table(k);
            f = m.hz * s.pitch;
            t60 = m.t60;
            db = m.db;
        } else {
            const auto model = static_cast<ModeModel>(s.source - 1);
            f = s.fundamental * s.pitch * modal_ratio(model, std::min(k, kMaxModes - 1), s.inharm) *
                (k >= kMaxModes ? (1.0 + 0.5 * (k - kMaxModes + 1)) : 1.0);
            t60 = s.base_t60;
            db = 0.0;
        }
        if (f >= 0.45 * sr || f < 10.0) continue;
        // Damping law: 1/T60 = 1/(T60 * decay_scale) + slope * f / 1 kHz.
        const double inv = 1.0 / std::max(0.002, t60 * s.decay) + s.slope * f / 1000.0;
        double level_db = db + s.tilt * std::log2(f / 1000.0);
        if (s.radius > 0.0) {   // monopole radiation efficiency (ka)^2 / (1 + (ka)^2)
            const double ka = kTwoPi * f / 343.0 * s.radius;
            level_db += 10.0 * std::log10(ka * ka / (1.0 + ka * ka));
        }
        const size_t i = static_cast<size_t>(n++);
        b.f[i] = f;
        b.t60[i] = std::max(0.002, 1.0 / inv) * s.decay_factor;
        b.level[i] = std::pow(10.0, level_db / 20.0);
        double sg = 1.0;
        if (s.polarity != 0 && k > 0) {
            Random rr(derive_seed(s.polarity, static_cast<uint64_t>(k)));
            sg = rr.next_unit() < 0.5 ? -1.0 : 1.0;
        }
        sign[i] = sg;
    }
    const int base_n = n;
    // Doublets: every mode gets a partner beat_hz x (0.5..1.5) higher.
    if (s.beat_hz > 1e-6 && s.beat_depth > 1e-6) {
        const double split = 1.0 - 0.5 * s.beat_depth;
        for (int k = 0; k < base_n; ++k) {
            const size_t a = static_cast<size_t>(k), c = static_cast<size_t>(base_n + k);
            Random br(derive_seed(s.polarity + 0x62656174ull, static_cast<uint64_t>(k)));
            b.f[c] = std::min(0.45 * sr, b.f[a] + s.beat_hz * (0.5 + br.next_unit()));
            b.t60[c] = b.t60[a];
            b.level[c] = b.level[a] * (1.0 - split);
            b.level[a] *= split;
            sign[c] = sign[a];
        }
        n = 2 * base_n;
    }
    b.n = n;
    b.mass = s.mass;
    for (int k = 0; k < n; ++k) {
        b.phi[static_cast<size_t>(k)] = sign[static_cast<size_t>(k)];
    }
    return base_n;
}

struct SupportSpec {
    double db = -80, hz = 150, t60 = 0.15, mass = 20;
    int modes = 6;
    bool on() const noexcept { return db > -79.0; }
};
template <int N>
void build_support(ModalBody<N>& b, const SupportSpec& s, double sr, double j_ref) {
    const int ns = std::clamp(s.modes, 1, N);
    b.n = 0;
    for (int k = 0; k < ns; ++k) {
        const double f = s.hz * modal_base_ratio(ModeModel::Membrane, k);
        if (f >= 0.45 * sr) break;
        const size_t i = static_cast<size_t>(b.n++);
        b.f[i] = f;
        b.t60[i] = s.t60 / std::sqrt(1.0 + k);
        b.level[i] = std::pow(10.0, s.db / 20.0) / std::sqrt(1.0 + k);
        b.phi[i] = (k % 2 == 0) ? 1.0 : -1.0;
    }
    b.mass = s.mass;
    b.compute(sr);
    b.compute_output(j_ref);
}

// High-frequency noise continuum driven by the contact force: 9 octave bands,
// each with an envelope fed by the band-passed force (so hard, short contacts
// excite high bands and soft ones do not) that decays with the band's T60
// (default: the object's fitted damping law), plus a short "early" residual.
class NoiseLayer {
public:
    static constexpr int kBands = 9;
    static constexpr std::array<double, kBands> kHz = {63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};
    struct Settings {
        std::array<double, kBands> db{}, ms{};   // ms 0 = damping law
        std::array<double, kBands> early{};      // per-band offset of the early residual (dB)
        double level_db = 0, decay_scale = 1, early_db = -80, early_ms = 6;
    };
    void reset(uint64_t seed) noexcept {
        rng_.reseed(seed);
        for (auto& b : fband_) b.ic1 = b.ic2 = 0.0;
        for (auto& b : nband_) b.ic1 = b.ic2 = 0.0;
        env_.fill(0.0);
        early_.fill(0.0);
        hit_gain_.fill(1.0);
        hit_early_.fill(1.0);
        hit_t60_.fill(1.0);
        set_decays();
    }
    // Hit-to-hit variation. Each band stands for the unresolved modes around
    // its centre: a strike elsewhere weights them differently, exactly like the
    // resolved modes. `shape` is the change of the resolved modes' energy in
    // the band and `known` how many of them there are; the rest is drawn with a
    // standard deviation of `jitter_db`. Decay times move with ~ 6 % per dB
    // (level and damping of real hits vary together). The gains act on what is
    // injected from now on: the tail of earlier hits does not jump.
    void vary(Random& r, double jitter_db, const std::array<double, kBands>& shape,
              const std::array<double, kBands>& known) noexcept {
        for (size_t i = 0; i < kBands; ++i) {
            const double free_db = jitter_db * next_normal(r);
            constexpr double unresolved = 2.0;
            const double e = (known[i] * shape[i] + unresolved * std::pow(10.0, free_db / 10.0)) / (known[i] + unresolved);
            hit_gain_[i] = std::sqrt(e);
            hit_early_[i] = std::pow(10.0, jitter_db * next_normal(r) / 20.0);
            hit_t60_[i] = std::exp(0.06 * jitter_db * next_normal(r));
        }
        set_decays();
    }
    void update(const Settings& s, const DampingLaw& law, double sr) noexcept {
        const double g = std::pow(10.0, s.level_db / 20.0);
        const double eg = s.early_db <= -79.0 ? 0.0 : std::pow(10.0, s.early_db / 20.0);
        on_ = false;
        for (int k = 0; k < kBands; ++k) {
            const size_t i = static_cast<size_t>(k);
            const double fc = kHz[i];
            band_on_[i] = fc < 0.45 * sr && s.db[i] > -79.0;
            fband_[i].set(fc, 1.41, sr);
            nband_[i].set(fc, 1.41, sr);
            // An impulse of normalised force (area = momentum in units of
            // m_h x 1 m/s) raises the envelope by that momentum; band noise
            // with envelope 1 has rms 1.
            if (inj_sr_ != sr) {
                Svf t;
                t.set(fc, 1.41, sr);
                double sum = std::fabs(t.band(1.0));
                for (int n = 1; n < static_cast<int>(0.2 * sr); ++n) sum += std::fabs(t.band(0.0));
                inj_[i] = 1.0 / (sum * 1e-3 * sr);
            }
            const double bw = kPi * std::min(fc, 0.45 * sr) / (1.41 * sr);
            const double norm = 1.0 / (0.577 * std::sqrt(bw));
            const double lvl = band_on_[i] ? std::pow(10.0, s.db[i] / 20.0) * g : 0.0;
            gain_[i] = lvl * norm;
            early_gain_[i] = lvl * eg * norm * std::pow(10.0, s.early[i] / 20.0);
            const double t60 = (s.ms[i] > 0.0 ? s.ms[i] / 1000.0 : law.t60(fc)) * s.decay_scale;
            rate_[i] = kLn1000 / (std::max(1e-4, t60) * sr);
            early_rate_[i] = kLn1000 / (s.early_ms / 1000.0 * sr);
            on_ = on_ || band_on_[i];
        }
        inj_sr_ = sr;
        set_decays();
    }
    bool on() const noexcept { return on_; }
    double sample(double fn) noexcept {
        const double w = static_cast<double>(rng_.next_bipolar());
        double y = 0.0;
        for (int k = 0; k < kBands; ++k) {
            const size_t i = static_cast<size_t>(k);
            if (!band_on_[i]) continue;
            const double inj = std::fabs(fband_[i].band(fn)) * inj_[i];
            env_[i] = env_[i] * decay_[i] + inj * hit_gain_[i];
            early_[i] = early_[i] * early_decay_[i] + inj * hit_early_[i];
            if (env_[i] < 1e-12 && early_[i] < 1e-12) {
                env_[i] = early_[i] = 0.0;
                continue;
            }
            y += (gain_[i] * env_[i] + early_gain_[i] * early_[i]) * nband_[i].band(w);
        }
        return y;
    }
    void clear() noexcept {   // silence, keeping the settings
        for (auto& b : fband_) b.ic1 = b.ic2 = 0.0;
        for (auto& b : nband_) b.ic1 = b.ic2 = 0.0;
        env_.fill(0.0);
        early_.fill(0.0);
    }
    void flush() noexcept {
        for (auto& b : fband_) b.flush();
        for (auto& b : nband_) b.flush();
    }

private:
    void set_decays() noexcept {
        for (size_t i = 0; i < kBands; ++i) {
            decay_[i] = std::exp(-rate_[i] / hit_t60_[i]);
            early_decay_[i] = std::exp(-early_rate_[i] / hit_t60_[i]);
        }
    }
    Random rng_;
    std::array<double, kBands> hit_gain_{}, hit_early_{}, hit_t60_{}, rate_{}, early_rate_{};
    std::array<Svf, kBands> fband_{}, nband_{};
    std::array<bool, kBands> band_on_{};
    std::array<double, kBands> env_{}, early_{}, inj_{}, gain_{}, early_gain_{}, decay_{}, early_decay_{};
    double inj_sr_ = 0.0;
    bool on_ = false;
};

}  // namespace sonoforge::dsp::physics
