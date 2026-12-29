#include "media/platform/posix/LinuxAudioSink.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>

namespace media::platform::posix {
namespace {
constexpr std::int64_t kRetryInterval = 2000000; // 200 ms between attempts to leave the null device.
}
EndpointStatus LinuxAudioSink::Prepare(core::LinearMemoryArena& arena, const LinuxAudioOptions& options) noexcept {
    const auto& f = options.format;
    const bool sample = f.encoding == AudioEncoding::Float32 ? f.bytes_per_sample == 4 : f.bytes_per_sample >= 2 && f.bytes_per_sample <= 4;
    if (ring_.Capacity() || arena.IsSealed() || !f.sample_rate || !f.channels || f.channels > 8 || !sample || !options.device ||
        std::strlen(options.device) >= sizeof(name_) || !options.period_frames || options.buffer_frames < 2 * options.period_frames ||
        options.buffer_frames > options.ring_frames / 2) return EndpointStatus::InvalidArgument;
    pcm_ = options.pcm ? options.pcm : &device_;
    std::memcpy(name_, options.device, std::strlen(options.device) + 1);
    format_ = f; stride_ = static_cast<std::uint32_t>(f.channels) * f.bytes_per_sample; capacity_ = options.ring_frames;
    wanted_period_ = options.period_frames; wanted_buffer_ = options.buffer_frames;
    error_ = Open();
    if (error_ < 0) return EndpointStatus::Failed;
    stage_ = static_cast<std::byte*>(arena.Allocate(static_cast<std::size_t>(capacity_) * stride_));
    if (!stage_ || !ring_.Initialize(arena, capacity_, stride_)) { Close(); error_ = -ENOMEM; return EndpointStatus::Failed; }
    ready_.store(true); return EndpointStatus::Ready;
}
int LinuxAudioSink::Open() noexcept {
    period_ = wanted_period_; buffer_ = wanted_buffer_;
    int result = pcm_->Open(name_, format_, period_, buffer_);
    if (result >= 0 && (!period_ || buffer_ < period_ || buffer_ > capacity_ / 2)) { pcm_->Close(); result = -EINVAL; }
    attached_ = result >= 0;
    return attached_ ? 0 : result;
}
void LinuxAudioSink::Rebase(std::uint64_t base) noexcept {
    base_ = base; heard_ = 0; ++generation_;
}
std::uint32_t LinuxAudioSink::Stage(std::uint32_t frames, bool silence) noexcept {
    std::uint32_t done = 0;
    while (done < frames) {
        const auto index = static_cast<std::uint32_t>(staged_ & (capacity_ - 1));
        const auto chunk = (std::min)(frames - done, capacity_ - index);
        auto* out = stage_ + static_cast<std::size_t>(index) * stride_;
        auto got = chunk;
        if (silence) std::memset(out, 0, static_cast<std::size_t>(chunk) * stride_);
        else {
            got = ring_.ReadInto({out, static_cast<std::size_t>(chunk) * stride_});
            if (!got) break;
            if (gain_ && gain_controls_ && format_.encoding == AudioEncoding::Float32) {
                gain_->Apply(*gain_controls_); gain_->Process(reinterpret_cast<float*>(out), got); // Volume and mute, ramped.
            }
            if (format_.channels == 6 || format_.channels == 8) { // FC LFE BL BR -> BL BR FC LFE.
                const std::size_t pair = 2u * format_.bytes_per_sample;
                for (std::uint32_t i = 0; i < got; ++i) {
                    auto* p = out + static_cast<std::size_t>(i) * stride_ + pair;
                    std::byte held[8]; std::memcpy(held, p, pair); std::memcpy(p, p + pair, pair); std::memcpy(p + pair, held, pair);
                }
            }
        }
        staged_ += got; done += got;
    }
    return done;
}
int LinuxAudioSink::Fill(bool whole_period) noexcept {
    long delay = 0;
    const long room = pcm_->Avail(delay);
    if (room < 0) return static_cast<int>(room);
    const auto avail = static_cast<std::uint32_t>((std::min)(room, static_cast<long>(buffer_)));
    if (avail < (whole_period ? (std::min)(period_, buffer_ / 2) : 1u)) return 0;
    const auto waiting = static_cast<std::uint32_t>(staged_ - written_); // Left by a short write, or taken back by a pause.
    const std::uint32_t space = avail > waiting ? avail - waiting : 0, queued = buffer_ - avail + waiting;
    const auto copied = Stage(space, false);
    // Short of PCM: silence only as far as keeps half the buffer queued; the rest of the space waits for the producer.
    const auto keep = buffer_ / 2;
    if (copied < space && queued + copied < keep) {
        const auto silence = Stage((std::min)(keep - queued - copied, space - copied), true);
        silence_ += silence; silence_end_ = staged_;
        if (!in_gap_) { in_gap_ = true; ++gaps_; ++generation_; }
    } else if (in_gap_ && copied) { in_gap_ = false; ++generation_; }
    bool wrote = false;
    while (written_ != staged_) {
        const auto index = static_cast<std::uint32_t>(written_ & (capacity_ - 1));
        const auto chunk = static_cast<std::uint32_t>((std::min)(staged_ - written_, static_cast<std::uint64_t>(capacity_ - index)));
        const long n = pcm_->Write(stage_ + static_cast<std::size_t>(index) * stride_, chunk);
        if (n == -EAGAIN || n == 0) break;
        if (n < 0) return static_cast<int>(n);
        written_ += static_cast<std::uint64_t>(n); wrote = true;
    }
    return wrote ? 1 : 0;
}
int LinuxAudioSink::Run() noexcept {
    const int filled = Fill(false);
    return filled < 0 ? filled : pcm_->Start();
}
void LinuxAudioSink::Fault(int error) noexcept {
    if (error != -EPIPE && error != -ESTRPIPE) { Lose(error); return; }
    // The device played all it had and stopped. The stream goes on where it was: the time without sound is not in it.
    ++recovery_.underruns;
    int result = pcm_->Drop();
    Rebase(written_);
    if (result >= 0) result = Run();
    if (result < 0) Lose(result);
}
void LinuxAudioSink::Lose(int error) noexcept {
    pcm_->Close(); attached_ = false;
    ++recovery_.losses; recovery_.last_loss = error;
    // What the device still held is behind the stream: skipped, not replayed.
    written_ = staged_; Rebase(staged_); in_gap_ = false; null_played_ = 0;
    null_start_ = pcm_->Now(); retry_at_ = null_start_ + kRetryInterval;
}
std::uint64_t LinuxAudioSink::NullPosition(std::int64_t now) const noexcept {
    const auto elapsed = running_ && now > null_start_ ? static_cast<std::uint64_t>(now - null_start_) : 0;
    return null_played_ + elapsed / 10000000 * format_.sample_rate + elapsed % 10000000 * format_.sample_rate / 10000000;
}
void LinuxAudioSink::NullFill(std::int64_t now) noexcept {
    const auto played = base_ + NullPosition(now);
    if (played <= staged_) return;
    const auto frames = static_cast<std::uint32_t>((std::min)(played - staged_, std::uint64_t{UINT32_MAX}));
    const auto consumed = ring_.Skip(frames);
    staged_ += frames; written_ = staged_;
    if (consumed < frames) {
        silence_ += frames - consumed; silence_end_ = staged_;
        if (!in_gap_) { in_gap_ = true; ++gaps_; ++generation_; }
    } else if (in_gap_) { in_gap_ = false; ++generation_; }
}
void LinuxAudioSink::Reattach(std::int64_t now) noexcept {
    recovery_.last_open = Open();
    if (!attached_) { retry_at_ = now + kRetryInterval; return; }
    ++recovery_.migrations;
    NullFill(pcm_->Now()); // The null device played while the real one was opening.
    in_gap_ = false; null_played_ = 0; Rebase(staged_);
    if (running_) if (const int result = Run(); result < 0) Lose(result);
}
EndpointStatus LinuxAudioSink::TryAcquire(std::uint32_t frames, AudioWriteSpan& span) noexcept {
    if (!ready_.load()) { span = {}; return EndpointStatus::Failed; }
    return ring_.TryAcquire(frames, span);
}
EndpointStatus LinuxAudioSink::Start() noexcept {
    if (!ready_.load() || running_) return EndpointStatus::InvalidArgument;
    const auto now = pcm_->Now();
    if (!attached_ && now >= retry_at_) Reattach(now);
    running_ = true;
    if (!attached_) { null_start_ = pcm_->Now(); return EndpointStatus::Ready; }
    if (const int result = Run(); result < 0) Fault(result);
    return EndpointStatus::Ready;
}
EndpointStatus LinuxAudioSink::Pump() noexcept {
    if (!running_) return EndpointStatus::InvalidArgument;
    const auto now = pcm_->Now();
    if (!attached_ && now >= retry_at_) Reattach(now);
    if (!attached_) { NullFill(now); return EndpointStatus::Ready; }
    const int filled = Fill(true);
    if (filled < 0) Fault(filled);
    return filled ? EndpointStatus::Ready : EndpointStatus::WouldBlock;
}
void LinuxAudioSink::Wait(int timeout_ms) noexcept {
    if (running_ && attached_) (void)pcm_->Wait(timeout_ms); // An error is seen, and handled, by the next Pump.
}
EndpointStatus LinuxAudioSink::Clock(AudioClockSample& sample) noexcept {
    sample = {};
    if (!running_) return EndpointStatus::InvalidArgument;
    if (attached_) {
        long delay = 0;
        const auto before = pcm_->Now();
        const long room = pcm_->Avail(delay);
        const auto after = pcm_->Now();
        if (room >= 0) {
            const auto given = written_ - base_, unheard = static_cast<std::uint64_t>((std::max)(delay, 0l));
            const auto position = given > unheard ? given - unheard : 0;
            // A sound server's estimate may step back a little: never reported as time going back.
            const bool forward = position >= heard_ && position;
            heard_ = (std::max)(heard_, position);
            sample = {heard_, format_.sample_rate, before + (after - before) / 2,
                      forward && !in_gap_ && (!silence_end_ || base_ + heard_ > silence_end_), generation_};
            return EndpointStatus::Ready;
        }
        Fault(static_cast<int>(room));
        if (attached_) { sample = {0, format_.sample_rate, after, false, generation_}; return EndpointStatus::Ready; }
    }
    const auto now = pcm_->Now(); const auto position = NullPosition(now);
    sample = {position, format_.sample_rate, now, !in_gap_ && (!silence_end_ || base_ + position > silence_end_), generation_};
    return EndpointStatus::Ready;
}
EndpointStatus LinuxAudioSink::Stop() noexcept {
    if (!ready_.load()) return EndpointStatus::InvalidArgument;
    if (!running_) return EndpointStatus::Ready;
    if (!attached_) { null_played_ = NullPosition(pcm_->Now()); running_ = false; ++generation_; return EndpointStatus::Ready; }
    running_ = false;
    long delay = 0;
    const long room = pcm_->Avail(delay);
    const int dropped = room < 0 && room != -EPIPE && room != -ESTRPIPE ? static_cast<int>(room) : pcm_->Drop();
    if (dropped < 0) { Lose(dropped); return EndpointStatus::Ready; }
    // Take back what was not heard, as far as it is still kept.
    const auto kept = written_ - (staged_ > capacity_ ? (std::min)(staged_ - capacity_, written_) : 0);
    written_ -= (std::min)({room < 0 ? 0 : static_cast<std::uint64_t>((std::max)(delay, 0l)), written_ - base_, kept});
    Rebase(written_);
    return EndpointStatus::Ready;
}
EndpointStatus LinuxAudioSink::Reset() noexcept {
    if (!ready_.load()) return EndpointStatus::InvalidArgument;
    if (const auto stopped = Stop(); stopped != EndpointStatus::Ready) return stopped;
    (void)ring_.Discard();
    staged_ = written_ = silence_ = silence_end_ = null_played_ = 0; in_gap_ = false; Rebase(0);
    return EndpointStatus::Ready;
}
void LinuxAudioSink::Close() noexcept {
    ready_.store(false); running_ = false;
    if (attached_) { pcm_->Close(); attached_ = false; }
}
}
