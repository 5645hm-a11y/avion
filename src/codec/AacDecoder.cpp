#include "media/codec/AacDecoder.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace media::codec {
namespace {
constexpr double kPi = 3.14159265358979323846;
struct HuffmanCode { std::uint32_t code; std::uint8_t bits; std::uint16_t symbol; };
#include "AacTables.inc"
// A codebook as a binary tree: node[n][bit] is the next node, or ~symbol.
template<std::size_t N> struct Tree { std::int16_t node[N][2]{}; };
template<std::size_t N> consteval Tree<N> Build(const HuffmanCode (&codes)[N]) {
    Tree<N> tree{}; unsigned used = 1; // N codes make N - 1 inner nodes.
    for (const auto& c : codes) {
        unsigned at = 0;
        for (unsigned b = c.bits; b-- > 1;) {
            auto& next = tree.node[at][(c.code >> b) & 1];
            if (!next) next = static_cast<std::int16_t>(used++);
            at = static_cast<unsigned>(next);
        }
        tree.node[at][c.code & 1] = static_cast<std::int16_t>(~static_cast<int>(c.symbol));
    }
    return tree;
}
constexpr auto kTree1 = Build(kBook1), kTree2 = Build(kBook2), kTree3 = Build(kBook3), kTree4 = Build(kBook4);
constexpr auto kTree5 = Build(kBook5), kTree6 = Build(kBook6);
constexpr auto kTree7 = Build(kBook7), kTree8 = Build(kBook8);
constexpr auto kTree9 = Build(kBook9), kTree10 = Build(kBook10);
constexpr auto kTree11 = Build(kBook11);
constexpr auto kTreeScale = Build(kBook12);
constexpr const std::int16_t (*kTrees[12])[2]{nullptr, kTree1.node, kTree2.node, kTree3.node, kTree4.node, kTree5.node, kTree6.node,
                                               kTree7.node, kTree8.node, kTree9.node, kTree10.node, kTree11.node};
constexpr unsigned kNoiseBook = 13, kIntensityOut = 14, kIntensityIn = 15;

// Scale factor bands (4.5.4), by sampling_frequency_index.
constexpr std::uint16_t kLong96[]{0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 108, 120, 132, 144, 156, 172, 188, 212, 240, 276,
                                  320, 384, 448, 512, 576, 640, 704, 768, 832, 896, 960, 1024};
constexpr std::uint16_t kLong64[]{0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 100, 112, 124, 140, 156, 172, 192, 216, 240, 268, 304,
                                  344, 384, 424, 464, 504, 544, 584, 624, 664, 704, 744, 784, 824, 864, 904, 944, 984, 1024};
constexpr std::uint16_t kLong48[]{0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 48, 56, 64, 72, 80, 88, 96, 108, 120, 132, 144, 160, 176, 196, 216, 240, 264, 292, 320,
                                  352, 384, 416, 448, 480, 512, 544, 576, 608, 640, 672, 704, 736, 768, 800, 832, 864, 896, 928, 1024};
constexpr std::uint16_t kLong32[]{0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 48, 56, 64, 72, 80, 88, 96, 108, 120, 132, 144, 160, 176, 196, 216, 240, 264, 292, 320,
                                  352, 384, 416, 448, 480, 512, 544, 576, 608, 640, 672, 704, 736, 768, 800, 832, 864, 896, 928, 960, 992, 1024};
constexpr std::uint16_t kLong24[]{0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 52, 60, 68, 76, 84, 92, 100, 108, 116, 124, 136, 148, 160, 172, 188, 204, 220, 240,
                                  260, 284, 308, 336, 364, 396, 432, 468, 508, 552, 600, 652, 704, 768, 832, 896, 960, 1024};
constexpr std::uint16_t kLong16[]{0, 8, 16, 24, 32, 40, 48, 56, 64, 72, 80, 88, 100, 112, 124, 136, 148, 160, 172, 184, 196, 212, 228, 244, 260, 280, 300, 320,
                                  344, 368, 396, 424, 456, 492, 532, 572, 616, 664, 716, 772, 832, 896, 960, 1024};
constexpr std::uint16_t kLong8[]{0, 12, 24, 36, 48, 60, 72, 84, 96, 108, 120, 132, 144, 156, 172, 188, 204, 220, 236, 252, 268, 288, 308, 328, 348, 372, 396, 420,
                                 448, 476, 508, 544, 580, 620, 664, 712, 764, 820, 880, 944, 1024};
constexpr std::uint16_t kShort96[]{0, 4, 8, 12, 16, 20, 24, 32, 40, 48, 64, 92, 128};
constexpr std::uint16_t kShort48[]{0, 4, 8, 12, 16, 20, 28, 36, 44, 56, 68, 80, 96, 112, 128};
constexpr std::uint16_t kShort24[]{0, 4, 8, 12, 16, 20, 24, 28, 36, 44, 52, 64, 76, 92, 108, 128};
constexpr std::uint16_t kShort16[]{0, 4, 8, 12, 16, 20, 24, 28, 32, 40, 48, 60, 72, 88, 108, 128};
constexpr std::uint16_t kShort8[]{0, 4, 8, 12, 16, 20, 24, 28, 36, 44, 52, 60, 72, 88, 108, 128};
struct Bands { const std::uint16_t* offsets; std::uint8_t count, tns; };
#define BANDS(table, tns) Bands{table, static_cast<std::uint8_t>(std::size(table) - 1), tns}
constexpr Bands kLong[12]{BANDS(kLong96, 31), BANDS(kLong96, 31), BANDS(kLong64, 34), BANDS(kLong48, 40), BANDS(kLong48, 42), BANDS(kLong32, 51),
                          BANDS(kLong24, 46), BANDS(kLong24, 46), BANDS(kLong16, 42), BANDS(kLong16, 42), BANDS(kLong16, 42), BANDS(kLong8, 39)};
constexpr Bands kShort[12]{BANDS(kShort96, 9), BANDS(kShort96, 9), BANDS(kShort96, 10), BANDS(kShort48, 14), BANDS(kShort48, 14), BANDS(kShort48, 14),
                           BANDS(kShort24, 14), BANDS(kShort24, 14), BANDS(kShort16, 14), BANDS(kShort16, 14), BANDS(kShort16, 14), BANDS(kShort8, 14)};
#undef BANDS

struct Complex { double re, im; };
constexpr unsigned kLongSequence = 0, kStart = 1, kEight = 2, kStop = 3;
// Windows, twiddles and powers, made once (the first Configure), read by every decoder.
struct Shared {
    double long_window[2][1024], short_window[2][128]; // Rising halves; [0] sine, [1] Kaiser-Bessel (alpha 4 and 6).
    Complex long_twiddle[512], short_twiddle[64], root[512];
    double power[8192];                               // n^(4/3).
    static void Bessel(double* window, unsigned n, double alpha) noexcept {
        const auto i0 = [](double x) noexcept { double sum = 1, term = 1; for (unsigned k = 1; k < 64; ++k) { term *= (x / (2.0 * k)) * (x / (2.0 * k)); sum += term; } return sum; };
        double total = 0;
        for (unsigned i = 0; i <= n; ++i) { const double r = 2.0 * i / n - 1; total += i0(kPi * alpha * std::sqrt((std::max)(0.0, 1 - r * r))); if (i < n) window[i] = total; }
        for (unsigned i = 0; i < n; ++i) window[i] = std::sqrt(window[i] / total);
    }
    static void Twiddle(Complex* t, unsigned m) noexcept { for (unsigned i = 0; i < m / 2; ++i) { const double a = -kPi * (8.0 * i + 1) / (8.0 * m); t[i] = {std::cos(a), std::sin(a)}; } }
    Shared() noexcept {
        for (unsigned i = 0; i < 1024; ++i) long_window[0][i] = std::sin(kPi * (i + 0.5) / 2048);
        for (unsigned i = 0; i < 128; ++i) short_window[0][i] = std::sin(kPi * (i + 0.5) / 256);
        Bessel(long_window[1], 1024, 4); Bessel(short_window[1], 128, 6);
        Twiddle(long_twiddle, 1024); Twiddle(short_twiddle, 128);
        for (unsigned i = 0; i < 512; ++i) root[i] = {std::cos(-2 * kPi * i / 512), std::sin(-2 * kPi * i / 512)};
        for (unsigned i = 0; i < 8192; ++i) power[i] = std::cbrt(static_cast<double>(i)) * i;
    }
};
const Shared& Tables() noexcept { static const Shared shared; return shared; }
Complex Multiply(Complex a, Complex b) noexcept { return {a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re}; }
void Fft(Complex* x, unsigned n) noexcept { // In place, n a power of two up to 512.
    for (unsigned i = 1, j = 0; i < n; ++i) { unsigned bit = n >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit; if (i < j) std::swap(x[i], x[j]); }
    const auto& root = Tables().root;
    for (unsigned size = 2; size <= n; size *= 2)
        for (unsigned start = 0; start < n; start += size) for (unsigned k = 0; k < size / 2; ++k) {
            const Complex a = x[start + k], b = Multiply(x[start + k + size / 2], root[k * (512 / size)]);
            x[start + k] = {a.re + b.re, a.im + b.im}; x[start + k + size / 2] = {a.re - b.re, a.im - b.im};
        }
}
// The inverse MDCT of m lines (1024 or 128) into 2m samples, scaled 1 / m: a DCT-IV through an m/2-point complex transform.
void Inverse(const double* lines, unsigned m, double* out) noexcept {
    const Complex* t = m == 1024 ? Tables().long_twiddle : Tables().short_twiddle;
    Complex z[512]; double u[1024];
    for (unsigned i = 0; i < m / 2; ++i) z[i] = Multiply({lines[2 * i], lines[m - 1 - 2 * i]}, t[i]);
    Fft(z, m / 2);
    for (unsigned i = 0; i < m / 2; ++i) { const auto w = Multiply(z[i], t[i]); u[2 * i] = w.re / m; u[m - 1 - 2 * i] = -w.im / m; }
    for (unsigned i = 0; i < m / 2; ++i) { out[i] = u[i + m / 2]; out[3 * m / 2 + i] = -u[i]; }
    for (unsigned i = m / 2; i < 3 * m / 2; ++i) out[i] = -u[3 * m / 2 - 1 - i];
}
}
class AacDecoder::Bits {
public:
    explicit Bits(std::span<const std::byte> data) noexcept : data_(data), end_(data.size() * 8) {}
    unsigned Read(unsigned count) noexcept { unsigned v = 0; while (count--) v = v << 1 | One(); return v; }
    unsigned One() noexcept {
        if (at_ >= end_) { over_ = true; return 0; }
        const auto bit = std::to_integer<unsigned>(data_[at_ >> 3]) >> (7 - (at_ & 7)) & 1u; ++at_; return bit;
    }
    unsigned Code(const std::int16_t (*tree)[2]) noexcept {
        int n = 0; do { n = tree[n][One()]; } while (n > 0 && !over_);
        return n < 0 ? static_cast<unsigned>(~n) : 0;
    }
    void Skip(std::size_t count) noexcept { if (count > end_ - at_) { over_ = true; at_ = end_; } else at_ += count; }
    void Align() noexcept { at_ = (std::min)((at_ + 7) / 8 * 8, end_); }
    [[nodiscard]] bool Over() const noexcept { return over_; }
private:
    std::span<const std::byte> data_; std::size_t at_ = 0, end_ = 0; bool over_ = false;
};
bool AacDecoder::Configure(std::span<const std::byte> config) noexcept {
    if (ParseAacConfig(config, config_) != AacConfigStatus::Ready || config_.channels > kMaxChannels) return false;
    // The band tables' rate: the nearest standard one (4.5.1.1, for an explicit rate).
    constexpr unsigned from[11]{92017, 75132, 55426, 46009, 37566, 27713, 23004, 18783, 13856, 11502, 9391};
    rate_index_ = 0; while (rate_index_ < 11 && config_.sample_rate < from[rate_index_]) ++rate_index_;
    (void)Tables(); damaged_ = 0; Reset();
    return true;
}
void AacDecoder::Reset() noexcept {
    std::memset(overlap_, 0, sizeof(overlap_)); std::memset(previous_shape_, 0, sizeof(previous_shape_)); noise_ = 1;
}
bool AacDecoder::Window(Bits& bits, Ics& ics) const noexcept {
    ics = {};
    if (bits.One()) return false; // Reserved.
    ics.sequence = bits.Read(2); ics.shape = bits.One();
    if (ics.sequence == kEight) {
        ics.max_sfb = bits.Read(4); ics.windows = 8; ics.offsets = kShort[rate_index_].offsets;
        for (unsigned w = 1; w < 8; ++w) { if (bits.One()) ++ics.group_length[ics.groups - 1]; else ics.group_length[ics.groups++] = 1; }
        return ics.max_sfb <= kShort[rate_index_].count;
    }
    ics.max_sfb = bits.Read(6); ics.offsets = kLong[rate_index_].offsets;
    return !bits.One() && ics.max_sfb <= kLong[rate_index_].count; // Prediction belongs to other object types.
}
bool AacDecoder::Stream(Bits& bits, Channel& c, bool common) noexcept {
    const unsigned gain = bits.Read(8);
    if (!common && !Window(bits, c.ics)) return false;
    const auto& ics = c.ics; const bool eight = ics.sequence == kEight;
    // Sections: each band's codebook.
    const unsigned length_bits = eight ? 3 : 5, escape = (1u << length_bits) - 1;
    for (unsigned g = 0; g < ics.groups; ++g)
        for (unsigned band = 0; band < ics.max_sfb;) {
            const unsigned book = bits.Read(4); unsigned length = 0, more = 0;
            do { more = bits.Read(length_bits); length += more; } while (more == escape && !bits.Over());
            if (book == 12 || !length || band + length > ics.max_sfb || bits.Over()) return false;
            for (; length; --length) c.book[g][band++] = static_cast<std::uint8_t>(book);
        }
    // Scale factors, intensity positions and noise levels, each a running sum of its own.
    int scale = static_cast<int>(gain), position = 0, noise = static_cast<int>(gain) - 90; bool first_noise = true;
    for (unsigned g = 0; g < ics.groups; ++g) for (unsigned band = 0; band < ics.max_sfb; ++band) {
        const unsigned book = c.book[g][band]; int value = 0;
        const auto difference = [&]() noexcept { return static_cast<int>(bits.Code(kTreeScale.node)) - 60; };
        if (book == kIntensityIn || book == kIntensityOut) value = position += difference();
        else if (book == kNoiseBook) { noise += first_noise ? static_cast<int>(bits.Read(9)) - 256 : difference(); first_noise = false; value = noise; }
        else if (book) { value = scale += difference(); if (scale < 0 || scale > 255) return false; }
        if (value < -512 || value > 512) return false;
        c.scale[g][band] = static_cast<std::int16_t>(value);
    }
    unsigned pulses = 0, pulse_at[4]{}, pulse_height[4]{};
    if (bits.One()) {
        if (eight) return false;
        pulses = bits.Read(2) + 1; const unsigned start = bits.Read(6);
        if (start >= kLong[rate_index_].count) return false;
        unsigned at = ics.offsets[start];
        for (unsigned i = 0; i < pulses; ++i) { at += bits.Read(5); pulse_at[i] = at; pulse_height[i] = bits.Read(4); if (at >= 1024) return false; }
    }
    c.tns = bits.One() != 0;
    if (c.tns) for (unsigned w = 0; w < ics.windows; ++w) {
        c.filter_count[w] = static_cast<std::uint8_t>(bits.Read(eight ? 1 : 2));
        if (!c.filter_count[w]) continue;
        const unsigned resolution = bits.One() + 3;
        for (unsigned f = 0; f < c.filter_count[w]; ++f) {
            auto& filter = c.filters[w][f];
            filter.length = static_cast<std::uint8_t>(bits.Read(eight ? 4 : 6)); filter.order = static_cast<std::uint8_t>(bits.Read(eight ? 3 : 5));
            if (filter.order > (eight ? 7 : 12)) return false;
            if (!filter.order) continue;
            filter.down = bits.One() != 0; const unsigned width = resolution - bits.One();
            double lpc[13]{1};
            for (unsigned i = 1; i <= filter.order; ++i) {
                int q = static_cast<int>(bits.Read(width)); if (q >> (width - 1)) q -= 1 << width;
                const double k = std::sin(q / (((1 << (resolution - 1)) + (q >= 0 ? -0.5 : 0.5)) / (kPi / 2)));
                double next[13]; std::memcpy(next, lpc, sizeof(next));
                for (unsigned j = 1; j < i; ++j) next[j] = lpc[j] + k * lpc[i - j];
                next[i] = k; std::memcpy(lpc, next, sizeof(next));
            }
            std::copy(lpc + 1, lpc + 1 + filter.order, filter.coefficients);
        }
    }
    if (bits.One()) return false; // Gain control: the scalable sampling rate profile.
    return Spectrum(bits, c, pulses, pulse_at, pulse_height) && !bits.Over();
}
bool AacDecoder::Spectrum(Bits& bits, Channel& c, unsigned pulses, const unsigned* pulse_at, const unsigned* pulse_height) noexcept {
    std::memset(c.spectrum, 0, sizeof(c.spectrum));
    const auto& ics = c.ics; const auto& power = Tables().power;
    unsigned base = 0; // The group's first window.
    for (unsigned g = 0; g < ics.groups; base += ics.group_length[g++]) for (unsigned band = 0; band < ics.max_sfb; ++band) {
        const unsigned book = c.book[g][band];
        if (!book || book >= kNoiseBook) continue;
        const unsigned first = ics.offsets[band], last = ics.offsets[band + 1], dimension = book <= 4 ? 4 : 2;
        const double gain = std::exp2(0.25 * (c.scale[g][band] - 100));
        for (unsigned w = base; w < base + ics.group_length[g]; ++w) for (unsigned line = first; line < last; line += dimension) {
            const unsigned symbol = bits.Code(kTrees[book]); int q[4]{};
            for (unsigned i = 0; i < dimension; ++i) {
                q[i] = dimension == 4 ? static_cast<int>(symbol >> (6 - 2 * i) & 3) : static_cast<int>(symbol >> (5 - 5 * i) & 31);
                if (book <= 2) q[i] -= 1; else if (book == 5 || book == 6) q[i] -= 4;
            }
            if (book == 3 || book == 4 || book >= 7) for (unsigned i = 0; i < dimension; ++i) if (q[i] && bits.One()) q[i] = -q[i];
            if (book == 11) for (unsigned i = 0; i < 2; ++i) if (q[i] == 16 || q[i] == -16) {
                unsigned more = 4; while (bits.One()) if (++more > 12) return false;
                const int value = static_cast<int>((1u << more) + bits.Read(more)); q[i] = q[i] < 0 ? -value : value;
            }
            if (bits.Over()) return false;
            for (unsigned i = 0; i < dimension; ++i) {
                const unsigned at = w * 128 + line + i; int v = q[i];
                for (unsigned p = 0; p < pulses; ++p) if (pulse_at[p] == at) v += v > 0 ? static_cast<int>(pulse_height[p]) : -static_cast<int>(pulse_height[p]);
                const auto size = static_cast<unsigned>(v < 0 ? -v : v);
                const double level = (size < 8192 ? power[size] : std::cbrt(static_cast<double>(size)) * size) * gain;
                c.spectrum[at] = v < 0 ? -level : level;
            }
        }
    }
    return true;
}
void AacDecoder::Noise(Channel& left, Channel* right) noexcept {
    const auto fill = [&](Channel& c, unsigned g, unsigned band, unsigned base) noexcept {
        for (unsigned w = base; w < base + c.ics.group_length[g]; ++w) {
            const unsigned first = w * 128 + c.ics.offsets[band], last = w * 128 + c.ics.offsets[band + 1]; double energy = 0;
            for (unsigned i = first; i < last; ++i) {
                noise_ = noise_ * 1664525u + 1013904223u;
                c.spectrum[i] = static_cast<double>(static_cast<std::int32_t>(noise_)); energy += c.spectrum[i] * c.spectrum[i];
            }
            const double gain = energy > 0 ? std::exp2(0.25 * c.scale[g][band]) / std::sqrt(energy) : 0;
            for (unsigned i = first; i < last; ++i) c.spectrum[i] *= gain;
        }
    };
    unsigned base = 0;
    for (unsigned g = 0; g < left.ics.groups; base += left.ics.group_length[g++]) for (unsigned band = 0; band < left.ics.max_sfb; ++band) {
        const auto seed = noise_; const bool l = left.book[g][band] == kNoiseBook;
        if (l) fill(left, g, band, base);
        if (right && right->book[g][band] == kNoiseBook) { // The same noise on both sides when the band says so.
            const auto after = noise_; const bool same = l && ms_present_ && ms_[g][band];
            if (same) noise_ = seed;
            fill(*right, g, band, base);
            if (same) noise_ = after;
        }
    }
}
void AacDecoder::Stereo(Channel& left, Channel& right) const noexcept {
    const auto& ics = left.ics; unsigned base = 0;
    for (unsigned g = 0; g < ics.groups; base += ics.group_length[g++]) for (unsigned band = 0; band < ics.max_sfb; ++band) {
        const unsigned book = right.book[g][band]; const bool ms = ms_present_ && ms_[g][band];
        const bool intensity = book == kIntensityIn || book == kIntensityOut;
        if (!intensity && (!ms || book == kNoiseBook || left.book[g][band] == kNoiseBook)) continue;
        double gain = intensity ? std::exp2(-0.25 * right.scale[g][band]) : 0;
        if ((book == kIntensityOut) != (ms_present_ == 1 && ms)) gain = -gain;
        for (unsigned w = base; w < base + ics.group_length[g]; ++w)
            for (unsigned i = w * 128 + ics.offsets[band]; i < w * 128 + ics.offsets[band + 1]; ++i) {
                if (intensity) { right.spectrum[i] = left.spectrum[i] * gain; continue; }
                const double m = left.spectrum[i], s = right.spectrum[i]; left.spectrum[i] = m + s; right.spectrum[i] = m - s;
            }
    }
}
void AacDecoder::Tns(Channel& c) const noexcept {
    if (!c.tns) return;
    const auto& bands = c.ics.sequence == kEight ? kShort[rate_index_] : kLong[rate_index_];
    const unsigned limit = (std::min)(static_cast<unsigned>(bands.tns), c.ics.max_sfb);
    for (unsigned w = 0; w < c.ics.windows; ++w) {
        unsigned bottom = bands.count;
        for (unsigned f = 0; f < c.filter_count[w]; ++f) {
            const auto& filter = c.filters[w][f]; const unsigned top = bottom;
            bottom = top > filter.length ? top - filter.length : 0;
            const unsigned first = c.ics.offsets[(std::min)(bottom, limit)], last = c.ics.offsets[(std::min)(top, limit)];
            if (!filter.order || first >= last) continue;
            double* x = c.spectrum + w * 128 + (filter.down ? last - 1 : first); const int step = filter.down ? -1 : 1;
            for (unsigned n = 0; n < last - first; ++n) {
                double y = x[static_cast<int>(n) * step];
                for (unsigned k = 0; k < (std::min)(n, static_cast<unsigned>(filter.order)); ++k) y -= filter.coefficients[k] * x[(static_cast<int>(n) - static_cast<int>(k) - 1) * step];
                x[static_cast<int>(n) * step] = y;
            }
        }
    }
}
void AacDecoder::Synthesize(Channel& c, unsigned output, float* out) noexcept {
    const auto& t = Tables(); const auto& ics = c.ics;
    const double *long_before = t.long_window[previous_shape_[output]], *short_before = t.short_window[previous_shape_[output]];
    const double *long_now = t.long_window[ics.shape], *short_now = t.short_window[ics.shape];
    if (ics.sequence == kEight) {
        std::memset(time_, 0, sizeof(time_)); double block[256];
        for (unsigned w = 0; w < 8; ++w) {
            Inverse(c.spectrum + w * 128, 128, block);
            const double* rising = w ? short_now : short_before; double* to = time_ + 448 + w * 128;
            for (unsigned i = 0; i < 128; ++i) { to[i] += block[i] * rising[i]; to[128 + i] += block[128 + i] * short_now[127 - i]; }
        }
    } else {
        Inverse(c.spectrum, 1024, time_);
        if (ics.sequence == kStop) for (unsigned i = 0; i < 576; ++i) time_[i] *= i < 448 ? 0 : short_before[i - 448];
        else for (unsigned i = 0; i < 1024; ++i) time_[i] *= long_before[i];
        if (ics.sequence == kStart) for (unsigned i = 448; i < 1024; ++i) time_[1024 + i] *= i < 576 ? short_now[575 - i] : 0;
        else for (unsigned i = 0; i < 1024; ++i) time_[1024 + i] *= long_now[1023 - i];
    }
    for (unsigned i = 0; i < 1024; ++i) {
        out[static_cast<std::size_t>(i) * config_.channels + output] = static_cast<float>((time_[i] + overlap_[output][i]) / 32768);
        overlap_[output][i] = time_[1024 + i];
    }
    previous_shape_[output] = static_cast<std::uint8_t>(ics.shape);
}
bool AacDecoder::Units(std::span<const std::byte> unit, float* out, unsigned& done) noexcept {
    Bits bits(unit);
    // The output channel of a speaker: its place among the layout's bits.
    const auto place = [&](std::uint32_t speaker) noexcept { return static_cast<unsigned>(std::popcount(config_.channel_mask & (speaker - 1))); };
    std::uint32_t seen = 0; // Elements of the layout already played.
    for (;;) {
        const unsigned id = bits.Read(3);
        if (bits.Over()) return false;
        if (id == 7) return true;
        if (id == 6) { unsigned n = bits.Read(4); if (n == 15) n += bits.Read(8) - 1; bits.Skip(std::size_t{n} * 8); continue; } // Fill (and SBR, not used).
        const unsigned tag = bits.Read(4);
        if (id == 4) { const bool align = bits.One(); unsigned n = bits.Read(8); if (n == 255) n += bits.Read(8); if (align) bits.Align(); bits.Skip(std::size_t{n} * 8); continue; }
        if (id == 5) { // A program configuration repeated in the stream: the layout is known already.
            bits.Skip(6); unsigned pairs = bits.Read(4); pairs += bits.Read(4); pairs += bits.Read(4);
            unsigned rest = bits.Read(2) * 4; rest += bits.Read(3) * 4; rest += bits.Read(4) * 5;
            if (bits.One()) bits.Skip(4);
            if (bits.One()) bits.Skip(4);
            if (bits.One()) bits.Skip(3);
            bits.Skip(pairs * 5 + rest); bits.Align(); bits.Skip(std::size_t{bits.Read(8)} * 8); continue;
        }
        if (id == 2) return false; // Coupling: ParseAacConfig refuses layouts that have it.
        // The layout's element: by tag when a program configuration names them, else the next of its kind.
        const AacConfig::Element* element = nullptr;
        for (unsigned i = 0; i < config_.element_count && !element; ++i) {
            const auto& e = config_.elements[i];
            if (!(seen >> i & 1) && e.pair == (id == 1) && e.lfe == (id == 3) && (!config_.program_config || e.tag == tag)) { element = &e; seen |= 1u << i; }
        }
        if (!element) return false;
        auto &a = channels_[0], &b = channels_[1];
        const auto finish = [&](Channel& c, std::uint32_t speaker) noexcept { const auto to = place(speaker); Tns(c); Synthesize(c, to, out); done |= 1u << to; };
        if (id != 1) {
            if (!Stream(bits, a, false)) return false;
            Noise(a, nullptr); finish(a, element->speakers); continue;
        }
        const bool common = bits.One() != 0; ms_present_ = 0;
        if (common) {
            if (!Window(bits, a.ics)) return false;
            b.ics = a.ics; ms_present_ = bits.Read(2);
            if (ms_present_ == 3) return false;
            for (unsigned g = 0; g < a.ics.groups; ++g) for (unsigned band = 0; band < a.ics.max_sfb; ++band) ms_[g][band] = ms_present_ == 2 || (ms_present_ == 1 && bits.One());
        }
        if (!Stream(bits, a, common) || !Stream(bits, b, common)) return false;
        if (common) { Noise(a, &b); Stereo(a, b); } else { Noise(a, nullptr); Noise(b, nullptr); }
        const auto low = element->speakers & (~element->speakers + 1);
        finish(a, low); finish(b, element->speakers & ~low);
    }
}
bool AacDecoder::Decode(std::span<const std::byte> unit, float* out) noexcept {
    unsigned done = 0; const bool good = config_.channels && Units(unit, out, done);
    // A channel the unit did not bring (or did not bring whole): silence, that the overlap fades into.
    for (unsigned c = 0; c < config_.channels; ++c) if (!(done >> c & 1)) {
        auto& silent = channels_[0]; silent.ics = {}; silent.ics.shape = previous_shape_[c]; std::memset(silent.spectrum, 0, sizeof(silent.spectrum));
        Synthesize(silent, c, out);
    }
    if (!good) ++damaged_;
    return good;
}
}
