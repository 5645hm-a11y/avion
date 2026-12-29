# AAC, decoded by the engine

`media::codec::AacDecoder` ([header](../include/media/codec/AacDecoder.hpp), [source](../src/codec/AacDecoder.cpp)) decodes AAC-LC without the operating system and without a library. The windowed engine plays AAC through it since 2026-12-29 (Windows' decoder before), and so does host mode on every platform when the host gives no `decode_audio`.

| | |
|---|---|
| Streams | AAC-LC with 1024-sample frames, 7.35 to 96 kHz, every layout [`ParseAacConfig`](surround.md#configuration-parsing-mediacodec-portable) accepts: mono to 7.1, by channel configuration or by a program configuration element |
| Tools | Every codebook with escapes, pulses, TNS, mid/side, intensity, perceptual noise, block switching with grouped short windows, sine and Kaiser-Bessel windows |
| Not decoded | HE-AAC (SBR, parametric stereo): a stream that declares it is refused with a reason; one that only carries it inside AAC-LC plays its core, without the reconstructed treble. Also Main, LTP, scalable, 960-sample frames, coupling channels |
| Arithmetic | Double precision; each sample is rounded once, to float |
| Delay | None: a unit's 1024 frames come with it (Windows' decoder gives them a unit later) |
| Memory | 108 KB, in the object. Nothing allocates while decoding |
| Damage | A damaged unit plays as silence that the overlap fades into, and playback goes on |

## Where the codebooks come from

AAC's twelve Huffman codebooks are tables of the standard. No other implementation's source was used for them: [`tools/derive_aac_tables.cpp`](../tools/derive_aac_tables.cpp) finds them by asking a decoder. It writes access units with a chosen bit string where a code word belongs, has Windows' decoder play them, and reads the symbol from the spectrum of the sound. A string is a whole code word when no bits after it change the symbol. The result checks itself: each book has every symbol exactly once, and its code lengths have a Kraft sum of exactly 1, so no code is missing or wrong in length. It takes about a second and writes `src/codec/AacTables.inc`.

## Verification

| Against | Result |
|---|---|
| The transform's formula, one spectral line at a time (long and short windows, both shapes, 40 cases) | within 3e-8 of the line's level |
| Windows' decoder, 2,000 random valid units with every tool above except noise | −138 dB of the sound, worst unit −129 dB; none refused |
| ffmpeg's decoder (a development reference, on Linux), 16 streams from ffmpeg's encoder: 8 to 96 kHz, mono, stereo, 5.1, 32 to 320 kbit/s | −138 to −139 dB. Streams with perceptual noise were compared with a temporary copy given the same random sequence; as shipped, their noise differs, as the standard allows |
| 29,600 damaged or random units, with ASan and UBSan | no error, every sample finite, the next good units exact |
| A restart with one unit of pre-roll | bit-identical to the continuous decode |

−138 dB is the rounding of the 32-bit float output on both sides.

**Cost:** 39 µs for a stereo unit of 21.3 ms on an i7-1355U (0.2 % of a core), measured on random units that use every tool; 24 µs with GCC on the same computer.

`media_aac_decoder_tests` repeats all of this except the ffmpeg comparison, on Windows and Linux (Windows' decoder on Windows only).

**Not verified:** 7.1 with sound in all eight channels (the only 7.1 file here is silent), and the standard's own conformance streams, which were not available.
