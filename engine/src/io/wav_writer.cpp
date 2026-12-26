#include "sonoforge/wav_writer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

namespace sonoforge {

bool parse_wav_sample_format(const std::string& s, WavSampleFormat& out) {
    if (s == "16") out = WavSampleFormat::Pcm16;
    else if (s == "24") out = WavSampleFormat::Pcm24;
    else if (s == "32f" || s == "float") out = WavSampleFormat::Float32;
    else return false;
    return true;
}

namespace {

void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>(v >> 8));
}

void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void put_tag(std::vector<uint8_t>& b, const char* tag) {
    b.insert(b.end(), tag, tag + 4);
}

float sanitize(float x) {
    return std::isfinite(x) ? x : 0.0f;
}

}  // namespace

std::vector<uint8_t> encode_wav(const std::vector<std::vector<float>>& channels, uint32_t sample_rate,
                                WavSampleFormat format) {
    const uint16_t num_channels = static_cast<uint16_t>(channels.size());
    const size_t frames = channels.empty() ? 0 : channels.front().size();
    const uint16_t bytes_per_sample = format == WavSampleFormat::Pcm16 ? 2 : format == WavSampleFormat::Pcm24 ? 3 : 4;
    const uint16_t format_tag = format == WavSampleFormat::Float32 ? 3 : 1;  // IEEE float : PCM
    const uint32_t data_bytes = static_cast<uint32_t>(frames * num_channels * bytes_per_sample);
    const bool is_float = format == WavSampleFormat::Float32;

    std::vector<uint8_t> b;
    b.reserve(64 + data_bytes);
    put_tag(b, "RIFF");
    // RIFF size: "WAVE" + fmt chunk (8 + 16|18) + [fact chunk 12] + data chunk (8 + data)
    const uint32_t fmt_size = is_float ? 18 : 16;
    const uint32_t riff_size = 4 + (8 + fmt_size) + (is_float ? 12 : 0) + (8 + data_bytes) + (data_bytes & 1);
    put_u32(b, riff_size);
    put_tag(b, "WAVE");

    put_tag(b, "fmt ");
    put_u32(b, fmt_size);
    put_u16(b, format_tag);
    put_u16(b, num_channels);
    put_u32(b, sample_rate);
    put_u32(b, sample_rate * num_channels * bytes_per_sample);
    put_u16(b, static_cast<uint16_t>(num_channels * bytes_per_sample));
    put_u16(b, static_cast<uint16_t>(bytes_per_sample * 8));
    if (is_float) {
        put_u16(b, 0);  // cbSize
        put_tag(b, "fact");
        put_u32(b, 4);
        put_u32(b, static_cast<uint32_t>(frames));
    }

    put_tag(b, "data");
    put_u32(b, data_bytes);
    for (size_t f = 0; f < frames; ++f) {
        for (uint16_t c = 0; c < num_channels; ++c) {
            const float x = sanitize(channels[c][f]);
            switch (format) {
                case WavSampleFormat::Pcm16: {
                    const float y = std::clamp(x, -1.0f, 1.0f);
                    const auto v = static_cast<int16_t>(std::lrint(y * 32767.0f));
                    put_u16(b, static_cast<uint16_t>(v));
                    break;
                }
                case WavSampleFormat::Pcm24: {
                    const double y = std::clamp(static_cast<double>(x), -1.0, 1.0);
                    const auto v = static_cast<int32_t>(std::lrint(y * 8388607.0));
                    const auto u = static_cast<uint32_t>(v);
                    b.push_back(static_cast<uint8_t>(u & 0xFF));
                    b.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
                    b.push_back(static_cast<uint8_t>((u >> 16) & 0xFF));
                    break;
                }
                case WavSampleFormat::Float32: {
                    uint32_t bits;
                    std::memcpy(&bits, &x, sizeof(bits));
                    put_u32(b, bits);
                    break;
                }
            }
        }
    }
    if (data_bytes & 1) b.push_back(0);  // pad byte
    return b;
}

bool write_wav(const std::string& path, const std::vector<std::vector<float>>& channels, uint32_t sample_rate,
               WavSampleFormat format, std::string* error) {
    const auto bytes = encode_wav(channels, sample_rate, format);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error) *error = "cannot open '" + path + "' for writing";
        return false;
    }
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        if (error) *error = "failed writing '" + path + "'";
        return false;
    }
    return true;
}

}  // namespace sonoforge
