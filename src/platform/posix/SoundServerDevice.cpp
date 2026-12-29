// The sound server's native protocol: packets of a 20-byte header (length, channel, offset, flags; big-endian) and a payload, which is a
// command (channel -1: tagged values) or PCM for a stream.
#include "media/platform/posix/LinuxAudioSink.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace media::platform::posix {
namespace {
constexpr std::uint32_t kControl = UINT32_MAX, kVersion = 13;
constexpr std::size_t kHeader = 20;
constexpr int kAnswerMs = 2000;
constexpr std::int64_t kTimingInterval = 100000; // 10 ms.
enum Command : std::uint32_t { Error = 0, Reply = 2, CreatePlayback = 3, Auth = 8, SetClientName = 9, GetPlaybackLatency = 14, CorkPlayback = 41,
                               FlushPlayback = 42, Request = 61, Underflow = 63, PlaybackKilled = 64 };
void Put32(std::uint8_t* p, std::uint32_t v) noexcept { for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (24 - 8 * i)); }
std::uint32_t Get32(const std::uint8_t* p) noexcept { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; }
}
class SoundServerDevice::Message {
public:
    Message(std::uint32_t command, std::uint32_t tag) noexcept : tag_(tag) { U32(command); U32(tag); }
    void U32(std::uint32_t v) noexcept { Byte('L'); Raw32(v); }
    void Bool(bool v) noexcept { Byte(v ? '1' : '0'); }
    void Null() noexcept { Byte('N'); }
    void Text(const char* s) noexcept { Byte('t'); Bytes(s, std::strlen(s) + 1); }
    void Blob(const void* data, std::uint32_t bytes) noexcept { Byte('x'); Raw32(bytes); Bytes(data, bytes); }
    void Time(std::uint32_t seconds, std::uint32_t micros) noexcept { Byte('T'); Raw32(seconds); Raw32(micros); }
    void Property(const char* key, const char* value) noexcept { const auto n = static_cast<std::uint32_t>(std::strlen(value) + 1); Text(key); U32(n); Blob(value, n); }
    void Byte(int v) noexcept { if (bytes_ < sizeof(data_)) data_[bytes_++] = static_cast<std::uint8_t>(v); }
    void Raw32(std::uint32_t v) noexcept { std::uint8_t b[4]; Put32(b, v); Bytes(b, 4); }
    [[nodiscard]] std::uint32_t Tag() const noexcept { return tag_; }
    [[nodiscard]] const std::uint8_t* Data() const noexcept { return data_; }
    [[nodiscard]] std::size_t Size() const noexcept { return bytes_; }
private:
    void Bytes(const void* p, std::size_t n) noexcept { if (n <= sizeof(data_) - bytes_) { std::memcpy(data_ + bytes_, p, n); bytes_ += n; } }
    std::uint32_t tag_; std::size_t bytes_ = 0; std::uint8_t data_[1024]{};
};
// Every read is checked: a value of another type or past the end makes the whole message bad.
class SoundServerDevice::Reader {
public:
    Reader(const std::uint8_t* p, std::size_t n) noexcept : p_(p), left_(n) {}
    [[nodiscard]] std::uint32_t U32() noexcept { return Tag('L') ? Raw32() : 0; }
    [[nodiscard]] std::uint64_t U64(char tag) noexcept { if (!Tag(tag)) return 0; const auto high = Raw32(); return std::uint64_t{high} << 32 | Raw32(); }
    [[nodiscard]] bool Bool() noexcept { const bool one = left_ && *p_ == '1'; return Tag(one ? '1' : '0') && one; }
    void Time() noexcept { if (Tag('T')) { (void)Raw32(); (void)Raw32(); } }
    [[nodiscard]] bool Good() const noexcept { return good_; }
private:
    bool Tag(char tag) noexcept { if (!good_ || !left_ || *p_ != static_cast<std::uint8_t>(tag)) return good_ = false; ++p_; --left_; return true; }
    std::uint32_t Raw32() noexcept { if (!good_ || left_ < 4) { good_ = false; return 0; } const auto v = Get32(p_); p_ += 4; left_ -= 4; return v; }
    const std::uint8_t* p_; std::size_t left_; bool good_ = true;
};
int SoundServerDevice::Connect() noexcept {
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    const auto path = [&](const char* folder, const char* name) noexcept {
        const int n = std::snprintf(address.sun_path, sizeof(address.sun_path), "%s%s", folder, name);
        return n > 0 && static_cast<std::size_t>(n) < sizeof(address.sun_path);
    };
    bool named = false;
    if (const char* server = std::getenv("PULSE_SERVER"); server && *server) {
        if (std::strncmp(server, "unix:", 5) == 0) server += 5;
        if (*server != '/') return -EPROTONOSUPPORT; // A server on the network.
        named = path(server, "");
    } else if (const char* runtime = std::getenv("PULSE_RUNTIME_PATH"); runtime && *runtime) named = path(runtime, "/native");
    else if (const char* user = std::getenv("XDG_RUNTIME_DIR"); user && *user) named = path(user, "/pulse/native");
    else { char folder[48]; (void)std::snprintf(folder, sizeof(folder), "/run/user/%u", static_cast<unsigned>(getuid())); named = path(folder, "/pulse/native"); }
    if (!named) return -ENAMETOOLONG;
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd_ < 0) return -errno;
    return connect(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 ? 0 : -errno;
}
int SoundServerDevice::Open(const char*, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept {
    if (fd_ >= 0) return -EBUSY;
    in_bytes_ = out_bytes_ = out_done_ = 0; error_ = 0; tag_ = awaited_ = timing_tag_ = 0; stream_ = UINT32_MAX;
    credit_ = sent_ = 0; running_ = dry_ = timed_ = moving_ = false;
    rate_ = format.sample_rate; frame_bytes_ = static_cast<std::uint32_t>(format.channels) * format.bytes_per_sample;
    period_ = period; buffer_ = buffer;
    const auto run = [&]() noexcept -> int {
        if (const int e = Connect(); e < 0) return e;
        // A server of the same user takes the socket's credentials; the cookie, where there is one, serves the others.
        std::uint8_t cookie[256]{}; char name[512]{};
        const char* home = std::getenv("HOME"); const char* config = std::getenv("XDG_CONFIG_HOME");
        const int n = config && *config ? std::snprintf(name, sizeof(name), "%s/pulse/cookie", config) : home ? std::snprintf(name, sizeof(name), "%s/.config/pulse/cookie", home) : 0;
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(name)) if (const int file = open(name, O_RDONLY | O_CLOEXEC); file >= 0) {
            if (read(file, cookie, sizeof(cookie)) != static_cast<ssize_t>(sizeof(cookie))) std::memset(cookie, 0, sizeof(cookie));
            (void)close(file);
        }
        Message auth(Auth, ++tag_); auth.U32(kVersion); auth.Blob(cookie, sizeof(cookie));
        if (const int e = Call(auth); e < 0) return e;
        Reader version(answer_, answer_bytes_);
        if ((version.U32() & 0xffff) < kVersion || !version.Good()) return -EPROTONOSUPPORT;
        Message client(SetClientName, ++tag_); client.Byte('P'); client.Property("application.name", "AVION"); client.Null();
        if (const int e = Call(client); e < 0) return e;
        const auto target = buffer_ * frame_bytes_;
        Message make(CreatePlayback, ++tag_);
        make.Byte('a'); make.Byte(format.encoding == AudioEncoding::Float32 ? 5 : format.bytes_per_sample == 2 ? 3 : format.bytes_per_sample == 3 ? 9 : 7);
        make.Byte(format.channels); make.Raw32(rate_);
        make.Byte('m'); make.Byte(format.channels);
        constexpr std::uint8_t places[8]{1, 2, 5, 6, 3, 7, 10, 11}; // FL FR RL RR FC LFE SL SR.
        for (unsigned c = 0; c < format.channels; ++c) make.Byte(format.channels == 1 ? 0 : format.channels == 3 && c == 2 ? 3 : format.channels == 5 && c == 4 ? 3 : places[c]);
        make.U32(UINT32_MAX); make.Null();                  // The user's default output.
        make.U32(4 * target); make.Bool(true);              // At most; starts paused.
        make.U32(target); make.U32(0); make.U32(period_ * frame_bytes_); make.U32(0);
        make.Byte('v'); make.Byte(format.channels); for (unsigned c = 0; c < format.channels; ++c) make.Raw32(0x10000);
        for (int i = 0; i < 7; ++i) make.Bool(false);       // Remapped, mixed, converted and moved as the server sees fit.
        make.Bool(false); make.Bool(true);                  // Not muted; `target` is the whole latency wanted.
        make.Byte('P'); make.Property("media.name", "AVION"); make.Property("media.role", "video"); make.Null();
        if (const int e = Call(make); e < 0) return e;
        Reader made(answer_, answer_bytes_);
        stream_ = made.U32(); (void)made.U32(); credit_ += made.U32();
        (void)made.U32(); const auto length = made.U32(); (void)made.U32(); const auto least = made.U32();
        if (!made.Good() || length < frame_bytes_) return -EPROTO;
        buffer_ = length / frame_bytes_; period_ = std::clamp(least / frame_bytes_, 1u, buffer_);
        return 0;
    };
    const int result = run();
    if (result < 0) { Close(); return result; }
    period = period_; buffer = buffer_; return 0;
}
int SoundServerDevice::Poll(bool write, int timeout_ms) noexcept {
    pollfd p{fd_, static_cast<short>(POLLIN | (write ? POLLOUT : 0)), 0};
    const int n = poll(&p, 1, timeout_ms);
    return n < 0 ? (errno == EINTR ? 0 : -errno) : n;
}
int SoundServerDevice::Flush() noexcept {
    while (out_done_ < out_bytes_) {
        const auto n = send(fd_, out_ + out_done_, out_bytes_ - out_done_, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; return errno == EAGAIN ? 0 : error_ = -ENODEV; }
        out_done_ += static_cast<std::size_t>(n);
    }
    out_done_ = out_bytes_ = 0; return 0;
}
int SoundServerDevice::Send(const void* data, std::size_t bytes, std::uint32_t channel) noexcept {
    if (kOut - out_bytes_ < kHeader + bytes && out_done_) {
        std::memmove(out_, out_ + out_done_, out_bytes_ - out_done_); out_bytes_ -= out_done_; out_done_ = 0;
    }
    if (kOut - out_bytes_ < kHeader + bytes) return -EAGAIN;
    auto* p = out_ + out_bytes_; std::memset(p, 0, kHeader);
    Put32(p, static_cast<std::uint32_t>(bytes)); Put32(p + 4, channel);
    std::memcpy(p + kHeader, data, bytes); out_bytes_ += kHeader + bytes;
    return Flush();
}
int SoundServerDevice::Receive() noexcept {
    if (fd_ < 0) return -ENODEV;
    if (error_) return error_;
    if (const int e = Flush(); e < 0) return e;
    for (;;) {
        const auto n = recv(fd_, in_ + in_bytes_, kIn - in_bytes_, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return 0;
        if (n <= 0) return error_ = -ENODEV; // The server went away.
        in_bytes_ += static_cast<std::size_t>(n);
        std::size_t at = 0;
        while (in_bytes_ - at >= kHeader) {
            const std::size_t length = Get32(in_ + at);
            if (length > kIn - kHeader) return error_ = -EPROTO;
            if (in_bytes_ - at < kHeader + length) break;
            if (Get32(in_ + at + 4) == kControl) if (const int e = Handle(in_ + at + kHeader, length); e < 0) return error_ = e;
            at += kHeader + length;
        }
        std::memmove(in_, in_ + at, in_bytes_ - at); in_bytes_ -= at;
    }
}
int SoundServerDevice::Handle(const std::uint8_t* data, std::size_t bytes) noexcept {
    Reader r(data, bytes);
    const auto command = r.U32(), tag = r.U32();
    if (!r.Good()) return -EPROTO;
    constexpr std::size_t head = 10; // The two values just read.
    if (command == Request) {
        const auto stream = r.U32(), wanted = r.U32();
        if (!r.Good()) return -EPROTO;
        if (stream == stream_) credit_ += wanted;
    } else if (command == Underflow) { if (r.U32() == stream_ && running_) dry_ = true; }
    else if (command == PlaybackKilled) { if (r.U32() == stream_) return -ENODEV; }
    else if ((command == Reply || command == Error) && timing_tag_ && tag == timing_tag_) {
        timing_tag_ = 0;
        const auto device = r.U64('U'); (void)r.U64('U'); moving_ = r.Bool(); r.Time(); r.Time();
        const auto written = static_cast<std::int64_t>(r.U64('r')), taken = static_cast<std::int64_t>(r.U64('r'));
        if (command == Error || !r.Good()) return 0; // Not yet; asked again.
        const auto now = MonotonicNow();
        const auto at = timing_at_ + (now - timing_at_) / 2;
        const double heard = static_cast<double>(timing_sent_) - static_cast<double>(written - taken) / frame_bytes_ - static_cast<double>(device) * rate_ / 1e6;
        // Servers move a stream on a block at a time (5 to 20 ms), so an answer is up to a block late and never early: the clock goes up
        // to an answer quickly and down slowly, which follows the latest true ones. A far one is believed when it lasts (the output
        // itself now takes longer, or the stream moved to another).
        const double model = heard_ + static_cast<double>(at - heard_at_) * rate_ / 1e7, error = heard - model;
        if (!timed_ || !moving_) { heard_ = heard; far_ = 0; }
        else if (std::abs(error) > 0.05 * rate_ && ++far_ < 8) heard_ = model;
        else if (std::abs(error) > 0.05 * rate_) { heard_ = heard; far_ = 0; }
        else { heard_ = model + error * (error > 0 ? 0.5 : 0.01); far_ = 0; }
        heard_at_ = at; timed_ = moving_;
    } else if ((command == Reply || command == Error) && tag == awaited_) {
        if (command == Error) { answered_ = true; answer_bytes_ = 0; return r.U32() == 1 ? -EACCES : -EPROTO; }
        answer_bytes_ = (std::min)(bytes - head, sizeof(answer_)); std::memcpy(answer_, data + head, answer_bytes_); answered_ = true;
    }
    return 0;
}
int SoundServerDevice::Call(Message& message) noexcept {
    awaited_ = message.Tag(); answered_ = false;
    if (const int e = Send(message.Data(), message.Size(), kControl); e < 0) return e;
    const auto until = MonotonicNow() + std::int64_t{kAnswerMs} * 10000;
    for (;;) {
        if (const int e = Receive(); e < 0) return e;
        if (answered_) return 0;
        const auto left = (until - MonotonicNow()) / 10000;
        if (left <= 0) return error_ = -ETIMEDOUT;
        if (const int e = Poll(out_bytes_ != 0, static_cast<int>(left)); e < 0) return e;
    }
}
int SoundServerDevice::AskTiming(std::int64_t now) noexcept {
    if (timing_tag_ || (timed_ && now - timing_at_ < kTimingInterval)) return 0;
    Message ask(GetPlaybackLatency, ++tag_); ask.U32(stream_); ask.Time(0, 0);
    if (const int e = Send(ask.Data(), ask.Size(), kControl); e < 0) return e == -EAGAIN ? 0 : e;
    timing_tag_ = ask.Tag(); timing_at_ = now; timing_sent_ = sent_; return 0;
}
long SoundServerDevice::Avail(long& delay) noexcept {
    delay = 0;
    if (const int e = Receive(); e < 0) return e;
    if (dry_) return -EPIPE;
    const auto now = MonotonicNow();
    if (running_) {
        if (const int e = AskTiming(now); e < 0) return e;
        // Between two answers the stream is heard at its rate; never past what was sent.
        const double heard = timed_ ? heard_ + (moving_ ? static_cast<double>(now - heard_at_) * rate_ / 1e7 : 0) : 0;
        delay = static_cast<long>(static_cast<double>(sent_) - (std::min)(heard, static_cast<double>(sent_)));
    }
    return static_cast<long>(std::clamp<std::int64_t>(credit_ / frame_bytes_, 0, buffer_));
}
long SoundServerDevice::Write(const std::byte* data, std::uint32_t frames) noexcept {
    if (fd_ < 0) return -ENODEV;
    if (error_) return error_;
    if (dry_) return -EPIPE;
    const auto room = std::clamp<std::int64_t>(credit_ / frame_bytes_, 0, 32768 / frame_bytes_);
    const auto n = static_cast<std::uint32_t>((std::min)(static_cast<std::int64_t>(frames), room));
    if (!n) return -EAGAIN;
    if (const int e = Send(data, static_cast<std::size_t>(n) * frame_bytes_, stream_); e < 0) return e;
    sent_ += n; credit_ -= static_cast<std::int64_t>(n) * frame_bytes_; return n;
}
int SoundServerDevice::Cork(bool on) noexcept {
    Message cork(CorkPlayback, ++tag_); cork.U32(stream_); cork.Bool(on); return Call(cork);
}
int SoundServerDevice::Start() noexcept {
    if (fd_ < 0) return -ENODEV;
    running_ = true; dry_ = timed_ = false;
    return Cork(false);
}
int SoundServerDevice::Drop() noexcept {
    if (fd_ < 0) return -ENODEV;
    running_ = false;
    if (const int e = Cork(true); e < 0) return e;
    Message flush(FlushPlayback, ++tag_); flush.U32(stream_);
    if (const int e = Call(flush); e < 0) return e;
    sent_ = 0; dry_ = timed_ = moving_ = false; timing_tag_ = 0;
    // The server asks again for what it forgot.
    const auto until = MonotonicNow() + 1000000;
    while (credit_ < static_cast<std::int64_t>(buffer_ / 2) * frame_bytes_ && MonotonicNow() < until) {
        if (const int e = Poll(out_bytes_ != 0, 5); e < 0) return e;
        if (const int e = Receive(); e < 0) return e;
    }
    return 0;
}
int SoundServerDevice::Wait(int timeout_ms) noexcept {
    const auto until = MonotonicNow() + std::int64_t{timeout_ms} * 10000;
    for (;;) {
        if (const int e = Receive(); e < 0) return e;
        if (dry_ || credit_ >= static_cast<std::int64_t>(period_) * frame_bytes_) return 1;
        const auto left = (until - MonotonicNow() + 9999) / 10000;
        if (left <= 0) return 0;
        if (const int e = Poll(out_bytes_ != 0, static_cast<int>(left)); e < 0) return e;
    }
}
void SoundServerDevice::Close() noexcept { if (fd_ >= 0) { (void)close(fd_); fd_ = -1; } }
}
