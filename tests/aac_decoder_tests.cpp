// The engine's own AAC-LC decoder (docs/aac.md).
// - One spectral line alone, long and short windows, both window shapes: the PCM against the transform's formula, written out here.
// - Restarting: a Reset and one unit of pre-roll give the continuous decode, bit for bit.
// - Damage: truncated, corrupted and random units never crash, never give a sample that is not finite, and leave the next good
//   units exact.
// - No allocation once configured.
// - Windows: random valid units (every codebook, escapes, pulses, TNS, mid/side, intensity, grouped short windows, both shapes)
//   against Windows' own decoder.
#include "media/codec/AacDecoder.hpp"
#include "allocation_probe.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#if defined(_WIN32)
#include "media/platform/windows/Win32AacDecoder.hpp"
#endif
using namespace media::codec;
namespace {
struct HuffmanCode { std::uint32_t code; std::uint8_t bits; std::uint16_t symbol; };
#include "../src/codec/AacTables.inc"
int failures = 0;
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("FAIL %d: %s\n", __LINE__, #x); } } while (false)
constexpr double kPi = 3.14159265358979323846;
using Unit = std::vector<std::byte>;
struct Bits {
    Unit b; unsigned n = 0;
    void Put(unsigned v, unsigned count) { while (count) { if (n % 8 == 0) b.push_back(std::byte{0}); if (v >> --count & 1) b.back() |= static_cast<std::byte>(0x80u >> (n % 8)); ++n; } }
};
std::uint32_t seed = 1;
unsigned Random(unsigned below) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed % below; }
template<std::size_t N> const HuffmanCode* Find(const HuffmanCode (&codes)[N], unsigned symbol) { for (const auto& c : codes) if (c.symbol == symbol) return &c; return nullptr; }
template<std::size_t N> const HuffmanCode& Any(const HuffmanCode (&codes)[N]) { return codes[Random(N)]; }
void Put(Bits& b, const HuffmanCode* c) { if (c) b.Put(c->code, c->bits); else CHECK(c != nullptr); }
void Scale(Bits& b, int difference) { Put(b, Find(kBook12, static_cast<unsigned>(difference + 60))); }
const std::byte kStereo[2]{std::byte{0x11}, std::byte{0x90}}, kMono[2]{std::byte{0x11}, std::byte{0x88}}; // AAC-LC, 48 kHz.

// ---- One line ----
constexpr unsigned kShortBands[15]{0, 4, 8, 12, 16, 20, 28, 36, 44, 56, 68, 80, 96, 112, 128}; // 48 kHz.
// A mono unit with one line of value 1 at `gain`: line k (0 to 3) of the long window, or of short window w (each its own group).
Unit OneLine(unsigned sequence, unsigned shape, unsigned k, unsigned w, unsigned gain) {
    Bits b; b.Put(0, 7); b.Put(gain, 8); b.Put(0, 1); b.Put(sequence, 2); b.Put(shape, 1);
    const bool eight = sequence == 2;
    if (eight) { b.Put(1, 4); b.Put(0, 7); } else { b.Put(1, 6); b.Put(0, 1); }
    const unsigned groups = eight ? 8 : 1;
    for (unsigned g = 0; g < groups; ++g) { b.Put(g == w ? 1 : 0, 4); b.Put(1, eight ? 3 : 5); }
    Scale(b, 0); b.Put(0, 3); // One coded band in all; no pulses, TNS or gain control.
    Put(b, Find(kBook1, 0x55u + (1u << (6 - 2 * k)))); // Book 1's values are 2 bits each, plus 1.
    b.Put(7, 3); return b.b;
}
Unit Silence(unsigned sequence, unsigned shape) {
    Bits b; b.Put(0, 7); b.Put(100, 8); b.Put(0, 1); b.Put(sequence, 2); b.Put(shape, 1);
    if (sequence == 2) { b.Put(0, 4); b.Put(127, 7); } else { b.Put(0, 6); b.Put(0, 1); }
    b.Put(0, 3); b.Put(7, 3); return b.b;
}
double Rising(unsigned shape, unsigned n, unsigned i) { // The window's rising half, n samples.
    if (!shape) return std::sin(kPi * (i + 0.5) / (2 * n));
    const double alpha = n == 1024 ? 4 : 6; double part = 0, all = 0;
    for (unsigned j = 0; j <= n; ++j) {
        const double r = (j - n / 2.0) / (n / 2.0), x = kPi * alpha * std::sqrt(1 - r * r); double term = 1, sum = 1;
        for (unsigned q = 1; q < 80; ++q) { term *= x * x / (4.0 * q * q); sum += term; }
        all += sum; if (j <= i) part += sum;
    }
    return std::sqrt(part / all);
}
void Lines() {
    auto d = std::make_unique<AacDecoder>(); CHECK(d->Configure(kMono)); double worst = 0;
    static float pcm[4][1024];
    for (unsigned shape = 0; shape < 2; ++shape) for (unsigned eight = 0; eight < 2; ++eight) for (unsigned k = 0; k < 4; ++k) for (unsigned w = 0; w < (eight ? 8u : 1u); w += 3) {
        d->Reset();
        const unsigned gain = 160, before = eight ? 1 : 0, after = eight ? 3 : 0; // Start, eight short, stop; or long throughout.
        CHECK(d->Decode(Silence(before, shape), pcm[0]) && d->Decode(OneLine(eight ? 2 : 0, shape, k, w, gain), pcm[1]) && d->Decode(Silence(after, shape), pcm[2]));
        const unsigned m = eight ? 128 : 1024, at = eight ? 448 + 128 * w : 0; const double level = std::exp2((gain - 100) / 4.0) / 32768 / m;
        std::vector<double> rise(m); for (unsigned i = 0; i < m; ++i) rise[i] = Rising(shape, m, i);
        for (unsigned n = 0; n < 2048; ++n) {
            double expected = 0;
            if (n >= at && n < at + 2 * m) { const unsigned i = n - at; expected = level * (i < m ? rise[i] : rise[2 * m - 1 - i]) * std::cos(kPi / m * (i + 0.5 + m / 2.0) * (k + 0.5)); }
            worst = (std::max)(worst, std::fabs(expected - pcm[1 + n / 1024][n % 1024]) / level);
        }
    }
    std::printf("One line, 40 cases: at most %.2e of its level off the formula\n", worst);
    CHECK(worst < 1e-6);
}
// ---- Random valid units ----
struct Shape { unsigned sequence = 0, shape = 0, max_sfb = 0, groups = 1, length[8]{1}; };
struct Options { bool noise = false; };
void Spectral(Bits& b, unsigned book) {
    const HuffmanCode* c = nullptr;
    switch (book) {
    case 1: c = &Any(kBook1); break; case 2: c = &Any(kBook2); break; case 3: c = &Any(kBook3); break; case 4: c = &Any(kBook4); break;
    case 5: c = &Any(kBook5); break; case 6: c = &Any(kBook6); break; case 7: c = &Any(kBook7); break; case 8: c = &Any(kBook8); break;
    case 9: c = &Any(kBook9); break; case 10: c = &Any(kBook10); break; default: c = &Any(kBook11); break;
    }
    b.Put(c->code, c->bits);
    const bool four = book <= 4; if (book == 1 || book == 2 || book == 5 || book == 6) return;
    unsigned escapes = 0;
    for (unsigned i = 0; i < (four ? 4u : 2u); ++i) { const unsigned v = four ? c->symbol >> (6 - 2 * i) & 3 : c->symbol >> (5 - 5 * i) & 31; if (v) b.Put(Random(2), 1); escapes += book == 11 && v == 16; }
    for (; escapes; --escapes) { const unsigned more = Random(4); b.Put((1u << (more + 1)) - 2, more + 1); b.Put(Random(1u << (more + 4)), more + 4); }
}
void Window(Bits& b, const Shape& s) {
    b.Put(0, 1); b.Put(s.sequence, 2); b.Put(s.shape, 1);
    if (s.sequence == 2) { b.Put(s.max_sfb, 4); for (unsigned g = 0; g < s.groups; ++g) { if (g) b.Put(0, 1); for (unsigned w = 1; w < s.length[g]; ++w) b.Put(1, 1); } }
    else { b.Put(s.max_sfb, 6); b.Put(0, 1); }
}
constexpr unsigned kLongBands[50]{0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 48, 56, 64, 72, 80, 88, 96, 108, 120, 132, 144, 160, 176, 196, 216, 240, 264, 292, 320,
                                  352, 384, 416, 448, 480, 512, 544, 576, 608, 640, 672, 704, 736, 768, 800, 832, 864, 896, 928, 1024};
void Channel(Bits& b, const Shape& s, bool common, bool right, const Options& o) {
    const bool eight = s.sequence == 2, pulses = !eight && s.max_sfb && !Random(3);
    const unsigned gain = 120 + Random(16); b.Put(gain, 8);
    if (!common) Window(b, s);
    unsigned book[8][51]{};
    for (unsigned g = 0; g < s.groups; ++g) for (unsigned band = 0; band < s.max_sfb;) {
        unsigned kind = pulses ? 1 + Random(11) : Random(12);
        if (!pulses && right && common && !Random(6)) kind = 14 + Random(2);
        if (o.noise && !pulses && !Random(6)) kind = 13;
        unsigned length = 1 + Random((std::min)(eight ? 9u : 40u, s.max_sfb - band));
        b.Put(kind, 4); const unsigned all = eight ? 7 : 31; unsigned rest = length;
        for (; rest >= all; rest -= all) b.Put(all, eight ? 3 : 5);
        b.Put(rest, eight ? 3 : 5);
        for (; length; --length) book[g][band++] = kind;
    }
    int scale = static_cast<int>(gain), position = 0; bool first = true;
    for (unsigned g = 0; g < s.groups; ++g) for (unsigned band = 0; band < s.max_sfb; ++band) {
        const int step = static_cast<int>(Random(9)) - 4;
        if (!book[g][band]) continue;
        if (book[g][band] == 13) { if (first) b.Put(256 + Random(40), 9); else Scale(b, step / 2); first = false; continue; }
        int& value = book[g][band] >= 14 ? position : scale; const int low = book[g][band] >= 14 ? -20 : 110, high = book[g][band] >= 14 ? 20 : 145;
        const int next = (std::min)(high, (std::max)(low, value + step)); Scale(b, next - value); value = next;
    }
    b.Put(pulses, 1);
    if (pulses) { const unsigned n = Random(4), start = Random((std::min)(s.max_sfb, 40u)); b.Put(n, 2); b.Put(start, 6);
        for (unsigned i = 0, at = kLongBands[start]; i <= n; ++i) { const unsigned end = kLongBands[s.max_sfb] - 1; const unsigned step = at < end ? Random((std::min)(32u, end - at + 1)) : 0; at += step; b.Put(step, 5); b.Put(Random(16), 4); } }
    const bool tns = !Random(3); b.Put(tns, 1);
    if (tns) for (unsigned w = 0; w < (eight ? 8u : 1u); ++w) {
        const unsigned filters = Random(eight ? 2 : 4); b.Put(filters, eight ? 1 : 2); if (!filters) continue;
        const unsigned fine = Random(2); b.Put(fine, 1);
        for (unsigned f = 0; f < filters; ++f) {
            const unsigned order = Random(eight ? 8 : 13); b.Put(1 + Random(eight ? 8 : 20), eight ? 4 : 6); b.Put(order, eight ? 3 : 5);
            if (!order) continue;
            const unsigned compress = Random(2); b.Put(Random(2), 1); b.Put(compress, 1);
            // Small reflection coefficients: the filter's gain stays moderate.
            for (unsigned i = 0; i < order; ++i) { const unsigned width = 3 + fine - compress; const int q = static_cast<int>(Random(3)) - 1; b.Put(static_cast<unsigned>(q) & ((1u << width) - 1), width); }
        }
    }
    b.Put(0, 1);
    for (unsigned g = 0; g < s.groups; ++g) for (unsigned band = 0; band < s.max_sfb; ++band) {
        const unsigned k = book[g][band]; if (!k || k > 11) continue;
        const unsigned lines = eight ? kShortBands[band + 1] - kShortBands[band] : kLongBands[band + 1] - kLongBands[band];
        for (unsigned i = 0; i < s.length[g] * lines; i += k <= 4 ? 4 : 2) Spectral(b, k);
    }
}
Unit Pair(unsigned sequence, const Options& o = {}) {
    Bits b; b.Put(1, 3); b.Put(0, 4);
    const auto make = [&] {
        Shape s; s.sequence = sequence; s.shape = Random(2); s.max_sfb = Random(sequence == 2 ? 15 : 50);
        if (sequence == 2) for (unsigned w = 1; w < 8; ++w) { if (Random(2)) ++s.length[s.groups - 1]; else s.length[s.groups++] = 1; }
        return s;
    };
    const auto left = make(), right = make(); const bool common = Random(4) != 0; b.Put(common, 1);
    if (common) { Window(b, left); const unsigned ms = Random(3); b.Put(ms, 2); if (ms == 1) for (unsigned i = 0; i < left.groups * left.max_sfb; ++i) b.Put(Random(2), 1); }
    Channel(b, left, common, false, o); Channel(b, common ? left : right, common, true, o);
    b.Put(7, 3); return b.b;
}
// A stream whose window sequences follow each other as the standard has them.
std::vector<Unit> Stream(unsigned units, const Options& o = {}) {
    std::vector<Unit> s; unsigned sequence = 0;
    while (s.size() < units) { s.push_back(Pair(sequence, o)); sequence = sequence == 0 || sequence == 3 ? (Random(3) ? 0 : 1) : Random(2) ? 2 : 3; }
    return s;
}
void Restart() {
    const auto stream = Stream(60, {}); auto d = std::make_unique<AacDecoder>(); CHECK(d->Configure(kStereo));
    std::vector<float> whole(60 * 2048), again(2048);
    for (unsigned i = 0; i < 60; ++i) CHECK(d->Decode(stream[i], &whole[i * 2048]));
    for (unsigned i = 1; i < 60; ++i) { d->Reset(); CHECK(d->Decode(stream[i - 1], again.data()) && d->Decode(stream[i], again.data())); CHECK(std::memcmp(again.data(), &whole[i * 2048], 8192) == 0); }
}
void Damage() {
    const auto stream = Stream(300, {true}); auto d = std::make_unique<AacDecoder>(); CHECK(d->Configure(kStereo));
    static float pcm[2048], clean[2048]; unsigned refused = 0, tried = 0; bool finite = true;
    const auto play = [&](std::span<const std::byte> u) { ++tried; refused += !d->Decode(u, pcm); for (float v : pcm) finite = finite && std::isfinite(v); };
    for (const auto& u : stream) {
        for (unsigned t = 0; t < 8; ++t) play(std::span(u).first(Random(static_cast<unsigned>(u.size()))));
        for (unsigned t = 0; t < 24; ++t) { auto bad = u; for (unsigned f = 0; f <= t / 8; ++f) bad[Random(static_cast<unsigned>(bad.size()))] ^= static_cast<std::byte>(1u << Random(8)); play(bad); }
    }
    for (unsigned t = 0; t < 20000; ++t) { Unit noise(Random(400)); for (auto& v : noise) v = static_cast<std::byte>(Random(256)); play(noise); }
    CHECK(finite && refused > 10000 && d->Damaged() == refused);
    const auto good = Stream(3); auto fresh = std::make_unique<AacDecoder>(); CHECK(fresh->Configure(kStereo));
    for (const auto& u : good) { (void)d->Decode(u, pcm); (void)fresh->Decode(u, clean); }
    CHECK(std::memcmp(pcm, clean, sizeof(pcm)) == 0);
    std::printf("Damage: %u units, %u refused, every sample finite; good units after them exact\n", tried, refused);
}
void Cost() {
    const auto stream = Stream(200, {true}); auto d = std::make_unique<AacDecoder>(); CHECK(d->Configure(kStereo)); static float pcm[2048];
    allocation_probe::Begin(); const auto start = std::chrono::steady_clock::now();
    CHECK(d->Configure(kStereo)); for (const auto& u : stream) (void)d->Decode(u, pcm);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); const auto allocations = allocation_probe::End();
    CHECK(allocations == 0);
    std::printf("Cost: %.1f us a stereo unit (21333 us of sound); %zu bytes of state; %llu allocations\n", seconds / 200 * 1e6, sizeof(AacDecoder), static_cast<unsigned long long>(allocations));
}
#if defined(_WIN32)
void Platform() {
    using media::platform::windows::Win32AacDecoder;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) { CHECK(false); return; }
    {
        Win32AacDecoder platform; auto own = std::make_unique<AacDecoder>(); CHECK(own->Configure(kStereo));
        if (!platform.PreparePlatform(kStereo, 48000)) { std::puts("SKIP no platform AAC decoder"); return; }
        const auto stream = Stream(2000); std::vector<float> mine(2000 * 2048), theirs(2000 * 2048 + 2048); std::size_t frames = 0; unsigned refused = 0;
        for (unsigned i = 0; i < 2000; ++i) {
            refused += !own->Decode(stream[i], &mine[i * std::size_t{2048}]);
            CHECK(platform.Decode(stream[i], i * 213333ll, 213333));
            frames += platform.Read(std::as_writable_bytes(std::span(theirs).subspan(frames * 2)));
        }
        double error = 0, power = 0, worst = -300; unsigned worst_unit = 0;
        for (std::size_t u = 0; u < frames / 1024; ++u) {
            double e = 0, p = 1e-12;
            for (std::size_t i = u * 2048; i < (u + 1) * 2048; ++i) { const double x = static_cast<double>(mine[i]) - theirs[i]; e += x * x; p += static_cast<double>(theirs[i]) * theirs[i]; }
            error += e; power += p; const double db = 10 * std::log10(e / p + 1e-30); if (db > worst) { worst = db; worst_unit = static_cast<unsigned>(u); }
        }
        std::printf("Against Windows' decoder: %zu random units, %u refused; difference %.1f dB of the sound, worst unit %.1f dB (%u)\n", frames / 1024, refused, 10 * std::log10(error / power), worst, worst_unit);
        CHECK(refused == 0 && frames >= 1999 * 1024 && worst < -80);
    }
    (void)MFShutdown(); CoUninitialize();
}
#endif
}
int main() {
    Lines(); Restart(); Damage(); Cost();
#if defined(_WIN32)
    Platform();
#endif
    std::printf("AAC decoder: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
