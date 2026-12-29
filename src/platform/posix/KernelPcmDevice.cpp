// The kernel's PCM interface (/dev/snd/pcmC<card>D<device>p), spoken directly.
#include "media/platform/posix/LinuxAudioSink.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

namespace media::platform::posix {
std::int64_t MonotonicNow() noexcept {
    timespec t{}; (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 10000000 + t.tv_nsec / 100;
}
namespace {
int Control(int fd, unsigned long request, void* argument = nullptr) noexcept {
    int n; do n = ioctl(fd, request, argument); while (n < 0 && errno == EINTR);
    return n < 0 ? -errno : 0;
}
snd_interval& Interval(snd_pcm_hw_params& p, int which) noexcept { return p.intervals[which - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]; }
void Mask(snd_pcm_hw_params& p, int which, int bit) noexcept {
    auto& m = p.masks[which - SNDRV_PCM_HW_PARAM_FIRST_MASK]; std::memset(&m, 0, sizeof(m)); m.bits[bit >> 5] = 1u << (bit & 31);
}
void Exactly(snd_pcm_hw_params& p, int which, unsigned value) noexcept { auto& i = Interval(p, which); i = {}; i.min = i.max = value; i.integer = 1; }
snd_pcm_hw_params Wanted(int format, unsigned channels, unsigned rate) noexcept {
    snd_pcm_hw_params p{};
    for (auto& m : p.masks) std::memset(&m, 0xff, sizeof(m));
    for (auto& i : p.intervals) i.max = UINT_MAX;
    p.rmask = ~0u; p.info = ~0u;
    Mask(p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED); Mask(p, SNDRV_PCM_HW_PARAM_FORMAT, format);
    Mask(p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    Exactly(p, SNDRV_PCM_HW_PARAM_CHANNELS, channels); Exactly(p, SNDRV_PCM_HW_PARAM_RATE, rate);
    return p;
}
// One sample as a number in -1..1, and back.
double Load(const std::byte* p, const AudioFormat& f) noexcept {
    if (f.encoding == AudioEncoding::Float32) { float v; std::memcpy(&v, p, 4); return static_cast<double>(v); }
    std::uint32_t v = 0; std::memcpy(reinterpret_cast<std::byte*>(&v) + 4 - f.bytes_per_sample, p, f.bytes_per_sample); // Little-endian.
    return static_cast<double>(static_cast<std::int32_t>(v)) / 2147483648.0;
}
// To 16 bits with triangular dither: the rounding is noise, not distortion. Digital silence stays silent.
void Store(std::byte* p, const AudioFormat& f, double v, std::uint32_t& noise) noexcept {
    if (f.encoding == AudioEncoding::Float32) { const auto x = static_cast<float>(v); std::memcpy(p, &x, 4); return; }
    if (f.bytes_per_sample == 2) {
        if (v != 0) {
            const auto next = [&]() noexcept { noise = noise * 1664525u + 1013904223u; return static_cast<double>(noise >> 8) / 16777216.0; };
            const double first = next(); v += (first - next()) / 32768.0;
        }
        const auto x = static_cast<std::int16_t>(std::lrint(std::clamp(v * 32768.0, -32768.0, 32767.0))); std::memcpy(p, &x, 2); return;
    }
    const auto x = static_cast<std::int32_t>(std::llrint(std::clamp(v * 2147483648.0, -2147483648.0, 2147483647.0))); std::memcpy(p, &x, 4);
}
}
int KernelPcmDevice::Open(const char* name, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept {
    if (fd_ >= 0) return -EBUSY;
    unsigned card = 0, device = 0; char path[48];
    if (std::sscanf(name, "hw:%u,%u", &card, &device) != 2) return -EINVAL;
    (void)std::snprintf(path, sizeof(path), "/dev/snd/pcmC%uD%up", card, device);
    fd_ = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) return -errno;
    const AudioFormat choices[]{format, {format.sample_rate, format.channels, 4, AudioEncoding::SignedPcm}, {format.sample_rate, format.channels, 2, AudioEncoding::SignedPcm}};
    int result = -EINVAL;
    snd_pcm_hw_params p{};
    for (const unsigned channels : {static_cast<unsigned>(format.channels), 2u}) {
        if (channels != format.channels && format.channels != 1) break;
        for (const auto& c : choices) {
            const int code = c.encoding == AudioEncoding::Float32 ? SNDRV_PCM_FORMAT_FLOAT_LE : c.bytes_per_sample == 2 ? SNDRV_PCM_FORMAT_S16_LE :
                             c.bytes_per_sample == 3 ? SNDRV_PCM_FORMAT_S24_3LE : SNDRV_PCM_FORMAT_S32_LE;
            p = Wanted(code, channels, format.sample_rate);
            Interval(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE).min = period; // The least the card can at or above it.
            Exactly(p, SNDRV_PCM_HW_PARAM_PERIODS, (std::max)(buffer / period, 2u));
            result = Control(fd_, SNDRV_PCM_IOCTL_HW_PARAMS, &p);
            if (result < 0) { p = Wanted(code, channels, format.sample_rate); Interval(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE).max = 2 * buffer; result = Control(fd_, SNDRV_PCM_IOCTL_HW_PARAMS, &p); }
            if (result >= 0) { from_ = format; to_ = c; to_.channels = static_cast<std::uint16_t>(channels); break; }
        }
        if (result >= 0) break;
    }
    if (result >= 0) {
        period = Interval(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE).min; buffer = Interval(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE).min; period_ = period;
        snd_pcm_sw_params s{};
        s.tstamp_mode = SNDRV_PCM_TSTAMP_NONE; s.period_step = 1; s.avail_min = period; s.stop_threshold = buffer;
        s.boundary = buffer; while (s.boundary && s.boundary * 2 <= static_cast<unsigned long>(LONG_MAX) - buffer) s.boundary *= 2;
        s.start_threshold = s.boundary; // Only Start starts it.
        result = buffer && period ? Control(fd_, SNDRV_PCM_IOCTL_SW_PARAMS, &s) : -EINVAL;
        if (result >= 0) result = Control(fd_, SNDRV_PCM_IOCTL_PREPARE);
    }
    if (result < 0) Close();
    return result;
}
long KernelPcmDevice::Avail(long& delay) noexcept {
    delay = 0;
    if (fd_ < 0) return -ENODEV;
    snd_pcm_status s{};
    if (const int e = Control(fd_, SNDRV_PCM_IOCTL_STATUS, &s); e < 0) return e;
    if (s.state == SNDRV_PCM_STATE_XRUN) return -EPIPE;
    if (s.state == SNDRV_PCM_STATE_SUSPENDED) return -ESTRPIPE;
    if (s.state == SNDRV_PCM_STATE_DISCONNECTED || s.state == SNDRV_PCM_STATE_OPEN) return -ENODEV;
    delay = s.delay; return static_cast<long>(s.avail);
}
long KernelPcmDevice::Write(const std::byte* data, std::uint32_t frames) noexcept {
    if (fd_ < 0) return -ENODEV;
    const auto in = static_cast<std::size_t>(from_.channels) * from_.bytes_per_sample, out = static_cast<std::size_t>(to_.channels) * to_.bytes_per_sample;
    snd_xferi x{0, const_cast<std::byte*>(data), frames};
    if (from_.encoding != to_.encoding || from_.bytes_per_sample != to_.bytes_per_sample || from_.channels != to_.channels) {
        x.frames = (std::min)(static_cast<std::size_t>(frames), sizeof(converted_) / out); x.buf = converted_;
        for (std::size_t i = 0; i < x.frames; ++i) for (std::size_t c = 0; c < to_.channels; ++c)
            Store(converted_ + i * out + c * to_.bytes_per_sample, to_, Load(data + i * in + (from_.channels == 1 ? 0 : c) * from_.bytes_per_sample, from_), noise_);
    }
    if (const int e = Control(fd_, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x); e < 0) return e;
    return x.result;
}
int KernelPcmDevice::Start() noexcept { return fd_ < 0 ? -ENODEV : Control(fd_, SNDRV_PCM_IOCTL_START); }
int KernelPcmDevice::Drop() noexcept {
    if (fd_ < 0) return -ENODEV;
    (void)Control(fd_, SNDRV_PCM_IOCTL_DROP); // Refused in some states (suspended); PREPARE says whether the card is usable.
    return Control(fd_, SNDRV_PCM_IOCTL_PREPARE);
}
int KernelPcmDevice::Wait(int timeout_ms) noexcept {
    if (fd_ < 0) return -ENODEV;
    pollfd p{fd_, POLLOUT, 0}; const int n = poll(&p, 1, timeout_ms);
    return n < 0 ? (errno == EINTR ? 0 : -errno) : n;
}
void KernelPcmDevice::Close() noexcept { if (fd_ >= 0) { (void)close(fd_); fd_ = -1; } }

int LinuxPcmDevice::Open(const char* name, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept {
    const bool any = std::strcmp(name, "default") == 0;
    int result = -EINVAL;
    if (any || std::strcmp(name, "server") == 0) {
        device_ = &server_; result = server_.Open(name, format, period, buffer);
        if (result >= 0 || !any) return result;
    }
    device_ = &card_;
    if (!any) return card_.Open(name, format, period, buffer);
    for (unsigned card = 0; card < 8; ++card) for (unsigned device = 0; device < 12; ++device) {
        char hw[32]; (void)std::snprintf(hw, sizeof(hw), "hw:%u,%u", card, device);
        auto p = period, b = buffer; const int e = card_.Open(hw, format, p, b);
        if (e >= 0) { period = p; buffer = b; return e; }
        if (e != -ENOENT) result = e; // More telling than "no such card".
    }
    return result;
}
}
