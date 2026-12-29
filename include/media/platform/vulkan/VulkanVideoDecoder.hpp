#pragma once
// H.264 and HEVC (Main, Main 10) decoding on the GPU through Vulkan Video: the portable counterpart of D3D12VideoDecoder, for Linux
// and Windows. The engine's own parsers give the pictures, their references and their slices; the driver decodes them. The rules are the
// same: surfaces are leased (SurfaceLeasePool), one owner submits, and after Prepare this code allocates nothing on the heap (a change
// of parameter sets creates one driver object).
#include "media/codec/H264SyntaxParser.hpp"
#include "media/codec/HevcSyntaxParser.hpp"
#include "media/core/media_descriptors.hpp"
#include "media/platform/IBlockSource.hpp"
#include "media/platform/vulkan/VulkanApi.hpp"
#include "media/video/SurfaceLeasePool.hpp"

namespace media::platform::vulkan {
enum class DecodeStatus : std::uint8_t { Submitted, Ready, WouldBlock, InvalidArgument, Unsupported, DeviceLost, Failed };
struct DecoderOptions {
    VideoCodec codec = VideoCodec::H264;
    std::uint8_t h264_profile = 100; // profile_idc of the stream (66, 77 or 100).
    bool ten_bit = false;            // HEVC Main 10.
    std::uint16_t width = 0, height = 0;
    std::uint32_t surfaces = 20, readbacks = 4, max_bitstream_bytes = 4 * 1024 * 1024, epoch = 1;
};
// A decoded picture in system memory: NV12, or P010 (samples in the high ten bits). Valid until ReleaseReadback.
struct PictureView { const std::byte* planes[2]{}; std::uint32_t pitch = 0, width = 0, height = 0; bool ten_bit = false; };

class VulkanVideoDecoder final {
public:
    static constexpr std::uint32_t kMaxSurfaces = 32, kMaxReadbacks = 16, kMaxSlices = 256, kMaxDpbSlots = 17;
    VulkanVideoDecoder() noexcept = default;
    ~VulkanVideoDecoder() noexcept { Close(); }
    VulkanVideoDecoder(const VulkanVideoDecoder&) = delete;
    VulkanVideoDecoder& operator=(const VulkanVideoDecoder&) = delete;
    // `device` outlives the decoder. Unsupported: the driver cannot decode this profile at this size.
    [[nodiscard]] DecodeStatus Prepare(core::LinearMemoryArena& arena, const VulkanVideoDevice& device, const DecoderOptions& options) noexcept;
    // One parsed picture (the parser's pending one); its payload is copied before returning. WouldBlock: no surface is free, or a
    // reference has not come back from its reader yet. After Submitted: commit the parser with the frame's surface.
    [[nodiscard]] DecodeStatus Submit(const codec::H264Picture& picture, const core::MediaPacket& packet, const BlockView& payload,
                                      core::VideoFrameDescriptor& frame) noexcept;
    [[nodiscard]] DecodeStatus Submit(const codec::HevcPicture& picture, const core::MediaPacket& packet, const BlockView& payload,
                                      core::VideoFrameDescriptor& frame) noexcept;
    // The parser evicted this picture from its DPB.
    [[nodiscard]] bool ReleaseReference(SurfaceHandle handle) noexcept;
    // The frame will not be read (a NoDisplay picture, a dropped one).
    [[nodiscard]] bool Discard(const core::VideoFrameDescriptor& frame) noexcept;
    // Starts the copy of a frame's cropped picture to system memory and returns the frame's lease. WouldBlock: every readback is in use.
    [[nodiscard]] DecodeStatus BeginReadback(const core::VideoFrameDescriptor& frame, std::uint32_t& readback) noexcept;
    // Ready once the pixels are there; waits up to `timeout_ns`. Failed: the driver reported a decode error for this picture.
    [[nodiscard]] DecodeStatus FinishReadback(std::uint32_t readback, std::uint64_t timeout_ns, PictureView& view) noexcept;
    void ReleaseReadback(std::uint32_t readback) noexcept;
    // Seek: the next picture is a random-access one; the caller has released the parser's references. Later frames carry `epoch`.
    void Restart(std::uint32_t epoch) noexcept;
    void Close() noexcept;
    [[nodiscard]] bool OutputIsReference() const noexcept { return coincide_; }
    [[nodiscard]] VkResult LastError() const noexcept { return error_; }

private:
    static constexpr std::uint32_t kParameterSets = 4;
    struct Surface {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        std::byte* mapped = nullptr;
        std::uint64_t value = 0;
        std::uint32_t generation = 0;
        std::int8_t slot = -1; // Its DPB slot while it is a reference.
    };
    struct Readback {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        std::uint64_t value = 0;
        std::uint32_t surface = 0, width = 0, height = 0, status = 0; // status: 0 decoded, 1 not fetched yet, 2 decode error.
        bool active = false;
    };
    struct Parameters {
        VkVideoSessionParametersKHR object = VK_NULL_HANDLE;
        codec::H264Sps h264_sps; codec::H264Pps h264_pps;
        codec::HevcSps hevc_sps; codec::HevcPps hevc_pps;
        std::uint32_t pps_id = 0;
        std::uint64_t used = 0; // Last decode value recorded with it.
    };
    struct Memory { VkDeviceMemory object = VK_NULL_HANDLE; std::byte* mapped = nullptr; bool coherent = true; };
    // The pictures of the surfaces: one image each, or one image with a layer each (`layered_`) for a driver that wants its references so.
    struct Images { VkImage image[kMaxSurfaces]{}; VkImageView view[kMaxSurfaces]{}; VkDeviceMemory memory[kMaxSurfaces]{}; };
    // What both codecs share of a picture.
    struct Work {
        const core::MediaPacket* packet; const BlockView* payload;
        std::uint32_t slice_count, reference_count, color;
        std::uint16_t width, height, left, top, right, bottom;
        bool retain, display;
        SurfaceHandle references[16];
    };
    [[nodiscard]] DecodeStatus Admit(const Work& work, std::uint64_t& wait) noexcept;
    template <class Slice> [[nodiscard]] DecodeStatus Stage(const Work& work, const Slice* slices, unsigned least, SurfaceHandle& handle, std::uint32_t& bytes) noexcept;
    [[nodiscard]] DecodeStatus Record(const Work& work, SurfaceHandle handle, std::uint32_t bytes, Parameters& parameters, std::uint64_t wait,
                                      const void* codec_picture, const void* const* codec_references, const void* codec_setup,
                                      core::VideoFrameDescriptor& frame) noexcept;
    [[nodiscard]] Parameters* H264Parameters(const codec::H264Picture& picture) noexcept;
    [[nodiscard]] Parameters* HevcParameters(const codec::HevcPicture& picture) noexcept;
    [[nodiscard]] Parameters* ReplaceParameters() noexcept;
    void FetchStatus(Readback& readback) noexcept;
    [[nodiscard]] int FreeSlot() const noexcept;
    // VulkanVideoDevice::NeedsStandInReference: the surface to name as the reference of a picture that has none. Ready without one too
    // (`id` stays UINT32_MAX: the session's first picture).
    [[nodiscard]] DecodeStatus StandIn(std::uint64_t& wait, std::uint32_t& id) const noexcept;
    void FreeReference(SurfaceHandle handle) noexcept;
    [[nodiscard]] VkResult CreateImages(VkFormat format, VkImageUsageFlags usage, bool shared, Images& out) noexcept;
    [[nodiscard]] std::uint32_t ImageOf(std::uint32_t surface) const noexcept { return layered_ ? 0 : surface; }
    [[nodiscard]] std::uint32_t LayerOf(std::uint32_t surface) const noexcept { return layered_ ? surface : 0; }
    [[nodiscard]] VkResult CreateMapped(VkDeviceSize bytes, VkBufferUsageFlags usage, const void* next, bool read, VkBuffer& buffer, Memory& memory) noexcept;
    [[nodiscard]] bool FindFormat(VkImageUsageFlags usage) const noexcept;
    [[nodiscard]] DecodeStatus Fail(VkResult result) noexcept;
    [[nodiscard]] std::uint64_t Counter(VkSemaphore semaphore) const noexcept;

    const VulkanVideoDevice* device_ = nullptr;
    DecoderOptions options_{};
    VkVideoDecodeH264ProfileInfoKHR h264_profile_{};
    VkVideoDecodeH265ProfileInfoKHR hevc_profile_{};
    VkVideoProfileInfoKHR profile_{};
    VkVideoProfileListInfoKHR profiles_{};
    VkVideoSessionKHR session_ = VK_NULL_HANDLE;
    VkDeviceMemory session_memory_[32]{};
    std::uint32_t session_memories_ = 0, slots_ = 0;
    Images dpb_{}, output_{}; // output_ is empty when the reference picture is the output.
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D extent_{};
    VkBuffer bitstream_ = VK_NULL_HANDLE, readback_ = VK_NULL_HANDLE;
    Memory bitstream_memory_{}, readback_memory_{};
    VkDeviceSize bitstream_stride_ = 0, readback_stride_ = 0, size_alignment_ = 1;
    VkSemaphore decoded_ = VK_NULL_HANDLE, consumed_ = VK_NULL_HANDLE;
    VkCommandPool decode_pool_ = VK_NULL_HANDLE, copy_pool_ = VK_NULL_HANDLE;
    VkQueryPool queries_ = VK_NULL_HANDLE;
    video::SurfaceLeasePool leases_;
    Surface* surfaces_ = nullptr;
    Readback* readbacks_ = nullptr;
    Parameters* parameters_ = nullptr;
    std::uint32_t slice_offsets_[kMaxSlices]{};
    std::uint32_t slots_used_ = 0, epoch_ = 1;
    SurfaceHandle kept_{}; // The last reference after a seek, kept as the stand-in of the next picture. Valid while keeping_.
    std::uint32_t stand_in_ = UINT32_MAX;
    std::uint64_t decode_value_ = 0, consumer_value_ = 0;
    VkResult error_ = VK_SUCCESS;
    bool coincide_ = false, layered_ = false, keeping_ = false, prepared_ = false, faulted_ = false, reset_ = true;
};
}
