# Audio output on Linux (2026-12-29)

`LinuxAudioSink` ([header](../include/media/platform/posix/LinuxAudioSink.hpp)) plays PCM on Linux with no audio library: neither libasound nor libpulse. The engine speaks the protocols itself. It follows the contract of `Win32WasapiAudioSink`.

| Device name | What opens |
| --- | --- |
| `default` | the sound server; without one, the first sound card that opens |
| `server` | only the sound server: PulseAudio's native protocol, which PipeWire speaks too (`pipewire-pulse`), over the user's own socket |
| `hw:C,D` | that card, through the kernel (`/dev/snd/pcmC<C>D<D>p`) |

**State.** This is the sink alone. The host engine does not open it by itself yet: a host fills it from `media_engine_pump_audio`.

- **Building:** the target `media_linux`. It needs only the C library and the kernel's headers.
- **Clock:** frames written less what the device or server still holds. It never steps back. A server reports in blocks of 5 to 20 ms, so its answers are smoothed.
- **Pause:** what was queued and not heard is taken back and played first after the pause. Nothing is lost or repeated.
- **Short of PCM:** silence, only as far as keeps half the buffer queued. It is counted, and a new clock generation begins.
- **Underrun or suspend:** the device is prepared again and the stream goes on from the same frame.
- **Device lost:** a null device consumes PCM at the stream's rate, so playback and its clock continue silently. The device is tried again every 200 ms.
- **Formats:** a card must take the stream's rate. Samples are converted to what it takes: float, 32 bits, or 16 bits with dither. The server converts the rate itself where its own differs.
- **Channels** are given in WAVE order; 5.1 and 7.1 are reordered to Linux's usual order. A card with another channel map is not detected.
- **Memory:** nothing is allocated on the heap.
- **Not supported:** a sound server on the network (`PULSE_SERVER=tcp:…`).

## Tests

`media_linux_audio_tests` runs the sink's rules against a simulated device, sample for sample. `media_linux_audio_device_test` plays silence on `default` and checks the clock (skipped without a sound device).

| Device (2026-12-29) | Result |
| --- | --- |
| PipeWire, null output (WSL) | clock within 0.06 ms of `CLOCK_MONOTONIC`, three runs, no underrun |
| WSLg's PulseAudio (a virtual output) | works; the server's reported delay sometimes jumps by about 0.7 s, and the clock follows it |
| Kernel, `snd-dummy` (Linux 6.8 in QEMU) | clock within 0.05 ms |
| Kernel, `snd-hda-intel` (QEMU's emulated card) | a 1 kHz tone recorded from the card came out at the level sent; the emulated card's own clock is up to 8 % off |

**Not verified:** a physical sound card, 5.1 and 7.1 on a real device, and unplugging a real device.
