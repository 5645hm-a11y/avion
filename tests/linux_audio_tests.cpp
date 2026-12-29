// The Linux audio sink. No arguments: every rule against a simulated device (time, what was heard, faults), sample for sample.
// `--device <name> [tone]`: a second of silence (or a quiet 1 kHz tone), a pause and a seek on a real device ("default", "server", "hw:0,0") (77: it does not open).
#include "media/platform/posix/LinuxAudioSink.hpp"
#include "allocation_probe.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace media;
using namespace media::platform;
using namespace media::platform::posix;
namespace {
int failures = 0;
#define CHECK(x) do { if (!(x)) { if (failures < 30) std::printf("FAIL %d: %s\n", __LINE__, #x); ++failures; } } while (false)
constexpr unsigned kRate = 48000;
// Heard frames are recorded by their first sample; -1 is a moment without sound.
class FakeDevice final : public PcmDevice {
public:
    std::vector<float> heard, last; // First and last channel of each frame heard.
    std::vector<float> queue;
    std::size_t head = 0, tail = 0; // Frames.
    std::int64_t now = 1000000000;
    double fraction = 0;
    unsigned channels = 2, buffer = 0, latency = 0, most = UINT32_MAX, opens = 0;
    int refuse = 0;     // Open answers this while set.
    int broken = 0;     // Every call answers this while set.
    bool open = false, running = false, dry = false;
    FakeDevice() { heard.reserve(1 << 20); last.reserve(1 << 20); queue.resize(std::size_t{8} << 20); }
    int Open(const char*, const AudioFormat& f, std::uint32_t&, std::uint32_t& b) noexcept override {
        ++opens; if (refuse) return refuse;
        channels = f.channels; buffer = b; head = tail = 0; broken = 0; running = dry = false; open = true; return 0;
    }
    long Avail(long& delay) noexcept override {
        delay = 0;
        if (broken) return broken;
        if (dry) return -EPIPE;
        delay = static_cast<long>(tail - head); return static_cast<long>(buffer - (tail - head));
    }
    long Write(const std::byte* data, std::uint32_t frames) noexcept override {
        if (broken) return broken;
        if (dry) return -EPIPE;
        const auto n = (std::min)({static_cast<std::size_t>(frames), buffer - (tail - head), static_cast<std::size_t>(most)});
        if (!n) return -EAGAIN;
        std::memcpy(queue.data() + tail * channels, data, n * channels * sizeof(float)); tail += n; return static_cast<long>(n);
    }
    int Start() noexcept override { if (broken) return broken; if (tail == head) return -EPIPE; running = true; return 0; }
    int Drop() noexcept override { if (broken) return broken; tail = head; running = dry = false; return 0; }
    int Wait(int) noexcept override { return 1; }
    void Close() noexcept override { open = running = false; head = tail; }
    std::int64_t Now() noexcept override { return now; }
    void Advance(double ms) {
        now += static_cast<std::int64_t>(ms * 10000);
        if (!running || broken) return;
        fraction += ms * kRate / 1000;
        for (; fraction >= 1; fraction -= 1) {
            if (head == tail) { running = false; dry = true; fraction = 0; return; }
            heard.push_back(queue[head * channels]); last.push_back(queue[head * channels + channels - 1]); ++head;
        }
    }
};
struct Rig {
    core::LinearMemoryArena arena;
    FakeDevice device;
    LinuxAudioSink sink;
    std::uint32_t next = 1; // The number the next frame carries.
    bool Open(unsigned channels = 2) {
        LinuxAudioOptions o; o.format.channels = static_cast<std::uint16_t>(channels); o.pcm = &device;
        const bool ok = arena.Initialize(8u * 1024 * 1024) && sink.Prepare(arena, o) == EndpointStatus::Ready;
        CHECK(ok); return ok && arena.Seal();
    }
    void Produce(std::uint32_t frames) {
        const unsigned c = sink.Format().channels;
        while (frames) {
            AudioWriteSpan span{};
            if (sink.TryAcquire(frames, span) != EndpointStatus::Ready) return;
            auto* p = reinterpret_cast<float*>(span.data);
            for (std::uint32_t i = 0; i < span.frames; ++i, ++next) for (unsigned k = 0; k < c; ++k) p[i * c + k] = static_cast<float>(next);
            CHECK(sink.Commit(span.lease, span.frames) == EndpointStatus::Ready); frames -= span.frames;
        }
    }
    // The number of the frame being heard, by the clock: the sink's own count less the silence.
    double Media() {
        AudioClockSample s{};
        CHECK(sink.Clock(s) == EndpointStatus::Ready);
        return static_cast<double>(sink.EndpointOffsetFrames() + s.position) - static_cast<double>(sink.SilenceFrames());
    }
    void Play(int ms, bool produce = true) {
        for (int i = 0; i < ms; ++i) {
            if (produce) Produce(96);
            const auto status = sink.Pump(); CHECK(status == EndpointStatus::Ready || status == EndpointStatus::WouldBlock);
            device.Advance(1);
        }
    }
    // Sound without the silence: 1, 2, 3, ... with nothing lost or repeated.
    bool Continuous() const {
        float expected = 1;
        for (const float v : device.heard) if (v != 0) { if (v != expected) return false; expected += 1; }
        return expected > 1;
    }
    std::size_t Silence() const { return static_cast<std::size_t>(std::count(device.heard.begin(), device.heard.end(), 0.0f)); }
};
void Steady() {
    Rig r; if (!r.Open()) return;
    r.Produce(4096); r.device.most = 100; // Short writes.
    allocation_probe::Begin();
    CHECK(r.sink.Start() == EndpointStatus::Ready);
    for (int i = 0; i < 2000; ++i) {
        r.Play(1); AudioClockSample s{};
        CHECK(r.sink.Clock(s) == EndpointStatus::Ready && s.precise && s.frequency == kRate && s.monotonic_time_100ns == r.device.now);
        CHECK(s.position == r.device.heard.size());
    }
    CHECK(allocation_probe::End() == 0);
    CHECK(r.Continuous() && r.Silence() == 0 && r.sink.Gaps() == 0 && r.sink.Recovery().underruns == 0 && r.device.heard.size() == 96000);
}
void Pause() {
    Rig r; if (!r.Open()) return;
    r.Produce(4096); CHECK(r.sink.Start() == EndpointStatus::Ready);
    for (int i = 0; i < 50; ++i) {
        r.Play(7 + i); r.device.Advance(0.3);
        const double before = r.Media(); AudioClockSample s{}; (void)r.sink.Clock(s);
        CHECK(r.sink.Stop() == EndpointStatus::Ready && r.sink.Clock(s) == EndpointStatus::InvalidArgument);
        r.device.Advance(500);
        const auto generation = s.generation;
        CHECK(r.sink.Start() == EndpointStatus::Ready && r.Media() == before);
        (void)r.sink.Clock(s); CHECK(s.generation == generation || s.generation > 1);
    }
    r.Play(100);
    CHECK(r.Continuous() && r.Silence() == 0 && r.Media() == static_cast<double>(r.device.heard.size()));
}
void Underrun() {
    Rig r; if (!r.Open()) return;
    r.Produce(8192); CHECK(r.sink.Start() == EndpointStatus::Ready);
    r.Play(100); AudioClockSample a{}, b{}; (void)r.sink.Clock(a);
    r.device.Advance(300); // The owner was away; the device ran dry.
    r.Play(100); (void)r.sink.Clock(b);
    CHECK(r.sink.Recovery().underruns == 1 && r.sink.Recovery().losses == 0 && b.generation != a.generation && b.precise);
    CHECK(r.Continuous() && r.Silence() == 0 && r.Media() == static_cast<double>(r.device.heard.size()));
    r.device.Advance(300); (void)r.sink.Clock(b); // Seen by Clock first.
    CHECK(!b.precise && r.sink.Recovery().underruns == 2);
    r.Play(50); CHECK(r.Continuous() && r.Media() == static_cast<double>(r.device.heard.size()));
}
void Gap() {
    Rig r; if (!r.Open()) return;
    r.Produce(4096); CHECK(r.sink.Start() == EndpointStatus::Ready);
    r.Play(50, false); r.Play(200, false); // The producer stops: silence, never an underrun of the device.
    AudioClockSample s{}; (void)r.sink.Clock(s);
    CHECK(r.sink.Gaps() == 1 && !s.precise && r.sink.Recovery().underruns == 0 && r.Silence() > 0);
    r.Play(200); (void)r.sink.Clock(s);
    CHECK(s.precise && r.sink.Gaps() == 1 && r.Continuous() && r.Silence() == r.sink.SilenceFrames());
    CHECK(r.Media() == static_cast<double>(r.device.heard.size() - r.Silence()));
}
void Unplugged() {
    Rig r; if (!r.Open()) return;
    r.Produce(8192); CHECK(r.sink.Start() == EndpointStatus::Ready); r.Play(100);
    const double before = r.Media();
    r.device.broken = -ENODEV; r.device.refuse = -ENOENT;
    r.Play(1000);
    AudioClockSample s{}; CHECK(r.sink.Clock(s) == EndpointStatus::Ready && s.precise);
    CHECK(!r.sink.Attached() && r.sink.Recovery().losses == 1 && r.sink.Recovery().last_loss == -ENODEV && r.sink.Recovery().last_open == -ENOENT);
    CHECK(r.device.opens >= 4 && r.device.opens <= 7);
    // The clock went on at the stream's rate, less at most the lost buffer.
    const double during = r.Media() - before;
    CHECK(during >= 47900 && during <= 48000 + 1920);
    CHECK(r.sink.Stop() == EndpointStatus::Ready); r.device.Advance(100); const double paused = [&] { (void)r.sink.Start(); return r.Media(); }();
    CHECK(std::abs(paused - before - during) <= 1);
    r.device.refuse = 0; r.Play(400);
    CHECK(r.sink.Attached() && r.sink.Recovery().migrations == 1 && r.device.running);
    r.Play(200); (void)r.sink.Clock(s);
    // What is heard is what the clock says.
    CHECK(s.precise && r.device.heard.back() == static_cast<float>(r.Media()));
}
void Seek() {
    Rig r; if (!r.Open()) return;
    r.Produce(8192); CHECK(r.sink.Start() == EndpointStatus::Ready); r.Play(300);
    CHECK(r.sink.Reset() == EndpointStatus::Ready && r.sink.EndpointOffsetFrames() == 0 && r.sink.QueuedFrames() == 0);
    r.device.heard.clear(); r.next = 1; r.Produce(4096);
    CHECK(r.sink.Start() == EndpointStatus::Ready); r.Play(300);
    CHECK(r.Continuous() && r.device.heard.front() == 1 && r.Media() == static_cast<double>(r.device.heard.size()));
}
void Surround() {
    for (const unsigned c : {6u, 8u}) {
        Rig r; if (!r.Open(c)) return;
        AudioWriteSpan span{}; CHECK(r.sink.TryAcquire(1024, span) == EndpointStatus::Ready);
        for (unsigned i = 0; i < span.frames * c; ++i) reinterpret_cast<float*>(span.data)[i] = static_cast<float>(i % c);
        CHECK(r.sink.Commit(span.lease, span.frames) == EndpointStatus::Ready && r.sink.Start() == EndpointStatus::Ready);
        const float order[8]{0, 1, 4, 5, 2, 3, 6, 7}; // FL FR, then the rear pair, centre and LFE, the sides.
        for (unsigned i = 0; i < 1000 * c; ++i) CHECK(r.device.queue[i] == order[i % c]);
    }
}
void Refusals() {
    core::LinearMemoryArena arena; CHECK(arena.Initialize(4u * 1024 * 1024));
    FakeDevice device; LinuxAudioOptions o; o.pcm = &device; LinuxAudioSink sink;
    o.buffer_frames = 16384; CHECK(sink.Prepare(arena, o) == EndpointStatus::InvalidArgument); o.buffer_frames = 1920;
    o.format.channels = 9; CHECK(sink.Prepare(arena, o) == EndpointStatus::InvalidArgument); o.format.channels = 2;
    device.refuse = -EINVAL; CHECK(sink.Prepare(arena, o) == EndpointStatus::Failed && sink.LastError() == -EINVAL);
    device.refuse = 0; CHECK(sink.Prepare(arena, o) == EndpointStatus::Ready && sink.Prepare(arena, o) == EndpointStatus::InvalidArgument);
    sink.Close(); AudioWriteSpan span{};
    CHECK(!device.open && sink.TryAcquire(1, span) == EndpointStatus::Failed && sink.Start() == EndpointStatus::InvalidArgument);
}
int Real(const char* name, bool tone) {
    core::LinearMemoryArena arena; LinuxAudioSink sink; LinuxAudioOptions o; o.device = name;
    if (!arena.Initialize(4u * 1024 * 1024)) return 1;
    if (sink.Prepare(arena, o) != EndpointStatus::Ready) { std::printf("SKIP %s does not open (%s)\n", name, std::strerror(-sink.LastError())); return 77; }
    std::printf("%s: period %u, buffer %u frames\n", name, sink.PeriodFrames(), sink.EndpointFrames());
    static LinuxPcmDevice time; double worst = 0, off = 0; unsigned precise = 0, back = 0; std::uint64_t frame = 0;
    const auto play = [&](std::int64_t ticks) {
        const auto start = time.Now(); std::int64_t first_time = 0; double first = 0, previous = 0; std::uint32_t generation = 0;
        while (time.Now() - start < ticks) {
            AudioWriteSpan span{};
            if (sink.TryAcquire(1024, span) == EndpointStatus::Ready) {
                std::memset(span.data, 0, std::size_t{span.frames} * 8);
                auto* out = reinterpret_cast<float*>(span.data);
                for (std::uint32_t i = 0; tone && i < span.frames; ++i, ++frame) out[2 * i] = out[2 * i + 1] = 0.1f * static_cast<float>(std::sin(2 * 3.14159265358979323846 * static_cast<double>(frame % 48) / 48));
                CHECK(sink.Commit(span.lease, span.frames) == EndpointStatus::Ready);
            }
            sink.Wait(20); (void)sink.Pump();
            AudioClockSample s{}; CHECK(sink.Clock(s) == EndpointStatus::Ready);
            if (!s.precise || time.Now() - start < 5000000) continue; // Settled for half a second.
            const double at = static_cast<double>(s.position) / static_cast<double>(s.frequency);
            if (!first_time || generation != s.generation) { first_time = s.monotonic_time_100ns; first = previous = at; generation = s.generation; continue; }
            const double wall = static_cast<double>(s.monotonic_time_100ns - first_time) / 1e7;
            ++precise; back += at < previous; previous = at; worst = (std::max)(worst, std::abs(at - first - wall)); off = wall ? std::abs((at - first) / wall - 1) : 0;
        }
    };
    CHECK(sink.Start() == EndpointStatus::Ready); play(15000000);
    CHECK(sink.Stop() == EndpointStatus::Ready && sink.Start() == EndpointStatus::Ready); play(8000000);
    CHECK(sink.Reset() == EndpointStatus::Ready); // The next Start needs PCM: the loop's first turn brings it.
    CHECK(sink.Start() == EndpointStatus::Ready); play(8000000);
    std::printf("clock against CLOCK_MONOTONIC: %u samples, worst %.2f ms, rate off by %.2f %%; underruns %u, losses %u, gaps %u\n", precise, worst * 1000, off * 100,
                sink.Recovery().underruns, sink.Recovery().losses, sink.Gaps());
    // How steady the clock is belongs to the device (a virtual one drifts by tens of ms); the sink must only follow it.
    CHECK(precise > 20 && back == 0 && off < 0.15 && sink.Recovery().losses == 0 && sink.Recovery().underruns == 0);
    return failures ? 1 : 0;
}
}
int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--device") == 0) return Real(argv[2], argc > 3 && std::strcmp(argv[3], "tone") == 0);
    Steady(); Pause(); Underrun(); Gap(); Unplugged(); Seek(); Surround(); Refusals();
    std::printf("Linux audio sink: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
