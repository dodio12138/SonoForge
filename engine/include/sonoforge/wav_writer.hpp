#pragma once
// RIFF/WAVE writer. Internal processing is always float32; the delivery
// format is chosen independently. No dither is applied (deterministic output).

#include <cstdint>
#include <string>
#include <vector>

namespace sonoforge {

enum class WavSampleFormat { Pcm16, Pcm24, Float32 };

bool parse_wav_sample_format(const std::string& s, WavSampleFormat& out);  // "16", "24", "32f"

// Writes planar float channels. PCM formats clamp to [-1, 1]; NaN/Inf -> 0.
bool write_wav(const std::string& path, const std::vector<std::vector<float>>& channels, uint32_t sample_rate,
               WavSampleFormat format, std::string* error = nullptr);

// Serialises to an in-memory WAV byte buffer (used by tests and future editor previews).
std::vector<uint8_t> encode_wav(const std::vector<std::vector<float>>& channels, uint32_t sample_rate,
                                WavSampleFormat format);

}  // namespace sonoforge
