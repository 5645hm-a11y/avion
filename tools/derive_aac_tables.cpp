// Development tool, not part of the engine: finds AAC's Huffman codebooks (ISO/IEC 14496-3, 4.A) by asking a decoder.
//
// The codebooks are fixed by the standard; no other implementation's source is used for them. Each question is one access unit
// with a chosen bit string where a code word belongs. The platform's decoder plays it, and the spectrum measured from its PCM
// says which symbol it read. A bit string p is a whole code word exactly when the first symbol stays the same whatever bits
// follow it; otherwise p0 and p1 are asked in turn. Every book must come out complete: all its symbols, once each, and a Kraft
// sum of exactly 1.
//
// Usage: media_derive_aac_tables out.inc
#include "media/platform/windows/Win32AacDecoder.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <map>

using media::platform::windows::Win32AacDecoder;
namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr unsigned kLines = 8;
Win32AacDecoder decoder;
double basis[kLines][2048];

std::string Bits(unsigned value, unsigned count) {
    std::string s;
    while (count) s += (value >> --count) & 1 ? '1' : '0';
    return s;
}
std::vector<std::byte> Pack(const std::string& s) {
    std::vector<std::byte> b((s.size() + 7) / 8);
    for (std::size_t i = 0; i < s.size(); ++i) if (s[i] == '1') b[i / 8] |= static_cast<std::byte>(0x80u >> (i % 8));
    return b;
}
// A mono unit up to its section data: one long sine window, `bands` scale factor bands.
std::string Head(unsigned gain, unsigned bands) { return "000" "0000" + Bits(gain, 8) + "0" "00" "0" + Bits(bands, 6) + "0"; }
const std::string kSilence = Head(100, 0) + "000" "111";

// The unit's first lines; false when the decoder refuses it (it plays silence then: a unit must end in its last byte). The
// platform's decoder starts one unit late after a flush, so silence goes first.
bool Ask(const std::string& unit, double (&lines)[kLines]) {
    static float pcm[2048];
    if (!decoder.Flush()) { std::puts("flush failed"); std::exit(1); }
    const std::string* units[]{&kSilence, &unit, &kSilence, &kSilence};
    for (unsigned i = 0; i < 4; ++i) {
        const auto bytes = Pack(*units[i]);
        if (!decoder.Decode(bytes, i * 213333, 213333)) return false;
        if (decoder.Read({reinterpret_cast<std::byte*>(pcm + (i == 3 ? 1024 : 0)), 4096}) != (i ? 1024u : 0u)) { std::puts("unexpected delay"); std::exit(1); }
    }
    double most = 0;
    for (unsigned k = 0; k < kLines; ++k) {
        lines[k] = 0;
        for (unsigned n = 0; n < 2048; ++n) lines[k] += static_cast<double>(pcm[n]) * basis[k][n];
        most = (std::max)(most, std::fabs(lines[k]));
    }
    return most > 0;
}
double scale = 0; // A line of quantised value 1 at gain 100 + kGain.
constexpr unsigned kGain = 160;
int Quantised(double line) { return static_cast<int>(std::lround(std::copysign(std::pow(std::fabs(line) / scale, 0.75), line))); }

struct Code { std::string bits; std::vector<int> symbol; };
constexpr unsigned kDimension[12]{0, 4, 4, 4, 4, 2, 2, 2, 2, 2, 2, 2};
constexpr unsigned kSymbols[12]{0, 81, 81, 81, 81, 81, 81, 64, 64, 169, 169, 289};
bool Unsigned(unsigned book) { return book == 3 || book == 4 || book >= 7; }

// `fixed`, then as many ones as make the unit whole: what is left of its symbols (the all-ones code, never zeros) and the end mark.
// Some length always fits, so silence at every length means that all the symbols read were zeros.
void AskOnes(const std::string& fixed, double (&lines)[kLines]) {
    for (std::size_t bytes = (fixed.size() + 10) / 8; bytes < (fixed.size() + 10) / 8 + 12; ++bytes)
        if (Ask(fixed + std::string(bytes * 8 - fixed.size(), '1'), lines)) return;
}
std::string plus1, minus1; // Book 1's (1,1,1,1) and (-1,-1,-1,-1), once known.
// The first symbol read from `bits` (a book's spectral data from there on); magnitudes for the books with separate signs.
void Symbol(unsigned book, const std::string& bits, std::vector<int>& symbol) {
    double lines[kLines];
    // Two bands of four lines in one section, both scale factors equal to the gain ('0': no difference).
    AskOnes(Head(kGain, 2) + Bits(book, 4) + Bits(2, 5) + "00" "000" + bits, lines);
    symbol.clear();
    for (unsigned i = 0; i < kDimension[book]; ++i) {
        const int q = Quantised(lines[i]);
        symbol.push_back(Unsigned(book) ? std::abs(q) : q);
    }
}

void Walk(unsigned book, const std::string& p, std::vector<Code>& out) {
    if (p.size() > 20) { std::printf("book %u: no code found under %s\n", book, p.c_str()); std::exit(1); }
    std::vector<int> a, b;
    Symbol(book, p + "0", a); Symbol(book, p + "1", b);
    if (!p.empty() && a == b) { out.push_back({p, a}); return; }
    Walk(book, p + "0", out); Walk(book, p + "1", out);
}
// Book 11 has escapes (a run of ones would never end), so a whole code is guessed and proved: p, its signs, its escapes, then
// `zero` (the code of 0,0), and a second band in book 1 that must come back. So must the signs and the escapes' values.
std::string zero11;
bool Ask11(const std::string& bits, std::vector<int>& symbol) {
    double x[kLines];
    if (!Ask(Head(kGain, 2) + Bits(11, 4) + Bits(1, 5) + Bits(1, 4) + Bits(1, 5) + "00" "000" + bits + plus1 + "111", x)) return false;
    for (unsigned i = 4; i < 8; ++i) if (std::fabs(x[i] / scale - 1) > 1e-2) return false;
    if (Quantised(x[2]) || Quantised(x[3])) return false;
    symbol = {Quantised(x[0]), Quantised(x[1])}; return true;
}
bool Proved(const std::string& p, Code& code) {
    for (unsigned nonzero = 0; nonzero <= 2; ++nonzero) for (unsigned escapes = 0; escapes <= nonzero; ++escapes) {
        std::vector<int> first; bool good = true;
        for (unsigned t = 0; t < 4 && good; ++t) {
            std::string bits = p; unsigned wanted[2]{3 + 5 * t, 9 + t};
            for (unsigned i = 0; i < nonzero; ++i) bits += (t >> i) & 1 ? '1' : '0';
            for (unsigned i = 0; i < escapes; ++i) bits += "0" + Bits(wanted[i] & 15, 4);
            std::vector<int> s;
            if (!Ask11(bits + zero11, s)) { good = false; break; }
            unsigned n = 0, e = 0; std::vector<int> magnitude;
            for (int q : s) {
                if (q && ((q < 0) != (((t >> n) & 1) != 0))) good = false;
                if (q) ++n;
                int m = std::abs(q);
                if (m >= 16) { if (e < 2 && m != static_cast<int>(16 + (wanted[e] & 15))) good = false; ++e; m = 16; }
                magnitude.push_back(m);
            }
            good = good && n == nonzero && e == escapes && (t == 0 || magnitude == first);
            first = magnitude;
        }
        if (good) { code = {p, first}; return true; }
    }
    return false;
}
void Walk11(const std::string& p, std::vector<Code>& out) {
    if (p.size() > 14) { std::printf("book 11: no code found under %s\n", p.c_str()); std::exit(1); }
    Code c;
    if (!p.empty() && Proved(p, c)) { out.push_back(c); return; }
    Walk11(p + "0", out); Walk11(p + "1", out);
}
// The scale factor book: the second band's difference, read as its level against the first band's. Two bands of book 1, whose code
// for (1,1,1,1) and (-1,-1,-1,-1) are known by now; both orders must come back.
bool Difference(const std::string& p, int& difference) {
    int found[2]{};
    for (unsigned t = 0; t < 2; ++t) {
        double x[kLines];
        if (!Ask(Head(kGain, 2) + Bits(1, 4) + Bits(2, 5) + "0" + p + "000" + (t ? minus1 + plus1 : plus1 + minus1) + "111", x)) return false;
        const double sign = t ? -1 : 1;
        for (unsigned i = 0; i < 4; ++i) if (std::fabs(sign * x[i] / scale - 1) > 1e-2) return false;
        const double level = -sign * x[4] / scale;
        if (level <= 0) return false;
        for (unsigned i = 5; i < 8; ++i) if (std::fabs(x[i] / x[4] - 1) > 2e-2) return false;
        found[t] = static_cast<int>(std::lround(4 * std::log2(level)));
        if (std::fabs(4 * std::log2(level) - found[t]) > 0.1) return false;
    }
    difference = found[0]; return found[0] == found[1];
}
void WalkScale(const std::string& p, std::vector<Code>& out) {
    if (p.size() > 20) { std::printf("scale factors: no code found under %s\n", p.c_str()); std::exit(1); }
    int d = 0;
    if (!p.empty() && Difference(p, d)) { out.push_back({p, {d}}); return; }
    WalkScale(p + "0", out); WalkScale(p + "1", out);
}
bool Complete(const char* name, const std::vector<Code>& codes, unsigned expected) {
    double kraft = 0; std::map<std::vector<int>, int> seen; std::size_t longest = 0;
    for (const auto& c : codes) { kraft += std::pow(2.0, -static_cast<double>(c.bits.size())); ++seen[c.symbol]; longest = (std::max)(longest, c.bits.size()); }
    const bool good = codes.size() == expected && seen.size() == expected && kraft == 1.0;
    std::printf("%s: %zu codes, %zu symbols (expected %u), longest %zu bits, Kraft sum %.9f: %s\n", name, codes.size(), seen.size(), expected, longest, kraft, good ? "complete" : "WRONG");
    return good;
}
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return 1;
    for (unsigned k = 0; k < kLines; ++k) for (unsigned n = 0; n < 2048; ++n)
        basis[k][n] = std::sin(kPi * (n + 0.5) / 2048) * std::cos(2 * kPi / 2048 * (n + 0.5 + 512) * (k + 0.5));
    const std::byte config[]{std::byte{0x11}, std::byte{0x88}}; // AAC-LC, 48 kHz, mono.
    if (!decoder.PreparePlatform(config, 48000)) { std::puts("no platform decoder"); return 1; }
    // The unit of level: with a guess of 1 the smallest nonzero line of a few strings of book 1 is a quantised 1.
    scale = 1e30; double x[kLines];
    for (unsigned s = 0; s < 64; ++s) {
        AskOnes(Head(kGain, 2) + Bits(1, 4) + Bits(2, 5) + "00" "000" + Bits(s, 6), x);
        for (double v : x) if (std::fabs(v) > 1e-2) scale = (std::min)(scale, std::fabs(v));
    }
    std::printf("level of 1: %g\n", scale);
    if (scale > 1e29) return 1;
    std::vector<std::vector<Code>> books(13); bool good = true;
    for (unsigned b = 1; b <= 10; ++b) {
        Walk(b, "", books[b]); char name[16]; std::snprintf(name, sizeof(name), "book %u", b);
        good = Complete(name, books[b], kSymbols[b]) && good;
    }
    for (const auto& c : books[1]) { if (c.symbol == std::vector<int>{1, 1, 1, 1}) plus1 = c.bits; if (c.symbol == std::vector<int>{-1, -1, -1, -1}) minus1 = c.bits; }
    // (0,0) of book 11: the shortest string that, twice, is silence before the second band.
    for (unsigned n = 1; n < 10 && zero11.empty(); ++n) for (unsigned v = 0; v < (1u << n) && zero11.empty(); ++v) {
        const auto s = Bits(v, n);
        std::vector<int> q;
        if (Ask11(s + s, q) && !q[0] && !q[1]) zero11 = s;
    }
    std::printf("book 11, (0,0): %s\n", zero11.c_str());
    Walk11("", books[11]); good = Complete("book 11", books[11], kSymbols[11]) && good;
    WalkScale("", books[12]); good = Complete("scale factors", books[12], 121) && good;
    if (!good) return 1;
    std::FILE* f = nullptr; if (fopen_s(&f, argv[1], "wb") || !f) return 1;
    std::fputs("// Written by tools/derive_aac_tables.cpp: AAC's Huffman codebooks (ISO/IEC 14496-3, 4.A), found by asking a decoder.\n"
               "// {code, bits, symbol}: four 2-bit or two 5-bit values, first value highest (signed books: plus 1 or 4); scale factors: plus 60.\n", f);
    for (unsigned b = 1; b <= 12; ++b) {
        std::fprintf(f, "constexpr HuffmanCode kBook%u[]{", b); unsigned n = 0;
        for (const auto& c : books[b]) {
            unsigned symbol = 0;
            if (b == 12) symbol = static_cast<unsigned>(c.symbol[0] + 60);
            else for (int q : c.symbol) symbol = symbol << (b <= 4 ? 2 : 5) | static_cast<unsigned>(q + (b <= 2 ? 1 : b == 5 || b == 6 ? 4 : 0));
            std::fprintf(f, "%s{0x%lx,%zu,%u},", n++ % 10 ? "" : "\n    ", std::stoul(c.bits, nullptr, 2), c.bits.size(), symbol);
        }
        std::fputs("\n};\n", f);
    }
    std::fclose(f); decoder.Close(); (void)MFShutdown(); CoUninitialize();
    std::puts("written");
    return 0;
}
