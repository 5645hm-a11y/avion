// VulkanVideoDecoder on real files: demuxed, parsed and decoded by the engine, read back and compared bit for bit with a reference
// decoder's pictures (tests/data/vulkan_decode/*.crc: one CRC-32 per picture in presentation order, NV12 or P010; made once with
// ffmpeg, which is a development tool only, by tools/linux/reference_crcs.sh). Then a seek decodes the second half again. Nothing may
// be allocated on the heap after preparation. Skips (77) on a machine whose driver does not decode the codec.
// Arguments: media file, reference file; or --bench and a media file (decode speed, no comparison).
#include "allocation_probe.hpp"
#include "media/demux/Demuxer.hpp"
#include "media/platform/FileBlockSource.hpp"
#include "media/platform/vulkan/VulkanVideoDecoder.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {
using namespace media;
using namespace media::platform::vulkan;
int failures = 0;
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)

struct Crc {
    std::uint32_t table[8][256];
    Crc() noexcept {
        for (std::uint32_t i = 0; i < 256; ++i) { auto c = i; for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; table[0][i] = c; }
        for (std::uint32_t i = 0; i < 256; ++i) for (int t = 1; t < 8; ++t) table[t][i] = table[t - 1][i] >> 8 ^ table[0][table[t - 1][i] & 255];
    }
    std::uint32_t Add(std::uint32_t c, const std::byte* data, std::size_t n) const noexcept {
        for (; n >= 8; n -= 8, data += 8) {
            std::uint32_t a, b; std::memcpy(&a, data, 4); std::memcpy(&b, data + 4, 4); a ^= c;
            c = table[7][a & 255] ^ table[6][a >> 8 & 255] ^ table[5][a >> 16 & 255] ^ table[4][a >> 24] ^
                table[3][b & 255] ^ table[2][b >> 8 & 255] ^ table[1][b >> 16 & 255] ^ table[0][b >> 24];
        }
        while (n--) c = c >> 8 ^ table[0][(c ^ std::to_integer<std::uint32_t>(*data++)) & 255];
        return c;
    }
} crc;
std::uint32_t Checksum(const PictureView& v) noexcept {
    const std::size_t row = std::size_t{v.width} * (v.ten_bit ? 2 : 1); std::uint32_t c = ~0u;
    for (std::uint32_t y = 0; y < v.height; ++y) c = crc.Add(c, v.planes[0] + std::size_t{y} * v.pitch, row);
    for (std::uint32_t y = 0; y < v.height / 2; ++y) c = crc.Add(c, v.planes[1] + std::size_t{y} * v.pitch, row);
    return ~c;
}
struct Shown { std::int64_t pts; std::uint32_t crc; };

class Runner {
public:
    core::LinearMemoryArena arena; platform::FileBlockSource source; demux::Demuxer demuxer;
    core::SpscRingBuffer<core::MediaPacket, 8> queue;
    codec::H264SyntaxParser h264; codec::HevcSyntaxParser hevc;
    VulkanVideoDevice device; VulkanVideoDecoder decoder;
    const demux::TrackInfo* track = nullptr;
    bool is_hevc = false, compare = true;
    std::vector<Shown> shown;
    struct Pending { std::uint32_t readback; std::int64_t pts; } pending[VulkanVideoDecoder::kMaxReadbacks]{};
    unsigned oldest = 0, waiting = 0;

    bool Finish() {
        auto& p = pending[oldest]; PictureView view;
        const auto status = decoder.FinishReadback(p.readback, 5000000000ull, view);
        CHECK(status == DecodeStatus::Ready);
        if (status == DecodeStatus::Ready) {
            CHECK(shown.size() < shown.capacity());
            if (shown.size() < shown.capacity()) shown.push_back({p.pts, compare ? Checksum(view) : 0});
        }
        decoder.ReleaseReadback(p.readback);
        oldest = (oldest + 1) % VulkanVideoDecoder::kMaxReadbacks; --waiting;
        return status == DecodeStatus::Ready;
    }
    void Release(const platform::SurfaceHandle* handles, unsigned count) { for (unsigned i = 0; i < count; ++i) CHECK(decoder.ReleaseReference(handles[i])); }
    template <class Parser> bool Decode(Parser& parser, const core::MediaPacket& packet, const platform::BlockView& block) {
        const std::span<const std::byte> unit{block.data + packet.payload_offset, packet.payload_bytes};
        const auto parsed = parser.Parse(unit, track->nal_length_bytes);
        if (parsed == codec::SyntaxStatus::Discard) return true;
        if (parsed != codec::SyntaxStatus::Ready) {
            std::printf("FAIL parse status %u at pts %lld\n", static_cast<unsigned>(parsed), static_cast<long long>(packet.pts_100ns)); ++failures; return false;
        }
        core::VideoFrameDescriptor frame{};
        auto status = decoder.Submit(*parser.Picture(), packet, block, frame);
        while (status == DecodeStatus::WouldBlock && waiting) { if (!Finish()) return false; status = decoder.Submit(*parser.Picture(), packet, block, frame); }
        if (status != DecodeStatus::Submitted) {
            std::printf("FAIL submit status %u, VkResult %d\n", static_cast<unsigned>(status), decoder.LastError()); ++failures; parser.Cancel(); return false;
        }
        platform::SurfaceHandle evicted[17]{}; unsigned count = 0;
        CHECK(parser.Commit({frame.surface_id, frame.surface_generation}, evicted, count));
        Release(evicted, count);
        if (frame.flags == core::VideoFrameFlags::NoDisplay) { CHECK(decoder.Discard(frame)); return true; }
        std::uint32_t readback = 0;
        status = decoder.BeginReadback(frame, readback);
        while (status == DecodeStatus::WouldBlock && waiting) { if (!Finish()) return false; status = decoder.BeginReadback(frame, readback); }
        CHECK(status == DecodeStatus::Submitted);
        if (status != DecodeStatus::Submitted) return false;
        pending[(oldest + waiting++) % VulkanVideoDecoder::kMaxReadbacks] = {readback, packet.pts_100ns};
        return true;
    }
    bool Play() {
        for (;;) {
            const auto status = demuxer.Step(queue);
            while (const auto* p = queue.PeekReadSlot()) {
                bool ok = true;
                if (p->stream_id == track->id) {
                    platform::BlockView block;
                    ok = source.Poll({p->payload_block_id, p->payload_generation}, block) == platform::IoStatus::Ready;
                    CHECK(ok); ok = ok && (is_hevc ? Decode(hevc, *p, block) : Decode(h264, *p, block));
                }
                CHECK(demuxer.ReturnPacket(*p)); (void)queue.ReleaseReadSlot();
                if (!ok) return false;
            }
            if (status == demux::ParseStatus::Failed) { ++failures; std::printf("FAIL demux: %s\n", demux::Demuxer::Name(demuxer.Diagnostic().error)); return false; }
            if (status == demux::ParseStatus::Done) break;
        }
        while (waiting) if (!Finish()) return false;
        return true;
    }
    int Open(const char* path) {
        CHECK(arena.Initialize(96u << 20));
        if (!source.Open(arena, path, platform::FileBlockSource::kLargeBlockBytes) || !demuxer.Initialize(arena, source, {8, 4u << 20, 1})) {
            std::printf("FAIL cannot open %s\n", path); return 1;
        }
        while (!demuxer.MetadataReady()) if (demuxer.Step(queue) == demux::ParseStatus::Failed) { std::printf("FAIL metadata\n"); return 1; }
        for (std::uint32_t i = 0; i < demuxer.TrackCount(); ++i) {
            const auto* t = demuxer.Track(i);
            const bool video = !track && t->refusal == demux::ParseError::None && (t->codec == demux::Codec::H264 || t->codec == demux::Codec::Hevc);
            if (video) track = t; else (void)demuxer.SetEmission(i, false);
        }
        if (!track) { std::printf("FAIL no video track\n"); return 1; }
        is_hevc = track->codec == demux::Codec::Hevc;
        CHECK(is_hevc ? hevc.Initialize(arena) : h264.Initialize(arena));
        for (std::uint32_t i = 0; i < track->parameter_count; ++i) {
            static std::byte nal[65536]; const auto range = track->parameters[i].range;
            if (range.bytes > sizeof(nal) || !source.ReadAt(range.offset, nal, static_cast<std::uint32_t>(range.bytes))) { ++failures; continue; }
            const std::span<const std::byte> unit{nal, static_cast<std::size_t>(range.bytes)};
            CHECK((is_hevc ? hevc.ParameterSet(unit) : h264.ParameterSet(unit)) == codec::SyntaxStatus::Ready);
        }
        const auto* s264 = is_hevc ? nullptr : h264.FirstSps(); const auto* s265 = is_hevc ? hevc.FirstSps() : nullptr;
        if (!s264 && !s265) { std::printf("FAIL no sequence parameter set\n"); return 1; }
        DecoderOptions options; options.codec = is_hevc ? VideoCodec::Hevc : VideoCodec::H264;
        options.width = s264 ? s264->width : s265->width; options.height = s264 ? s264->height : s265->height;
        if (s264) options.h264_profile = s264->profile; else options.ten_bit = s265->bit_depth_luma_minus8 == 2;
        if (!device.Open(options.codec)) { std::printf("SKIP no Vulkan Video device for this codec (VkResult %d)\n", device.LastError()); return failures ? 1 : 77; }
        const auto prepared = decoder.Prepare(arena, device, options);
        if (prepared == DecodeStatus::Unsupported) { std::printf("SKIP %s does not decode this stream (VkResult %d)\n", device.Name(), decoder.LastError()); return failures ? 1 : 77; }
        if (prepared != DecodeStatus::Ready) { std::printf("FAIL prepare: status %u, VkResult %d\n", static_cast<unsigned>(prepared), decoder.LastError()); return 1; }
        std::printf("%s: %s %ux%u%s, %s, status queries %s\n", device.Name(), is_hevc ? "HEVC" : "H.264", options.width, options.height, options.ten_bit ? " 10-bit" : "",
                    decoder.OutputIsReference() ? "output is the reference" : "separate output", device.DecodeStatusQueries() ? "yes" : "no");
        CHECK(arena.Seal()); shown.reserve(200000); return 0;
    }
};
bool ReadReference(const char* path, std::vector<std::uint32_t>& out) {
    std::FILE* f = std::fopen(path, "rb"); if (!f) return false;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) { unsigned v; if (line[0] != '#' && std::sscanf(line, "%x", &v) == 1) out.push_back(v); }
    std::fclose(f); return !out.empty();
}
}
int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc != 3) { std::printf("usage: media_vulkan_decode_tests <media> <reference.crc> | --bench <media>\n"); return 2; }
    const bool bench = std::strcmp(argv[1], "--bench") == 0;
    const auto runner = std::make_unique<Runner>(); auto& r = *runner; r.compare = !bench;
    if (const int code = r.Open(bench ? argv[2] : argv[1])) return code;
    const auto start = std::chrono::steady_clock::now();
    allocation_probe::Begin();
    const bool played = r.Play();
    const auto allocations = allocation_probe::End();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("%zu pictures in %.3f s (%.0f per second, readback%s included), %llu heap allocations\n", r.shown.size(), seconds,
                static_cast<double>(r.shown.size()) / seconds, bench ? "" : " and checksum", static_cast<unsigned long long>(allocations));
    CHECK(played && allocations == 0);
    if (bench) return failures ? 1 : 0;
    const auto by_time = [](const Shown& a, const Shown& b) { return a.pts < b.pts; };
    auto first = r.shown; std::sort(first.begin(), first.end(), by_time);
    std::vector<std::uint32_t> reference;
    if (!ReadReference(argv[2], reference)) { std::printf("FAIL no reference %s\n", argv[2]); return 1; }
    const auto common = (std::min)(first.size(), reference.size());
    unsigned wrong = 0;
    for (std::size_t i = 0; i < common; ++i)
        if (first[i].crc != reference[i] && wrong++ < 5)
            std::printf("  picture %zu (pts %lld): %08x, reference %08x\n", i, static_cast<long long>(first[i].pts), first[i].crc, reference[i]);
    std::printf("%zu of %zu pictures equal the reference decoder's\n", common - wrong, reference.size());
    CHECK(first.size() == reference.size() && !wrong);
    if (!played || first.empty()) return 1;
    // A seek to the middle: the references go back, the session starts again, and the pictures are the same ones.
    platform::SurfaceHandle released[17]{}; unsigned count = 0;
    CHECK(r.is_hevc ? r.hevc.Reset(released, count) : r.h264.Reset(released, count));
    r.Release(released, count); r.decoder.Restart(2); r.shown.clear();
    const auto target = first[first.size() / 2].pts;
    CHECK(r.demuxer.Seek(target, 2)); CHECK(r.Play());
    unsigned different = 0; bool reached = false;
    for (const auto& s : r.shown) {
        const auto same = std::lower_bound(first.begin(), first.end(), s, by_time);
        if (same == first.end() || same->pts != s.pts || same->crc != s.crc) ++different;
        reached = reached || s.pts == target;
    }
    std::printf("seek: %zu pictures again, %u different\n", r.shown.size(), different);
    CHECK(reached && !different);
    if (!failures) std::printf("PASS\n");
    return failures ? 1 : 0;
}
