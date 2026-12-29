#pragma once
// Audio output on Linux: the counterpart of Win32WasapiAudioSink. The engine speaks to the sound server (PipeWire, PulseAudio) over its
// socket, or to the kernel's sound devices, by itself: no audio library. docs/linux-audio.md.
#include "media/audio/DspProcessor.hpp"
#include "media/audio/PcmRingBuffer.hpp"
#include "media/platform/IAudioSink.hpp"
#include <atomic>

namespace media::platform::posix {
// What the sink asks of a playback device. Results below zero are -errno: -EPIPE an underrun, -ESTRPIPE a suspend, -EAGAIN no space;
// anything else means the device is gone. Never blocks except in Wait (and Open).
class PcmDevice {
public:
    virtual ~PcmDevice() = default;
    // Exactly this format, interleaved, channels in Linux's order (FL FR BL BR FC LFE SL SR). `period` and `buffer` (frames): wanted, then got.
    [[nodiscard]] virtual int Open(const char* name, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept = 0;
    // Free frames; `delay`: frames written that have not been heard yet (more than the buffer holds, behind a sound server).
    [[nodiscard]] virtual long Avail(long& delay) noexcept = 0;
    [[nodiscard]] virtual long Write(const std::byte* data, std::uint32_t frames) noexcept = 0;
    [[nodiscard]] virtual int Start() noexcept = 0;
    [[nodiscard]] virtual int Drop() noexcept = 0; // Stops at once, forgets what is queued, ready to be written again.
    [[nodiscard]] virtual int Wait(int timeout_ms) noexcept = 0; // 1: space for a period; 0: timeout.
    virtual void Close() noexcept = 0;
    [[nodiscard]] virtual std::int64_t Now() noexcept = 0; // CLOCK_MONOTONIC, 100 ns.
};
[[nodiscard]] std::int64_t MonotonicNow() noexcept; // CLOCK_MONOTONIC, 100 ns.
// PulseAudio's native protocol (version 13), which PipeWire speaks too, on the user's own socket. The server mixes, converts and follows
// the output the user chose.
class SoundServerDevice final : public PcmDevice {
public:
    ~SoundServerDevice() noexcept override { Close(); }
    [[nodiscard]] int Open(const char* name, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept override; // `name` unused.
    [[nodiscard]] long Avail(long& delay) noexcept override;
    [[nodiscard]] long Write(const std::byte* data, std::uint32_t frames) noexcept override;
    [[nodiscard]] int Start() noexcept override;
    [[nodiscard]] int Drop() noexcept override;
    [[nodiscard]] int Wait(int timeout_ms) noexcept override;
    void Close() noexcept override;
    [[nodiscard]] std::int64_t Now() noexcept override { return MonotonicNow(); }
private:
    class Message;
    class Reader;
    [[nodiscard]] int Connect() noexcept;
    [[nodiscard]] int Send(const void* data, std::size_t bytes, std::uint32_t channel) noexcept;
    [[nodiscard]] int Flush() noexcept;   // What the socket did not take yet.
    [[nodiscard]] int Receive() noexcept; // Every message that has arrived.
    [[nodiscard]] int Handle(const std::uint8_t* data, std::size_t bytes) noexcept;
    [[nodiscard]] int Call(Message& message) noexcept; // Sends a command and waits for its answer (kept in answer_).
    [[nodiscard]] int Poll(bool write, int timeout_ms) noexcept;
    [[nodiscard]] int AskTiming(std::int64_t now) noexcept;
    [[nodiscard]] int Cork(bool on) noexcept;
    static constexpr std::size_t kIn = 65536, kOut = 65536 + 4096;
    int fd_ = -1;
    std::uint32_t tag_ = 0, awaited_ = 0, timing_tag_ = 0, stream_ = 0, frame_bytes_ = 0, rate_ = 0, period_ = 0, buffer_ = 0;
    std::int64_t credit_ = 0;                  // Bytes the server asked for and has not got.
    std::int64_t sent_ = 0, timing_sent_ = 0;  // Frames since the last Drop; and when the timing was asked for.
    double heard_ = 0;                         // Frames heard at heard_at_.
    std::int64_t heard_at_ = 0, timing_at_ = 0;
    bool answered_ = false, running_ = false, dry_ = false, timed_ = false, moving_ = false;
    unsigned far_ = 0;                         // Answers far from the clock, in a row.
    int error_ = 0;
    std::size_t in_bytes_ = 0, out_bytes_ = 0, out_done_ = 0, answer_bytes_ = 0;
    std::uint8_t in_[kIn]{}, out_[kOut]{}, answer_[1024]{};
};
// A sound card through the kernel (/dev/snd), with no server: "hw:<card>,<device>". The card must take the rate; samples are converted
// to what it takes (float, 32 bits, or 16 bits with dither), and mono is given to both sides of a stereo card.
class KernelPcmDevice final : public PcmDevice {
public:
    ~KernelPcmDevice() noexcept override { Close(); }
    [[nodiscard]] int Open(const char* name, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept override;
    [[nodiscard]] long Avail(long& delay) noexcept override;
    [[nodiscard]] long Write(const std::byte* data, std::uint32_t frames) noexcept override;
    [[nodiscard]] int Start() noexcept override;
    [[nodiscard]] int Drop() noexcept override;
    [[nodiscard]] int Wait(int timeout_ms) noexcept override;
    void Close() noexcept override;
    [[nodiscard]] std::int64_t Now() noexcept override { return MonotonicNow(); }
private:
    int fd_ = -1;
    AudioFormat from_{}, to_{};
    std::uint32_t period_ = 0, noise_ = 1;
    alignas(8) std::byte converted_[16384]{};
};
// "default": the sound server, or without one the first sound card that opens. "server": only the server. "hw:C,D": that card.
class LinuxPcmDevice final : public PcmDevice {
public:
    [[nodiscard]] int Open(const char* name, const AudioFormat& format, std::uint32_t& period, std::uint32_t& buffer) noexcept override;
    [[nodiscard]] long Avail(long& delay) noexcept override { return device_->Avail(delay); }
    [[nodiscard]] long Write(const std::byte* data, std::uint32_t frames) noexcept override { return device_->Write(data, frames); }
    [[nodiscard]] int Start() noexcept override { return device_->Start(); }
    [[nodiscard]] int Drop() noexcept override { return device_->Drop(); }
    [[nodiscard]] int Wait(int timeout_ms) noexcept override { return device_->Wait(timeout_ms); }
    void Close() noexcept override { device_->Close(); }
    [[nodiscard]] std::int64_t Now() noexcept override { return MonotonicNow(); }
    [[nodiscard]] bool OnServer() const noexcept { return device_ == &server_; }
private:
    SoundServerDevice server_;
    KernelPcmDevice card_;
    PcmDevice* device_ = &server_;
};
struct LinuxAudioOptions {
    AudioFormat format{48000, 2, 4, AudioEncoding::Float32};
    std::uint32_t ring_frames = 16384;                   // A power of two; the device's buffer is at most half of it.
    std::uint32_t period_frames = 480, buffer_frames = 1920; // Wanted; the device chooses the nearest it can.
    const char* device = "default";
    PcmDevice* pcm = nullptr; // Null: the system's. A test's own device otherwise; outlives the sink.
};
struct LinuxAudioRecovery {
    unsigned underruns = 0;   // The device ran dry (or the machine slept): refilled and started again.
    unsigned losses = 0;      // The device went away.
    unsigned migrations = 0;  // Opened again after a loss.
    int last_loss = 0, last_open = 0; // -errno.
};
// The contract of Win32WasapiAudioSink. One owner calls everything but TryAcquire and Commit, which belong to one PCM producer. A lost
// device is not an error: a null device consumes PCM at the stream's rate, so playback and its clock go on silently, and the device is
// tried again every 200 ms. After Prepare this code allocates nothing on the heap.
// Channels are given in WAVE order (FL FR FC LFE BL BR SL SR), as decoders deliver them, and reordered to Linux's for 5.1 and 7.1.
class LinuxAudioSink final : public IAudioSink {
public:
    LinuxAudioSink() noexcept = default;
    ~LinuxAudioSink() noexcept override { Close(); }
    LinuxAudioSink(const LinuxAudioSink&) = delete;
    LinuxAudioSink& operator=(const LinuxAudioSink&) = delete;
    [[nodiscard]] EndpointStatus Prepare(core::LinearMemoryArena& arena, const LinuxAudioOptions& options = {}) noexcept;
    [[nodiscard]] EndpointStatus Start() noexcept;
    // Pause. What was queued and not heard is kept and played first by the next Start: nothing is lost or repeated.
    [[nodiscard]] EndpointStatus Stop() noexcept;
    // Seek flush, the producer quiescent: forgets everything queued; positions and silence start again at zero.
    [[nodiscard]] EndpointStatus Reset() noexcept;
    void Close() noexcept;
    [[nodiscard]] EndpointStatus Pump() noexcept; // Fills the device when it has room for a period; WouldBlock otherwise.
    void Wait(int timeout_ms) noexcept;           // Until the next Pump has something to do.
    [[nodiscard]] AudioFormat Format() const noexcept override { return format_; }
    [[nodiscard]] EndpointStatus TryAcquire(std::uint32_t frames, AudioWriteSpan& span) noexcept override;
    [[nodiscard]] EndpointStatus Commit(std::uint64_t lease, std::uint32_t frames) noexcept override { return ring_.Commit(lease, frames); }
    // Frames heard since the device (re)started. Media position: EndpointOffsetFrames + position - SilenceFrames.
    [[nodiscard]] EndpointStatus Clock(AudioClockSample& sample) noexcept override;
    [[nodiscard]] std::uint64_t EndpointOffsetFrames() const noexcept { return base_; }
    [[nodiscard]] std::uint64_t SilenceFrames() const noexcept { return silence_; }
    [[nodiscard]] std::uint32_t QueuedFrames() const noexcept { return ring_.QueuedFrames(); }
    [[nodiscard]] std::uint32_t PeriodFrames() const noexcept { return period_; }
    [[nodiscard]] std::uint32_t EndpointFrames() const noexcept { return buffer_; }
    [[nodiscard]] std::uint32_t Gaps() const noexcept { return gaps_; }
    [[nodiscard]] bool Attached() const noexcept { return attached_; }
    [[nodiscard]] const LinuxAudioRecovery& Recovery() const noexcept { return recovery_; }
    [[nodiscard]] int LastError() const noexcept { return error_; }
    void SetOutputGain(audio::OutputGain* gain, const audio::DspControls* controls) noexcept { gain_ = gain; gain_controls_ = controls; }
private:
    [[nodiscard]] int Open() noexcept;
    [[nodiscard]] int Fill(bool whole_period) noexcept; // 1 filled, 0 nothing to do, or the device's error.
    [[nodiscard]] std::uint32_t Stage(std::uint32_t frames, bool silence) noexcept;
    [[nodiscard]] int Run() noexcept; // Fill, then start the device.
    void Fault(int error) noexcept;
    void Lose(int error) noexcept;
    void Reattach(std::int64_t now) noexcept;
    void Rebase(std::uint64_t base) noexcept;
    void NullFill(std::int64_t now) noexcept;
    [[nodiscard]] std::uint64_t NullPosition(std::int64_t now) const noexcept;

    LinuxPcmDevice device_;
    PcmDevice* pcm_ = nullptr;
    audio::PcmRingBuffer ring_;
    AudioFormat format_{};
    char name_[128]{};
    // Every frame handed on, on one count since the last Reset: `staged_` taken from the ring (or silence), `written_` given to the
    // device, `base_` where the device started. The last `capacity_` staged frames are kept, so a pause can take back unheard ones.
    std::byte* stage_ = nullptr;
    std::uint32_t capacity_ = 0, stride_ = 0;
    std::uint64_t staged_ = 0, written_ = 0, base_ = 0, silence_ = 0, silence_end_ = 0, heard_ = 0;
    std::uint64_t null_played_ = 0;
    std::int64_t null_start_ = 0, retry_at_ = 0;
    std::uint32_t period_ = 0, buffer_ = 0, wanted_period_ = 0, wanted_buffer_ = 0, generation_ = 1, gaps_ = 0;
    bool attached_ = false, running_ = false, in_gap_ = false;
    std::atomic<bool> ready_{false};
    int error_ = 0;
    LinuxAudioRecovery recovery_{};
    audio::OutputGain* gain_ = nullptr;
    const audio::DspControls* gain_controls_ = nullptr;
};
}
