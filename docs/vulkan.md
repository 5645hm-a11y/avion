# Vulkan Video decoding (2026-12-29)

`VulkanVideoDecoder` ([header](../include/media/platform/vulkan/VulkanVideoDecoder.hpp)) decodes H.264 and HEVC on the GPU through Vulkan Video, on Linux and Windows. It is the portable counterpart of `D3D12VideoDecoder`: the engine's own parsers give it the pictures, references and slices, and the driver decodes them. No third-party media code is used.

**State.** This is the decoder alone. It is not yet connected to the host engine or the C API, so on Linux the SDK still plays only what [the SDK document](sdk.md) lists.

## Building

The target `media_vulkan` is built when the Vulkan headers with the video codec headers are found (`libvulkan-dev` on Ubuntu 24.04, or the Vulkan SDK). Elsewhere, pass `-DMEDIA_VULKAN_INCLUDE_DIR=<Vulkan-Headers>/include`. Only headers are needed: the loader is opened at run time, and a machine without one gets `Unsupported`.

## Rules

- **Surfaces are leased**, as in the D3D12 decoder: a surface is reused once its reader has returned it and it is no longer a reference.
- **No heap allocation after `Prepare`** by this code. A change of parameter sets creates one driver object.
- **The payload is copied in `Submit`**, so the packet can be returned at once.
- **Pixels** are read back as NV12 (`BeginReadback`, `FinishReadback`, `ReleaseReadback`). A picture the driver reports as wrongly decoded is `Failed`, never shown as good.
- **Seek:** release the parser's references, then `Restart(epoch)`; the next picture is a random-access one.
- Progressive 4:2:0 only, 8-bit H.264 and HEVC Main. HEVC Main 10 is written but has not been verified (below).

## Reference images

With `VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR` each surface is an image of its own. Without it, all surfaces are layers of one image.

## Intel on Windows

Driver 32.0.101.7088 (Iris Xe) reads a null pointer when a picture without references follows other pictures in a session: the second such HEVC picture, the fifth in H.264. For `VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS` the decoder therefore names an earlier picture as the reference of such a picture. An intra picture does not read it, and the output is unchanged. After a seek the last reference is kept for this purpose. Other drivers do not take this path.

## Tests

`media_vulkan_decode_*_test` compares the CRC-32 of every decoded picture with a reference decoder's, seeks and compares again, and checks that nothing was allocated. Without a suitable driver the tests are skipped (77). [`tools/linux/reference_crcs.sh`](../tools/linux/reference_crcs.sh) makes the reference values; it uses ffmpeg as a development tool only.

| Where | Result |
| --- | --- |
| Iris Xe, Windows 11, driver 32.0.101.7088 | 6 of 7 files identical to the reference. The 10-bit file is skipped: the driver offers no usable 10-bit format |
| Linux, GCC 13.3 (WSL) | Builds. All 7 skipped: WSL has no Vulkan Video device |

**Not verified:** decoding on a Linux GPU driver (Mesa, NVIDIA), 10-bit HEVC, the single layered image, and drivers whose output is not the reference picture. The Vulkan validation layers have not been run.
