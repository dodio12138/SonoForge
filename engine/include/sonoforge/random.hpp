#pragma once
// Deterministic hashing / random utilities.
//
// Random streams are derived as hash(project_seed, node_id, event_id) so that
// adding or moving unrelated nodes never changes another node's randomness.
// All functions here are noexcept and allocation free (real-time safe).

#include <cmath>
#include <cstdint>
#include <string_view>

namespace sonoforge {

// FNV-1a 64-bit. Stable across platforms.
constexpr uint64_t hash_string(std::string_view s) noexcept {
    uint64_t h = 0xcbf29ce484222325ull;
    for (char c : s) {
        h ^= static_cast<uint8_t>(c);
        h *= 0x100000001b3ull;
    }
    return h;
}

// SplitMix64 finalizer: good avalanche, used to combine seeds.
constexpr uint64_t mix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

constexpr uint64_t derive_seed(uint64_t a, uint64_t b) noexcept {
    return mix64(a ^ mix64(b + 0x632be59bd9b4e019ull));
}

inline uint64_t derive_node_seed(uint64_t project_seed, std::string_view node_id) noexcept {
    return derive_seed(project_seed, hash_string(node_id));
}

// xoshiro256** seeded through SplitMix64. Deterministic on every platform.
class Random {
public:
    explicit Random(uint64_t seed = 0) noexcept { reseed(seed); }

    void reseed(uint64_t seed) noexcept {
        uint64_t x = seed;
        for (auto& s : state_) {
            x += 0x9e3779b97f4a7c15ull;
            uint64_t z = x;
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            s = z ^ (z >> 31);
        }
    }

    uint64_t next_u64() noexcept {
        const uint64_t result = rotl(state_[1] * 5, 7) * 9;
        const uint64_t t = state_[1] << 17;
        state_[2] ^= state_[0];
        state_[3] ^= state_[1];
        state_[1] ^= state_[2];
        state_[0] ^= state_[3];
        state_[2] ^= t;
        state_[3] = rotl(state_[3], 45);
        return result;
    }

    // Uniform in [0, 1).
    double next_unit() noexcept { return static_cast<double>(next_u64() >> 11) * (1.0 / 9007199254740992.0); }

    // Uniform in [-1, 1).
    float next_bipolar() noexcept { return static_cast<float>(next_unit() * 2.0 - 1.0); }

    // Standard normal N(0, 1), Box-Muller. Always consumes two draws, so the
    // stream position never depends on the values.
    double next_gaussian() noexcept {
        const double u = 1.0 - next_unit();  // (0, 1]
        const double v = next_unit();
        return std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586477 * v);
    }

private:
    static constexpr uint64_t rotl(uint64_t x, int k) noexcept { return (x << k) | (x >> (64 - k)); }
    uint64_t state_[4]{};
};

}  // namespace sonoforge
