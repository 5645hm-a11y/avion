#pragma once
#include "media/codec/AacConfig.hpp"
#include <cstddef>
#include <cstdint>
#include <span>

namespace media::codec {
// AAC-LC, decoded by the engine itself (ISO/IEC 14496-3, subpart 4; docs/aac.md): Huffman-coded spectra, scale factors, pulses,
// TNS, mid/side and intensity stereo, perceptual noise, block switching with sine and Kaiser-Bessel windows. Mono to 7.1, any
// layout ParseAacConfig accepts. The arithmetic is double precision; each sample is rounded once, to float.
//
// One unit in, 1024 frames out, always: the first unit's are the encoder's priming, as with the platform's decoder. A unit that is
// damaged, or uses what AAC-LC does not have, plays as silence that the overlap fades into (Damaged() counts it).
// Everything lives in the object (about 150 KiB: put it in an arena); nothing allocates, locks or reads a clock.
class AacDecoder final {
public:
    static constexpr unsigned kFrames = 1024, kMaxChannels = 8;
    // An AudioSpecificConfig. False: not AAC-LC, or a layout ParseAacConfig refuses.
    [[nodiscard]] bool Configure(std::span<const std::byte> config) noexcept;
    [[nodiscard]] const AacConfig& Config() const noexcept { return config_; }
    // `out`: kFrames frames of Config().channels interleaved floats (full scale 1), in the order of channel_mask's bits. False: the
    // unit was damaged (concealed: `out` is written all the same).
    bool Decode(std::span<const std::byte> unit, float* out) noexcept;
    void Reset() noexcept; // A new stream (a seek): the overlap is dropped.
    [[nodiscard]] std::uint32_t Damaged() const noexcept { return damaged_; }
private:
    class Bits;
    static constexpr unsigned kMaxBands = 51;
    struct Ics { // individual_channel_stream's window description.
        unsigned sequence = 0, shape = 0, max_sfb = 0, groups = 1, group_length[8]{1}, windows = 1;
        const std::uint16_t* offsets = nullptr;
    };
    struct Channel {
        Ics ics{};
        std::uint8_t book[8][kMaxBands]{};
        std::int16_t scale[8][kMaxBands]{};
        bool tns = false;
        struct Filter { std::uint8_t length = 0, order = 0; bool down = false; double coefficients[12]{}; } filters[8][4]{};
        std::uint8_t filter_count[8]{};
        double spectrum[1024]{}; // Short windows one after another, 128 lines each.
    };
    bool Window(Bits& bits, Ics& ics) const noexcept;
    bool Stream(Bits& bits, Channel& c, bool common) noexcept;
    bool Spectrum(Bits& bits, Channel& c, unsigned pulses, const unsigned* pulse_at, const unsigned* pulse_height) noexcept;
    void Noise(Channel& left, Channel* right) noexcept;
    void Stereo(Channel& left, Channel& right) const noexcept;
    void Tns(Channel& c) const noexcept;
    void Synthesize(Channel& c, unsigned output, float* out) noexcept;
    bool Units(std::span<const std::byte> unit, float* out, unsigned& done) noexcept;
    AacConfig config_{};
    unsigned rate_index_ = 0;
    std::uint32_t damaged_ = 0, noise_ = 1;
    unsigned ms_present_ = 0; bool ms_[8][kMaxBands]{};
    std::uint8_t previous_shape_[kMaxChannels]{};
    double overlap_[kMaxChannels][1024]{};
    Channel channels_[2]{};
    double time_[2048]{};
};
}
