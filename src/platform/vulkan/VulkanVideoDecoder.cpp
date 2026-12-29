#include "media/platform/vulkan/VulkanVideoDecoder.hpp"
#include <algorithm>
#include <cstring>

namespace media::platform::vulkan {
namespace {
constexpr std::uint32_t Align(std::uint32_t value, std::uint32_t to) noexcept { return to ? (value + to - 1) / to * to : value; }
constexpr VkDeviceSize AlignSize(VkDeviceSize value, VkDeviceSize to) noexcept { return to ? (value + to - 1) / to * to : value; }
StdVideoH264LevelIdc H264Level(unsigned level) noexcept {
    constexpr std::uint8_t levels[]{10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    for (unsigned i = 0; i < std::size(levels); ++i) if (level <= levels[i]) return static_cast<StdVideoH264LevelIdc>(i);
    return STD_VIDEO_H264_LEVEL_IDC_6_2;
}
StdVideoH265LevelIdc HevcLevel(unsigned level) noexcept { // general_level_idc: 30 times the level.
    constexpr std::uint8_t levels[]{30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    for (unsigned i = 0; i < std::size(levels); ++i) if (level <= levels[i]) return static_cast<StdVideoH265LevelIdc>(i);
    return STD_VIDEO_H265_LEVEL_IDC_6_2;
}
// The descriptor's colour word, as the DXVA adapters write it: matrix, full range (bit 8), transfer (16-23), primaries (24-31).
std::uint32_t Color(unsigned matrix, bool full, unsigned transfer, unsigned primaries) noexcept {
    return matrix | (full ? 256u : 0u) | transfer << 16 | primaries << 24;
}
void CopyScaling(const codec::HevcScalingList& from, StdVideoH265ScalingLists& to) noexcept {
    for (unsigned m = 0; m < 6; ++m) {
        std::memcpy(to.ScalingList4x4[m], from.lists[0][m], 16); std::memcpy(to.ScalingList8x8[m], from.lists[1][m], 64);
        std::memcpy(to.ScalingList16x16[m], from.lists[2][m], 64); to.ScalingListDCCoef16x16[m] = from.dc[0][m];
    }
    for (unsigned m = 0; m < 2; ++m) { std::memcpy(to.ScalingList32x32[m], from.lists[3][m * 3], 64); to.ScalingListDCCoef32x32[m] = from.dc[1][m * 3]; }
}
VkImageMemoryBarrier2 LayerBarrier(VkImage image, std::uint32_t layer, VkImageLayout from, VkImageLayout to) noexcept {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.oldLayout = from; b.newLayout = to; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1}; return b;
}
}
DecodeStatus VulkanVideoDecoder::Fail(VkResult result) noexcept {
    error_ = result; faulted_ = true; return result == VK_ERROR_DEVICE_LOST ? DecodeStatus::DeviceLost : DecodeStatus::Failed;
}
std::uint64_t VulkanVideoDecoder::Counter(VkSemaphore semaphore) const noexcept {
    std::uint64_t value = 0;
    return device_->Functions().GetSemaphoreCounterValue(device_->Device(), semaphore, &value) == VK_SUCCESS ? value : UINT64_MAX;
}
bool VulkanVideoDecoder::FindFormat(VkImageUsageFlags usage) const noexcept {
    VkPhysicalDeviceVideoFormatInfoKHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR}; info.pNext = &profiles_; info.imageUsage = usage;
    VkVideoFormatPropertiesKHR formats[16]{};
    for (auto& f : formats) f.sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
    std::uint32_t count = 16;
    const auto result = device_->Functions().GetPhysicalDeviceVideoFormatPropertiesKHR(device_->Physical(), &info, &count, formats);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return false;
    for (std::uint32_t i = 0; i < count; ++i)
        if (formats[i].format == format_ && formats[i].imageTiling == VK_IMAGE_TILING_OPTIMAL && (formats[i].imageUsageFlags & usage) == usage) return true;
    return false;
}
VkResult VulkanVideoDecoder::CreateImages(VkFormat format, VkImageUsageFlags usage, bool shared, Images& out) noexcept {
    const auto& vk = device_->Functions(); const auto device = device_->Device();
    const std::uint32_t families[]{device_->DecodeFamily(), device_->CopyFamily()};
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.pNext = &profiles_; info.imageType = VK_IMAGE_TYPE_2D; info.format = format; info.extent = {extent_.width, extent_.height, 1};
    info.mipLevels = 1; info.arrayLayers = layered_ ? options_.surfaces : 1; info.samples = VK_SAMPLE_COUNT_1_BIT; info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage; info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (shared && families[0] != families[1]) { info.sharingMode = VK_SHARING_MODE_CONCURRENT; info.queueFamilyIndexCount = 2; info.pQueueFamilyIndices = families; }
    for (std::uint32_t i = 0; i < (layered_ ? 1 : options_.surfaces); ++i) {
        auto result = vk.CreateImage(device, &info, nullptr, &out.image[i]);
        if (result != VK_SUCCESS) return result;
        VkMemoryRequirements needs{}; vk.GetImageMemoryRequirements(device, out.image[i], &needs);
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dedicated.image = out.image[i];
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; allocate.pNext = &dedicated; allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = device_->MemoryType(needs.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        result = vk.AllocateMemory(device, &allocate, nullptr, &out.memory[i]);
        if (result == VK_SUCCESS) result = vk.BindImageMemory(device, out.image[i], out.memory[i], 0);
        if (result != VK_SUCCESS) return result;
        // The view video coding binds: decode usages only (the copy names the image itself).
        VkImageViewUsageCreateInfo view_usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        view_usage.usage = usage & (VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR);
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.pNext = &view_usage; view.image = out.image[i]; view.viewType = layered_ ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D; view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, info.arrayLayers};
        result = vk.CreateImageView(device, &view, nullptr, &out.view[i]);
        if (result != VK_SUCCESS) return result;
    }
    return VK_SUCCESS;
}
VkResult VulkanVideoDecoder::CreateMapped(VkDeviceSize bytes, VkBufferUsageFlags usage, const void* next, bool read, VkBuffer& buffer, Memory& memory) noexcept {
    const auto& vk = device_->Functions(); const auto device = device_->Device();
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; info.pNext = next; info.size = bytes; info.usage = usage;
    auto result = vk.CreateBuffer(device, &info, nullptr, &buffer);
    if (result != VK_SUCCESS) return result;
    VkMemoryRequirements needs{}; vk.GetBufferMemoryRequirements(device, buffer, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; allocate.allocationSize = needs.size;
    // Reading back through uncached memory is an order of magnitude slower; cached memory need not be coherent.
    allocate.memoryTypeIndex = read ? device_->MemoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
        : device_->MemoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (allocate.memoryTypeIndex == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    memory.coherent = (device_->MemoryFlags(allocate.memoryTypeIndex) & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    result = vk.AllocateMemory(device, &allocate, nullptr, &memory.object);
    if (result == VK_SUCCESS) result = vk.BindBufferMemory(device, buffer, memory.object, 0);
    void* mapped = nullptr;
    if (result == VK_SUCCESS) result = vk.MapMemory(device, memory.object, 0, VK_WHOLE_SIZE, 0, &mapped);
    memory.mapped = static_cast<std::byte*>(mapped); return result;
}
DecodeStatus VulkanVideoDecoder::Prepare(core::LinearMemoryArena& arena, const VulkanVideoDevice& device, const DecoderOptions& options) noexcept {
    const bool h264 = options.codec == VideoCodec::H264;
    if (device_ || surfaces_ || !device.Device() || arena.IsSealed() || options.surfaces < 2 || options.surfaces > kMaxSurfaces || !options.readbacks ||
        options.readbacks > kMaxReadbacks || !options.width || !options.height || options.width % 2 || options.height % 2 || !options.epoch ||
        (h264 && options.ten_bit) || options.max_bitstream_bytes < 1024 || options.max_bitstream_bytes > 1u << 28) return DecodeStatus::InvalidArgument;
    if (!device.Decodes(options.codec)) return DecodeStatus::Unsupported;
    options_ = options; device_ = &device; epoch_ = options.epoch;
    const auto& vk = device.Functions(); const auto handle = device.Device();
    auto fail = [&](VkResult result, DecodeStatus status = DecodeStatus::Failed) noexcept { Close(); error_ = result; return status; };
    if (!leases_.Initialize(arena, options.surfaces)) return fail(VK_ERROR_OUT_OF_HOST_MEMORY);
    surfaces_ = codec::ArenaArray<Surface>(arena, options.surfaces); readbacks_ = codec::ArenaArray<Readback>(arena, options.readbacks);
    parameters_ = codec::ArenaArray<Parameters>(arena, kParameterSets);
    if (!surfaces_ || !readbacks_ || !parameters_) return fail(VK_ERROR_OUT_OF_HOST_MEMORY);

    h264_profile_ = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR};
    h264_profile_.stdProfileIdc = options.h264_profile == 66 ? STD_VIDEO_H264_PROFILE_IDC_BASELINE :
        options.h264_profile == 77 ? STD_VIDEO_H264_PROFILE_IDC_MAIN : STD_VIDEO_H264_PROFILE_IDC_HIGH;
    h264_profile_.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;
    hevc_profile_ = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR};
    hevc_profile_.stdProfileIdc = options.ten_bit ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN;
    profile_ = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    profile_.pNext = h264 ? static_cast<const void*>(&h264_profile_) : &hevc_profile_;
    profile_.videoCodecOperation = h264 ? VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR : VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
    profile_.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    profile_.lumaBitDepth = profile_.chromaBitDepth = options.ten_bit ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    profiles_ = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR}; profiles_.profileCount = 1; profiles_.pProfiles = &profile_;
    VkVideoDecodeH264CapabilitiesKHR h264_capabilities{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
    VkVideoDecodeH265CapabilitiesKHR hevc_capabilities{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
    VkVideoDecodeCapabilitiesKHR decode{VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR};
    decode.pNext = h264 ? static_cast<void*>(&h264_capabilities) : &hevc_capabilities;
    VkVideoCapabilitiesKHR capabilities{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR}; capabilities.pNext = &decode;
    auto result = vk.GetPhysicalDeviceVideoCapabilitiesKHR(device.Physical(), &profile_, &capabilities);
    if (result != VK_SUCCESS) return fail(result, DecodeStatus::Unsupported);
    if (options.width < capabilities.minCodedExtent.width || options.height < capabilities.minCodedExtent.height ||
        options.width > capabilities.maxCodedExtent.width || options.height > capabilities.maxCodedExtent.height || capabilities.maxDpbSlots < 2)
        return fail(VK_ERROR_FEATURE_NOT_PRESENT, DecodeStatus::Unsupported);
    slots_ = (std::min)(capabilities.maxDpbSlots, kMaxDpbSlots);
    extent_ = {Align(options.width, capabilities.pictureAccessGranularity.width), Align(options.height, capabilities.pictureAccessGranularity.height)};
    size_alignment_ = capabilities.minBitstreamBufferSizeAlignment;
    format_ = options.ten_bit ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    constexpr VkImageUsageFlags kDpb = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, kOut = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    // A driver offers one or both: the reference picture is the output (no second write), or the output is an image of its own.
    coincide_ = (decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) && FindFormat(kDpb | kOut);
    if (!coincide_ && (!(decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR) || !FindFormat(kDpb) || !FindFormat(kOut)))
        return fail(VK_ERROR_FORMAT_NOT_SUPPORTED, DecodeStatus::Unsupported);
    layered_ = !(capabilities.flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR);
    result = CreateImages(format_, coincide_ ? kDpb | kOut : kDpb, coincide_, dpb_);
    if (result == VK_SUCCESS && !coincide_) result = CreateImages(format_, kOut, true, output_);
    if (result != VK_SUCCESS) return fail(result);

    VkVideoSessionCreateInfoKHR session{VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR};
    session.queueFamilyIndex = device.DecodeFamily(); session.pVideoProfile = &profile_; session.pictureFormat = session.referencePictureFormat = format_;
    session.maxCodedExtent = {options.width, options.height}; session.maxDpbSlots = slots_;
    session.maxActiveReferencePictures = (std::min)(capabilities.maxActiveReferencePictures, slots_ - 1);
    session.pStdHeaderVersion = &capabilities.stdHeaderVersion;
    result = vk.CreateVideoSessionKHR(handle, &session, nullptr, &session_);
    if (result != VK_SUCCESS) return fail(result);
    VkVideoSessionMemoryRequirementsKHR needs[32]{};
    for (auto& n : needs) n.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
    std::uint32_t count = 32;
    result = vk.GetVideoSessionMemoryRequirementsKHR(handle, session_, &count, needs);
    if (result != VK_SUCCESS) return fail(result);
    VkBindVideoSessionMemoryInfoKHR binds[32]{};
    for (std::uint32_t i = 0; i < count; ++i) {
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; allocate.allocationSize = needs[i].memoryRequirements.size;
        allocate.memoryTypeIndex = device.MemoryType(needs[i].memoryRequirements.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex == UINT32_MAX) return fail(VK_ERROR_OUT_OF_DEVICE_MEMORY);
        result = vk.AllocateMemory(handle, &allocate, nullptr, &session_memory_[i]);
        if (result != VK_SUCCESS) return fail(result);
        session_memories_ = i + 1;
        binds[i].sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR; binds[i].memoryBindIndex = needs[i].memoryBindIndex;
        binds[i].memory = session_memory_[i]; binds[i].memorySize = allocate.allocationSize;
    }
    if (count && (result = vk.BindVideoSessionMemoryKHR(handle, session_, count, binds)) != VK_SUCCESS) return fail(result);

    const auto stride = AlignSize(options.max_bitstream_bytes, (std::max)(size_alignment_, capabilities.minBitstreamBufferOffsetAlignment));
    bitstream_stride_ = AlignSize(stride, (std::max)(capabilities.minBitstreamBufferOffsetAlignment, size_alignment_));
    result = CreateMapped(bitstream_stride_ * options.surfaces, VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, &profiles_, false, bitstream_, bitstream_memory_);
    readback_stride_ = AlignSize(VkDeviceSize{Align(options.width, 64)} * (options.ten_bit ? 2 : 1) * Align(options.height, 2) * 3 / 2, 4096);
    if (result == VK_SUCCESS) result = CreateMapped(readback_stride_ * options.readbacks, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr, true, readback_, readback_memory_);
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO}; timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; semaphore.pNext = &timeline;
    if (result == VK_SUCCESS) result = vk.CreateSemaphore(handle, &semaphore, nullptr, &decoded_);
    if (result == VK_SUCCESS) result = vk.CreateSemaphore(handle, &semaphore, nullptr, &consumed_);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = device.DecodeFamily();
    if (result == VK_SUCCESS) result = vk.CreateCommandPool(handle, &pool, nullptr, &decode_pool_);
    pool.queueFamilyIndex = device.CopyFamily();
    if (result == VK_SUCCESS) result = vk.CreateCommandPool(handle, &pool, nullptr, &copy_pool_);
    if (result == VK_SUCCESS && device.DecodeStatusQueries()) {
        VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; query.pNext = &profile_;
        query.queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR; query.queryCount = options.surfaces;
        result = vk.CreateQueryPool(handle, &query, nullptr, &queries_);
    }
    if (result != VK_SUCCESS) return fail(result);
    VkCommandBufferAllocateInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; commands.commandBufferCount = 1;
    commands.commandPool = decode_pool_;
    for (std::uint32_t i = 0; i < options.surfaces && result == VK_SUCCESS; ++i) {
        result = vk.AllocateCommandBuffers(handle, &commands, &surfaces_[i].commands);
        surfaces_[i].mapped = bitstream_memory_.mapped + i * bitstream_stride_;
    }
    commands.commandPool = copy_pool_;
    for (std::uint32_t i = 0; i < options.readbacks && result == VK_SUCCESS; ++i) result = vk.AllocateCommandBuffers(handle, &commands, &readbacks_[i].commands);
    if (result != VK_SUCCESS) return fail(result);
    prepared_ = true; error_ = VK_SUCCESS; return DecodeStatus::Ready;
}

VulkanVideoDecoder::Parameters* VulkanVideoDecoder::ReplaceParameters() noexcept {
    auto* oldest = parameters_;
    for (std::uint32_t i = 0; i < kParameterSets; ++i) {
        if (!parameters_[i].object) return parameters_ + i;
        if (parameters_[i].used < oldest->used) oldest = parameters_ + i;
    }
    // Pictures that use it may still be decoding.
    VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO}; wait.semaphoreCount = 1; wait.pSemaphores = &decoded_; wait.pValues = &oldest->used;
    const auto result = device_->Functions().WaitSemaphores(device_->Device(), &wait, 5000000000ull);
    if (result != VK_SUCCESS) { error_ = result; return nullptr; }
    device_->Functions().DestroyVideoSessionParametersKHR(device_->Device(), oldest->object, nullptr);
    oldest->object = VK_NULL_HANDLE; return oldest;
}
VulkanVideoDecoder::Parameters* VulkanVideoDecoder::H264Parameters(const codec::H264Picture& picture) noexcept {
    for (std::uint32_t i = 0; i < kParameterSets; ++i) {
        auto& p = parameters_[i];
        if (p.object && p.pps_id == picture.pps_id && p.h264_pps == *picture.pps && p.h264_sps == *picture.sps) return &p;
    }
    auto* const out = ReplaceParameters();
    if (!out) return nullptr;
    out->h264_sps = *picture.sps; out->h264_pps = *picture.pps; out->pps_id = picture.pps_id;
    const auto& s = out->h264_sps; const auto& p = out->h264_pps;
    StdVideoH264SequenceParameterSet sps{};
    sps.flags.constraint_set0_flag = s.constraints >> 7 & 1; sps.flags.constraint_set1_flag = s.constraints >> 6 & 1;
    sps.flags.constraint_set2_flag = s.constraints >> 5 & 1; sps.flags.constraint_set3_flag = s.constraints >> 4 & 1;
    sps.flags.constraint_set4_flag = s.constraints >> 3 & 1; sps.flags.constraint_set5_flag = s.constraints >> 2 & 1;
    sps.flags.direct_8x8_inference_flag = s.direct8; sps.flags.frame_mbs_only_flag = 1; sps.flags.delta_pic_order_always_zero_flag = s.always_zero;
    sps.profile_idc = h264_profile_.stdProfileIdc; sps.level_idc = H264Level(s.level); sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    sps.seq_parameter_set_id = p.sps; sps.log2_max_frame_num_minus4 = static_cast<std::uint8_t>(s.frame_bits - 4);
    sps.pic_order_cnt_type = static_cast<StdVideoH264PocType>(s.poc_type);
    sps.log2_max_pic_order_cnt_lsb_minus4 = s.poc_type == 0 ? static_cast<std::uint8_t>(s.poc_bits - 4) : std::uint8_t{0};
    sps.offset_for_non_ref_pic = s.offset_non_ref; sps.offset_for_top_to_bottom_field = s.offset_top_bottom;
    sps.num_ref_frames_in_pic_order_cnt_cycle = s.cycle; sps.pOffsetForRefFrame = s.cycle ? s.cycle_offsets : nullptr;
    sps.max_num_ref_frames = s.max_refs;
    sps.pic_width_in_mbs_minus1 = s.width / 16u - 1; sps.pic_height_in_map_units_minus1 = s.height / 16u - 1;
    StdVideoH264PictureParameterSet pps{};
    pps.flags.transform_8x8_mode_flag = p.transform8; pps.flags.constrained_intra_pred_flag = p.constrained;
    pps.flags.deblocking_filter_control_present_flag = p.deblock; pps.flags.weighted_pred_flag = p.weighted;
    pps.flags.bottom_field_pic_order_in_frame_present_flag = p.bottom_poc; pps.flags.entropy_coding_mode_flag = p.entropy;
    pps.seq_parameter_set_id = p.sps; pps.pic_parameter_set_id = static_cast<std::uint8_t>(out->pps_id);
    pps.num_ref_idx_l0_default_active_minus1 = p.refs_l0; pps.num_ref_idx_l1_default_active_minus1 = p.refs_l1;
    pps.weighted_bipred_idc = static_cast<StdVideoH264WeightedBipredIdc>(p.weighted_bi);
    pps.pic_init_qp_minus26 = p.qp; pps.pic_init_qs_minus26 = p.qs;
    pps.chroma_qp_index_offset = p.chroma_qp; pps.second_chroma_qp_index_offset = p.second_chroma_qp;
    VkVideoDecodeH264SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR};
    add.stdSPSCount = add.stdPPSCount = 1; add.pStdSPSs = &sps; add.pStdPPSs = &pps;
    VkVideoDecodeH264SessionParametersCreateInfoKHR codec{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR};
    codec.maxStdSPSCount = codec.maxStdPPSCount = 1; codec.pParametersAddInfo = &add;
    VkVideoSessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR}; info.pNext = &codec; info.videoSession = session_;
    error_ = device_->Functions().CreateVideoSessionParametersKHR(device_->Device(), &info, nullptr, &out->object);
    if (error_ != VK_SUCCESS) { out->object = VK_NULL_HANDLE; return nullptr; }
    return out;
}
VulkanVideoDecoder::Parameters* VulkanVideoDecoder::HevcParameters(const codec::HevcPicture& picture) noexcept {
    for (std::uint32_t i = 0; i < kParameterSets; ++i) {
        auto& p = parameters_[i];
        if (p.object && p.pps_id == picture.pps_id && p.hevc_pps == *picture.pps && p.hevc_sps == *picture.sps) return &p;
    }
    auto* const out = ReplaceParameters();
    if (!out) return nullptr;
    out->hevc_sps = *picture.sps; out->hevc_pps = *picture.pps; out->pps_id = picture.pps_id;
    const auto& s = out->hevc_sps; const auto& p = out->hevc_pps;
    StdVideoH265ProfileTierLevel level{};
    level.flags.general_tier_flag = s.tier; level.flags.general_progressive_source_flag = 1; level.flags.general_frame_only_constraint_flag = 1;
    level.general_profile_idc = hevc_profile_.stdProfileIdc; level.general_level_idc = HevcLevel(s.level);
    StdVideoH265DecPicBufMgr buffering{};
    for (unsigned i = 0; i <= s.max_sub_layers_minus1 && i < 7; ++i) {
        buffering.max_dec_pic_buffering_minus1[i] = s.max_dec_pic_buffering_minus1; buffering.max_num_reorder_pics[i] = s.max_num_reorder;
    }
    StdVideoH265VideoParameterSet vps{};
    vps.flags.vps_temporal_id_nesting_flag = 1; vps.flags.vps_sub_layer_ordering_info_present_flag = 1;
    vps.vps_video_parameter_set_id = s.vps; vps.vps_max_sub_layers_minus1 = s.max_sub_layers_minus1;
    vps.pDecPicBufMgr = &buffering; vps.pProfileTierLevel = &level;
    // The parser keeps each reference picture set derived; written out without prediction between sets it means the same.
    StdVideoH265ShortTermRefPicSet sets[64]{};
    for (unsigned i = 0; i < s.num_short_term_rps; ++i) {
        const auto& from = s.rps[i]; auto& to = sets[i];
        to.num_negative_pics = from.negative; to.num_positive_pics = from.positive;
        to.used_by_curr_pic_s0_flag = from.used_s0; to.used_by_curr_pic_s1_flag = from.used_s1;
        for (unsigned k = 0; k < from.negative; ++k)
            to.delta_poc_s0_minus1[k] = static_cast<std::uint16_t>((k ? from.delta_s0[k - 1] : 0) - from.delta_s0[k] - 1);
        for (unsigned k = 0; k < from.positive; ++k)
            to.delta_poc_s1_minus1[k] = static_cast<std::uint16_t>(from.delta_s1[k] - (k ? from.delta_s1[k - 1] : 0) - 1);
    }
    StdVideoH265LongTermRefPicsSps long_term{}; long_term.used_by_curr_pic_lt_sps_flag = s.lt_used;
    for (unsigned i = 0; i < s.num_long_term_sps; ++i) long_term.lt_ref_pic_poc_lsb_sps[i] = s.lt_poc_lsb[i];
    StdVideoH265ScalingLists sps_lists{}, pps_lists{};
    if (s.scaling_list_enabled) CopyScaling(s.scaling, sps_lists);
    if (p.scaling_list_present) CopyScaling(p.scaling, pps_lists);
    StdVideoH265SequenceParameterSet sps{};
    sps.flags.sps_temporal_id_nesting_flag = 1; sps.flags.sps_sub_layer_ordering_info_present_flag = 1;
    sps.flags.scaling_list_enabled_flag = s.scaling_list_enabled; sps.flags.sps_scaling_list_data_present_flag = s.scaling_list_enabled;
    sps.flags.amp_enabled_flag = s.amp; sps.flags.sample_adaptive_offset_enabled_flag = s.sao; sps.flags.pcm_enabled_flag = s.pcm;
    sps.flags.pcm_loop_filter_disabled_flag = s.pcm_loop_filter_disabled; sps.flags.long_term_ref_pics_present_flag = s.long_term_present;
    sps.flags.sps_temporal_mvp_enabled_flag = s.temporal_mvp; sps.flags.strong_intra_smoothing_enabled_flag = s.strong_intra_smoothing;
    sps.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420; sps.pic_width_in_luma_samples = s.width; sps.pic_height_in_luma_samples = s.height;
    sps.sps_video_parameter_set_id = s.vps; sps.sps_max_sub_layers_minus1 = s.max_sub_layers_minus1; sps.sps_seq_parameter_set_id = p.sps;
    sps.bit_depth_luma_minus8 = s.bit_depth_luma_minus8; sps.bit_depth_chroma_minus8 = s.bit_depth_chroma_minus8;
    sps.log2_max_pic_order_cnt_lsb_minus4 = static_cast<std::uint8_t>(s.poc_lsb_bits - 4);
    sps.log2_min_luma_coding_block_size_minus3 = s.log2_min_cb_minus3; sps.log2_diff_max_min_luma_coding_block_size = s.log2_diff_max_min_cb;
    sps.log2_min_luma_transform_block_size_minus2 = s.log2_min_tb_minus2; sps.log2_diff_max_min_luma_transform_block_size = s.log2_diff_max_min_tb;
    sps.max_transform_hierarchy_depth_inter = s.max_transform_depth_inter; sps.max_transform_hierarchy_depth_intra = s.max_transform_depth_intra;
    sps.num_short_term_ref_pic_sets = s.num_short_term_rps; sps.num_long_term_ref_pics_sps = s.num_long_term_sps;
    sps.pcm_sample_bit_depth_luma_minus1 = s.pcm_bit_depth_luma_minus1; sps.pcm_sample_bit_depth_chroma_minus1 = s.pcm_bit_depth_chroma_minus1;
    sps.log2_min_pcm_luma_coding_block_size_minus3 = s.log2_min_pcm_minus3; sps.log2_diff_max_min_pcm_luma_coding_block_size = s.log2_diff_max_min_pcm;
    sps.pProfileTierLevel = &level; sps.pDecPicBufMgr = &buffering; sps.pScalingLists = s.scaling_list_enabled ? &sps_lists : nullptr;
    sps.pShortTermRefPicSet = s.num_short_term_rps ? sets : nullptr; sps.pLongTermRefPicsSps = s.num_long_term_sps ? &long_term : nullptr;
    StdVideoH265PictureParameterSet pps{};
    pps.flags.dependent_slice_segments_enabled_flag = p.dependent_slices; pps.flags.output_flag_present_flag = p.output_flag_present;
    pps.flags.sign_data_hiding_enabled_flag = p.sign_data_hiding; pps.flags.cabac_init_present_flag = p.cabac_init_present;
    pps.flags.constrained_intra_pred_flag = p.constrained_intra; pps.flags.transform_skip_enabled_flag = p.transform_skip;
    pps.flags.cu_qp_delta_enabled_flag = p.cu_qp_delta; pps.flags.pps_slice_chroma_qp_offsets_present_flag = p.slice_chroma_qp_offsets;
    pps.flags.weighted_pred_flag = p.weighted_pred; pps.flags.weighted_bipred_flag = p.weighted_bipred;
    pps.flags.transquant_bypass_enabled_flag = p.transquant_bypass; pps.flags.tiles_enabled_flag = p.tiles;
    pps.flags.entropy_coding_sync_enabled_flag = p.entropy_sync; pps.flags.uniform_spacing_flag = p.uniform_spacing;
    pps.flags.loop_filter_across_tiles_enabled_flag = p.loop_filter_across_tiles; pps.flags.pps_loop_filter_across_slices_enabled_flag = p.loop_filter_across_slices;
    pps.flags.deblocking_filter_control_present_flag = p.deblocking_override || p.deblocking_disabled || p.beta_offset_div2 || p.tc_offset_div2;
    pps.flags.deblocking_filter_override_enabled_flag = p.deblocking_override; pps.flags.pps_deblocking_filter_disabled_flag = p.deblocking_disabled;
    pps.flags.pps_scaling_list_data_present_flag = p.scaling_list_present; pps.flags.lists_modification_present_flag = p.lists_modification;
    pps.flags.slice_segment_header_extension_present_flag = p.slice_header_extension;
    pps.pps_pic_parameter_set_id = static_cast<std::uint8_t>(out->pps_id); pps.pps_seq_parameter_set_id = p.sps; pps.sps_video_parameter_set_id = s.vps;
    pps.num_extra_slice_header_bits = p.extra_slice_header_bits;
    pps.num_ref_idx_l0_default_active_minus1 = p.refs_l0_minus1; pps.num_ref_idx_l1_default_active_minus1 = p.refs_l1_minus1;
    pps.init_qp_minus26 = p.init_qp_minus26; pps.diff_cu_qp_delta_depth = p.diff_cu_qp_delta_depth;
    pps.pps_cb_qp_offset = p.cb_qp_offset; pps.pps_cr_qp_offset = p.cr_qp_offset;
    pps.pps_beta_offset_div2 = p.beta_offset_div2; pps.pps_tc_offset_div2 = p.tc_offset_div2;
    pps.log2_parallel_merge_level_minus2 = p.log2_parallel_merge_minus2;
    pps.num_tile_columns_minus1 = p.tile_columns_minus1; pps.num_tile_rows_minus1 = p.tile_rows_minus1;
    for (unsigned i = 0; i < 19; ++i) pps.column_width_minus1[i] = p.column_width_minus1[i];
    for (unsigned i = 0; i < 21; ++i) pps.row_height_minus1[i] = p.row_height_minus1[i];
    pps.pScalingLists = p.scaling_list_present ? &pps_lists : nullptr;
    VkVideoDecodeH265SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR};
    add.stdVPSCount = add.stdSPSCount = add.stdPPSCount = 1; add.pStdVPSs = &vps; add.pStdSPSs = &sps; add.pStdPPSs = &pps;
    VkVideoDecodeH265SessionParametersCreateInfoKHR codec{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR};
    codec.maxStdVPSCount = codec.maxStdSPSCount = codec.maxStdPPSCount = 1; codec.pParametersAddInfo = &add;
    VkVideoSessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR}; info.pNext = &codec; info.videoSession = session_;
    error_ = device_->Functions().CreateVideoSessionParametersKHR(device_->Device(), &info, nullptr, &out->object);
    if (error_ != VK_SUCCESS) { out->object = VK_NULL_HANDLE; return nullptr; }
    return out;
}

int VulkanVideoDecoder::FreeSlot() const noexcept {
    for (std::uint32_t i = 0; i < slots_; ++i) if (!(slots_used_ >> i & 1u)) return static_cast<int>(i);
    return -1;
}
DecodeStatus VulkanVideoDecoder::Admit(const Work& work, std::uint64_t& wait) noexcept {
    const auto& packet = *work.packet; const auto& block = *work.payload;
    if (!prepared_ || faulted_) return DecodeStatus::Failed;
    if (packet.playback_epoch != epoch_ || !block.data || packet.pts_100ns == INT64_MIN || packet.duration_100ns < 0 ||
        packet.payload_block_id != block.token.id || packet.payload_generation != block.token.generation || packet.payload_offset > block.valid_bytes ||
        packet.payload_bytes > block.valid_bytes - packet.payload_offset || !work.slice_count || work.slice_count > kMaxSlices ||
        work.right <= work.left || work.bottom <= work.top || work.right > work.width || work.bottom > work.height || decode_value_ >= UINT64_MAX - 2)
        return DecodeStatus::InvalidArgument;
    if (work.width != options_.width || work.height != options_.height) return DecodeStatus::Unsupported;
    wait = 0;
    for (std::uint32_t i = 0; i < work.reference_count; ++i) {
        const auto handle = work.references[i]; std::uint64_t value = 0;
        if (!leases_.Valid(handle) || surfaces_[handle.id].slot < 0) return DecodeStatus::InvalidArgument;
        if (!leases_.ReferenceReady(handle, value)) return DecodeStatus::WouldBlock;
        for (std::uint32_t k = 0; k < i; ++k) if (work.references[k].id == handle.id) return DecodeStatus::InvalidArgument;
        wait = (std::max)(wait, value);
    }
    if (FreeSlot() < 0) return DecodeStatus::Unsupported; // The driver's DPB holds fewer pictures than the stream keeps.
    stand_in_ = UINT32_MAX;
    if (!work.reference_count && device_->NeedsStandInReference()) return StandIn(wait, stand_in_);
    return DecodeStatus::Ready;
}
DecodeStatus VulkanVideoDecoder::StandIn(std::uint64_t& wait, std::uint32_t& id) const noexcept {
    bool any = false;
    for (std::uint32_t i = 0; i < options_.surfaces; ++i) {
        std::uint64_t value = 0;
        if (surfaces_[i].slot < 0) continue;
        any = true;
        if (!leases_.ReferenceReady({i, surfaces_[i].generation}, value)) continue;
        if (id == UINT32_MAX || surfaces_[i].value > surfaces_[id].value) { id = i; wait = value; }
    }
    return any && id == UINT32_MAX ? DecodeStatus::WouldBlock : DecodeStatus::Ready;
}
template <class Slice>
DecodeStatus VulkanVideoDecoder::Stage(const Work& work, const Slice* slices, unsigned least, SurfaceHandle& handle, std::uint32_t& bytes) noexcept {
    std::uint64_t total = 0;
    for (std::uint32_t i = 0; i < work.slice_count; ++i) {
        if (slices[i].bytes < least || slices[i].offset > work.packet->payload_bytes || slices[i].bytes > work.packet->payload_bytes - slices[i].offset)
            return DecodeStatus::InvalidArgument;
        total += 3ull + slices[i].bytes;
    }
    const auto padded = AlignSize(total, size_alignment_);
    if (padded > bitstream_stride_) return DecodeStatus::InvalidArgument;
    const auto decoded = Counter(decoded_), consumed = Counter(consumed_);
    if (decoded == UINT64_MAX || consumed == UINT64_MAX) return Fail(VK_ERROR_DEVICE_LOST);
    if (!leases_.Reserve(decoded, consumed, handle)) return DecodeStatus::WouldBlock;
    // The query slot is about to be reset: a readback of the surface's last picture that nobody has fetched yet keeps its result.
    for (std::uint32_t i = 0; i < options_.readbacks; ++i) if (readbacks_[i].active && readbacks_[i].surface == handle.id) FetchStatus(readbacks_[i]);
    auto* const mapped = surfaces_[handle.id].mapped;
    const auto* const payload = work.payload->data + work.packet->payload_offset;
    std::uint32_t written = 0;
    for (std::uint32_t i = 0; i < work.slice_count; ++i) {
        slice_offsets_[i] = written;
        mapped[written] = mapped[written + 1] = std::byte{0}; mapped[written + 2] = std::byte{1};
        std::memcpy(mapped + written + 3, payload + slices[i].offset, slices[i].bytes);
        written += 3 + slices[i].bytes;
    }
    std::memset(mapped + written, 0, static_cast<std::size_t>(padded - written));
    bytes = static_cast<std::uint32_t>(padded); return DecodeStatus::Ready;
}
DecodeStatus VulkanVideoDecoder::Submit(const codec::H264Picture& picture, const core::MediaPacket& packet, const BlockView& payload,
                                        core::VideoFrameDescriptor& frame) noexcept {
    if (options_.codec != VideoCodec::H264 || !picture.sps || !picture.pps || picture.reference_count > 16) return DecodeStatus::InvalidArgument;
    const auto& s = *picture.sps;
    Work work{&packet, &payload, picture.slice_count, picture.reference_count, Color(s.matrix, s.full_range, s.transfer, s.primaries),
              s.width, s.height, s.left, s.top, s.right, s.bottom, picture.reference && s.max_refs != 0, true, {}};
    StdVideoDecodeH264ReferenceInfo references[16]{}, setup{};
    VkVideoDecodeH264DpbSlotInfoKHR infos[16]{}, setup_info{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR};
    const void* chains[16]{};
    for (std::uint32_t i = 0; i < picture.reference_count; ++i) {
        const auto& from = picture.references[i];
        work.references[i] = from.surface;
        references[i].flags.used_for_long_term_reference = from.long_term; references[i].FrameNum = from.frame_num;
        references[i].PicOrderCnt[0] = from.top; references[i].PicOrderCnt[1] = from.bottom;
        infos[i].sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR; infos[i].pStdReferenceInfo = &references[i]; chains[i] = &infos[i];
    }
    std::uint64_t wait = 0;
    if (const auto status = Admit(work, wait); status != DecodeStatus::Ready) return status;
    auto* const parameters = H264Parameters(picture);
    if (!parameters) return Fail(error_);
    SurfaceHandle handle{}; std::uint32_t bytes = 0;
    if (const auto status = Stage(work, picture.slices, 1, handle, bytes); status != DecodeStatus::Ready) return status;
    setup.FrameNum = static_cast<std::uint16_t>(picture.frame_num); setup.PicOrderCnt[0] = picture.top_poc; setup.PicOrderCnt[1] = picture.bottom_poc;
    setup.flags.used_for_long_term_reference = picture.idr && picture.long_term; setup_info.pStdReferenceInfo = &setup;
    StdVideoDecodeH264PictureInfo info{};
    info.flags.is_intra = picture.intra; info.flags.IdrPicFlag = picture.idr; info.flags.is_reference = picture.reference;
    info.seq_parameter_set_id = picture.pps->sps; info.pic_parameter_set_id = static_cast<std::uint8_t>(picture.pps_id);
    info.frame_num = static_cast<std::uint16_t>(picture.frame_num); info.idr_pic_id = static_cast<std::uint16_t>(picture.idr_picture_id);
    info.PicOrderCnt[0] = picture.top_poc; info.PicOrderCnt[1] = picture.bottom_poc;
    VkVideoDecodeH264PictureInfoKHR decode{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR};
    decode.pStdPictureInfo = &info; decode.sliceCount = picture.slice_count; decode.pSliceOffsets = slice_offsets_;
    return Record(work, handle, bytes, *parameters, wait, &decode, chains, &setup_info, frame);
}
DecodeStatus VulkanVideoDecoder::Submit(const codec::HevcPicture& picture, const core::MediaPacket& packet, const BlockView& payload,
                                        core::VideoFrameDescriptor& frame) noexcept {
    if (options_.codec != VideoCodec::Hevc || !picture.sps || !picture.pps || picture.reference_count > 15) return DecodeStatus::InvalidArgument;
    const auto& s = *picture.sps;
    if (s.bit_depth_luma_minus8 != (options_.ten_bit ? 2u : 0u) || s.bit_depth_chroma_minus8 != s.bit_depth_luma_minus8) return DecodeStatus::Unsupported;
    Work work{&packet, &payload, picture.slice_count, picture.reference_count, Color(s.matrix, s.full_range, s.transfer, s.colour_primaries),
              s.width, s.height, s.left, s.top, s.right, s.bottom, picture.retain, picture.output, {}};
    StdVideoDecodeH265ReferenceInfo references[16]{}, setup{};
    VkVideoDecodeH265DpbSlotInfoKHR infos[16]{}, setup_info{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR};
    const void* chains[16]{};
    for (std::uint32_t i = 0; i < picture.reference_count; ++i) {
        const auto& from = picture.references[i];
        work.references[i] = from.surface;
        references[i].flags.used_for_long_term_reference = from.long_term; references[i].PicOrderCntVal = from.poc;
        infos[i].sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR; infos[i].pStdReferenceInfo = &references[i]; chains[i] = &infos[i];
    }
    std::uint64_t wait = 0;
    if (const auto status = Admit(work, wait); status != DecodeStatus::Ready) return status;
    auto* const parameters = HevcParameters(picture);
    if (!parameters) return Fail(error_);
    SurfaceHandle handle{}; std::uint32_t bytes = 0;
    if (const auto status = Stage(work, picture.slices, 2, handle, bytes); status != DecodeStatus::Ready) return status;
    setup.PicOrderCntVal = picture.poc; setup_info.pStdReferenceInfo = &setup;
    StdVideoDecodeH265PictureInfo info{};
    info.flags.IrapPicFlag = picture.irap; info.flags.IdrPicFlag = picture.idr; info.flags.IsReference = picture.retain;
    info.flags.short_term_ref_pic_set_sps_flag = picture.short_term_rps_bits == 0 && !picture.idr;
    info.sps_video_parameter_set_id = s.vps; info.pps_seq_parameter_set_id = picture.pps->sps; info.pps_pic_parameter_set_id = static_cast<std::uint8_t>(picture.pps_id);
    info.NumDeltaPocsOfRefRpsIdx = picture.reference_rps_delta_pocs; info.PicOrderCntVal = picture.poc; info.NumBitsForSTRefPicSetInSlice = picture.short_term_rps_bits;
    // The three lists name DPB slots.
    auto list = [&](std::uint8_t (&to)[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE], const std::uint8_t* from, unsigned count) noexcept {
        for (unsigned i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; ++i)
            to[i] = i < count ? static_cast<std::uint8_t>(surfaces_[picture.references[from[i]].surface.id].slot)
                              : static_cast<std::uint8_t>(STD_VIDEO_H265_NO_REFERENCE_PICTURE);
    };
    list(info.RefPicSetStCurrBefore, picture.st_curr_before, picture.st_curr_before_count);
    list(info.RefPicSetStCurrAfter, picture.st_curr_after, picture.st_curr_after_count);
    list(info.RefPicSetLtCurr, picture.lt_curr, picture.lt_curr_count);
    if (stand_in_ != UINT32_MAX) info.RefPicSetStCurrBefore[0] = static_cast<std::uint8_t>(surfaces_[stand_in_].slot); // Every slice is intra.
    VkVideoDecodeH265PictureInfoKHR decode{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR};
    decode.pStdPictureInfo = &info; decode.sliceSegmentCount = picture.slice_count; decode.pSliceSegmentOffsets = slice_offsets_;
    return Record(work, handle, bytes, *parameters, wait, &decode, chains, &setup_info, frame);
}
DecodeStatus VulkanVideoDecoder::Record(const Work& work, SurfaceHandle handle, std::uint32_t bytes, Parameters& parameters, std::uint64_t wait,
                                        const void* codec_picture, const void* const* codec_references, const void* codec_setup,
                                        core::VideoFrameDescriptor& frame) noexcept {
    const auto& vk = device_->Functions();
    auto& surface = surfaces_[handle.id]; const auto commands = surface.commands;
    const int slot = FreeSlot();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    auto result = vk.BeginCommandBuffer(commands, &begin);
    if (result != VK_SUCCESS) { (void)leases_.Cancel(handle); return Fail(result); }
    if (queries_) vk.CmdResetQueryPool(commands, queries_, handle.id, 1);
    // Earlier decodes' writes before this one reads them; the new picture's old contents are dropped.
    VkMemoryBarrier2 previous{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    previous.srcStageMask = previous.dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    previous.srcAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR; previous.dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    VkImageMemoryBarrier2 fresh[2]{LayerBarrier(dpb_.image[ImageOf(handle.id)], LayerOf(handle.id), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR),
                                  LayerBarrier(output_.image[ImageOf(handle.id)], LayerOf(handle.id), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR)};
    for (auto& b : fresh) { b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR; b.dstAccessMask = previous.dstAccessMask; }
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO}; dependency.memoryBarrierCount = 1; dependency.pMemoryBarriers = &previous;
    dependency.imageMemoryBarrierCount = coincide_ ? 1u : 2u; dependency.pImageMemoryBarriers = fresh;
    vk.CmdPipelineBarrier2(commands, &dependency);
    const VkExtent2D coded{options_.width, options_.height};
    VkVideoPictureResourceInfoKHR resources[17]{};
    VkVideoReferenceSlotInfoKHR references[17]{};
    const std::uint32_t count = stand_in_ != UINT32_MAX ? 1 : work.reference_count; // At most the stand-in when the picture has none.
    for (std::uint32_t i = 0; i <= count; ++i) {
        const auto id = i == count ? handle.id : stand_in_ != UINT32_MAX ? stand_in_ : work.references[i].id;
        resources[i].sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR; resources[i].codedExtent = coded;
        resources[i].baseArrayLayer = LayerOf(id); resources[i].imageViewBinding = dpb_.view[ImageOf(id)];
        references[i].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR; references[i].pNext = i < count && stand_in_ == UINT32_MAX ? codec_references[i] : codec_setup;
        references[i].slotIndex = i < count ? surfaces_[id].slot : -1; // -1: bound now, given its slot by the decode.
        references[i].pPictureResource = &resources[i];
    }
    VkVideoReferenceSlotInfoKHR setup = references[count]; setup.slotIndex = slot;
    VkVideoBeginCodingInfoKHR coding{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
    coding.videoSession = session_; coding.videoSessionParameters = parameters.object; coding.referenceSlotCount = count + 1; coding.pReferenceSlots = references;
    vk.CmdBeginVideoCodingKHR(commands, &coding);
    if (reset_) {
        VkVideoCodingControlInfoKHR control{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR}; control.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
        vk.CmdControlVideoCodingKHR(commands, &control);
    }
    VkVideoDecodeInfoKHR decode{VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR}; decode.pNext = codec_picture;
    decode.srcBuffer = bitstream_; decode.srcBufferOffset = handle.id * bitstream_stride_; decode.srcBufferRange = bytes;
    decode.dstPictureResource = resources[count];
    if (!coincide_) decode.dstPictureResource.imageViewBinding = output_.view[ImageOf(handle.id)];
    decode.pSetupReferenceSlot = &setup; decode.referenceSlotCount = count; decode.pReferenceSlots = count ? references : nullptr;
    if (queries_) vk.CmdBeginQuery(commands, queries_, handle.id, 0);
    vk.CmdDecodeVideoKHR(commands, &decode);
    if (queries_) vk.CmdEndQuery(commands, queries_, handle.id);
    VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR}; vk.CmdEndVideoCodingKHR(commands, &end);
    result = vk.EndCommandBuffer(commands);
    if (result != VK_SUCCESS) { (void)leases_.Cancel(handle); return Fail(result); }
    const auto value = decode_value_ + 1;
    VkSemaphoreSubmitInfo waits{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, signals{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waits.semaphore = consumed_; waits.value = wait; waits.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signals.semaphore = decoded_; signals.value = value; signals.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo list{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}; list.commandBuffer = commands;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = wait ? 1u : 0u; submit.pWaitSemaphoreInfos = &waits; submit.commandBufferInfoCount = 1; submit.pCommandBufferInfos = &list;
    submit.signalSemaphoreInfoCount = 1; submit.pSignalSemaphoreInfos = &signals;
    result = vk.QueueSubmit2(device_->DecodeQueue(), 1, &submit, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return Fail(result);
    decode_value_ = value; reset_ = false; parameters.used = surface.value = value;
    // With an output image of its own nobody but the decoder touches the reference: the next picture need not wait for the reader.
    (void)leases_.Submitted(handle, value, work.retain, !work.display || !coincide_);
    for (std::uint32_t i = 0; i < work.reference_count; ++i) (void)leases_.ReferenceUsed(work.references[i], value);
    if (stand_in_ != UINT32_MAX) (void)leases_.ReferenceUsed({stand_in_, surfaces_[stand_in_].generation}, value);
    if (keeping_) { keeping_ = false; FreeReference(kept_); }
    surface.generation = handle.generation;
    surface.slot = work.retain ? static_cast<std::int8_t>(slot) : std::int8_t{-1};
    if (work.retain) slots_used_ |= 1u << slot;
    frame = {};
    frame.pts_100ns = work.packet->pts_100ns; frame.duration_100ns = work.packet->duration_100ns; frame.ready_fence_value = value; frame.ready_fence_id = 1;
    frame.surface_id = handle.id; frame.surface_generation = handle.generation; frame.playback_epoch = epoch_; frame.color_metadata_id = work.color;
    frame.coded_width = options_.width; frame.coded_height = options_.height;
    frame.crop_left = work.left; frame.crop_top = work.top; frame.crop_right = work.right; frame.crop_bottom = work.bottom;
    frame.format = options_.ten_bit ? core::VideoSurfaceFormat::P010 : core::VideoSurfaceFormat::Nv12;
    frame.flags = work.display ? core::VideoFrameFlags::None : core::VideoFrameFlags::NoDisplay;
    return DecodeStatus::Submitted;
}
bool VulkanVideoDecoder::ReleaseReference(SurfaceHandle handle) noexcept {
    if (!prepared_ || !leases_.Valid(handle) || surfaces_[handle.id].slot < 0 || (keeping_ && kept_.id == handle.id)) return false;
    if (device_->NeedsStandInReference() && slots_used_ == 1u << surfaces_[handle.id].slot) { kept_ = handle; keeping_ = true; return true; }
    FreeReference(handle); return true;
}
void VulkanVideoDecoder::FreeReference(SurfaceHandle handle) noexcept {
    auto& surface = surfaces_[handle.id];
    (void)leases_.ReleaseReference(handle);
    slots_used_ &= ~(1u << surface.slot); surface.slot = -1;
}
void VulkanVideoDecoder::Restart(std::uint32_t epoch) noexcept {
    epoch_ = epoch;
    if (!keeping_) reset_ = true; // A reset would make the kept picture's slot inactive.
}
bool VulkanVideoDecoder::Discard(const core::VideoFrameDescriptor& frame) noexcept {
    return prepared_ && leases_.Return({frame.surface_id, frame.surface_generation}, 0);
}
DecodeStatus VulkanVideoDecoder::BeginReadback(const core::VideoFrameDescriptor& frame, std::uint32_t& index) noexcept {
    if (!prepared_ || faulted_) return DecodeStatus::Failed;
    if (!leases_.Valid({frame.surface_id, frame.surface_generation}) || frame.crop_right > options_.width || frame.crop_bottom > options_.height ||
        frame.crop_left >= frame.crop_right || frame.crop_top >= frame.crop_bottom) return DecodeStatus::InvalidArgument;
    index = 0;
    while (index < options_.readbacks && readbacks_[index].active) ++index;
    if (index == options_.readbacks) return DecodeStatus::WouldBlock;
    auto& r = readbacks_[index]; const auto& vk = device_->Functions(); const auto commands = r.commands;
    r.surface = frame.surface_id;
    r.width = static_cast<std::uint32_t>(frame.crop_right - frame.crop_left); r.height = static_cast<std::uint32_t>(frame.crop_bottom - frame.crop_top);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    auto result = vk.BeginCommandBuffer(commands, &begin);
    if (result != VK_SUCCESS) return Fail(result);
    const auto image = (coincide_ ? dpb_ : output_).image[ImageOf(frame.surface_id)]; const auto layer = LayerOf(frame.surface_id);
    const auto layout = coincide_ ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
    auto barrier = LayerBarrier(image, layer, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT; barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO}; dependency.imageMemoryBarrierCount = 1; dependency.pImageMemoryBarriers = &barrier;
    vk.CmdPipelineBarrier2(commands, &dependency);
    const std::uint32_t row = Align(options_.width, 64), sample = options_.ten_bit ? 2 : 1;
    VkBufferImageCopy regions[2]{};
    for (unsigned plane = 0; plane < 2; ++plane) {
        auto& c = regions[plane]; const std::uint32_t half = plane ? 2 : 1;
        c.bufferOffset = index * readback_stride_ + (plane ? VkDeviceSize{row} * sample * options_.height : 0);
        c.bufferRowLength = row / half; c.imageSubresource = {static_cast<VkImageAspectFlags>(plane ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT), 0, layer, 1};
        c.imageOffset = {static_cast<std::int32_t>(frame.crop_left / half), static_cast<std::int32_t>(frame.crop_top / half), 0};
        c.imageExtent = {(r.width + half - 1) / half, (r.height + half - 1) / half, 1};
    }
    vk.CmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_, 2, regions);
    std::swap(barrier.oldLayout, barrier.newLayout);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT; barrier.srcAccessMask = 0; barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; barrier.dstAccessMask = 0;
    VkMemoryBarrier2 host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2}; host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT; host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT; host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    dependency.memoryBarrierCount = 1; dependency.pMemoryBarriers = &host;
    vk.CmdPipelineBarrier2(commands, &dependency);
    result = vk.EndCommandBuffer(commands);
    if (result != VK_SUCCESS) return Fail(result);
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = decoded_; wait.value = frame.ready_fence_value; wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signal.semaphore = consumed_; signal.value = consumer_value_ + 1; signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo list{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}; list.commandBuffer = commands;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2}; submit.waitSemaphoreInfoCount = submit.commandBufferInfoCount = submit.signalSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &wait; submit.pCommandBufferInfos = &list; submit.pSignalSemaphoreInfos = &signal;
    result = vk.QueueSubmit2(device_->CopyQueue(), 1, &submit, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return Fail(result);
    r.value = ++consumer_value_; r.active = true;
    r.status = queries_ ? 1u : 0u;
    (void)leases_.Return({frame.surface_id, frame.surface_generation}, r.value);
    return DecodeStatus::Submitted;
}
// Status 1 (not fetched) becomes 0 (decoded) or 2 (the driver reported an error). Its decode has completed.
void VulkanVideoDecoder::FetchStatus(Readback& r) noexcept {
    if (r.status != 1) return;
    VkQueryResultStatusKHR status = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
    const auto result = device_->Functions().GetQueryPoolResults(device_->Device(), queries_, r.surface, 1, sizeof(status), &status, sizeof(status),
                                                                 VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    r.status = result == VK_SUCCESS && status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR ? 0u : 2u;
}
DecodeStatus VulkanVideoDecoder::FinishReadback(std::uint32_t index, std::uint64_t timeout_ns, PictureView& view) noexcept {
    if (!prepared_ || index >= options_.readbacks || !readbacks_[index].active) return DecodeStatus::InvalidArgument;
    auto& r = readbacks_[index]; const auto& vk = device_->Functions();
    VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO}; wait.semaphoreCount = 1; wait.pSemaphores = &consumed_; wait.pValues = &r.value;
    auto result = vk.WaitSemaphores(device_->Device(), &wait, timeout_ns);
    if (result == VK_TIMEOUT) return DecodeStatus::WouldBlock;
    if (result != VK_SUCCESS) return Fail(result);
    const auto offset = index * readback_stride_;
    if (!readback_memory_.coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE}; range.memory = readback_memory_.object; range.offset = offset; range.size = readback_stride_;
        result = vk.InvalidateMappedMemoryRanges(device_->Device(), 1, &range);
        if (result != VK_SUCCESS) return Fail(result);
    }
    FetchStatus(r);
    if (r.status == 2) return DecodeStatus::Failed;
    const std::uint32_t pitch = Align(options_.width, 64) * (options_.ten_bit ? 2 : 1);
    view.planes[0] = readback_memory_.mapped + offset; view.planes[1] = view.planes[0] + std::size_t{pitch} * options_.height;
    view.pitch = pitch; view.width = r.width; view.height = r.height; view.ten_bit = options_.ten_bit;
    return DecodeStatus::Ready;
}
void VulkanVideoDecoder::ReleaseReadback(std::uint32_t index) noexcept { if (readbacks_ && index < options_.readbacks) readbacks_[index].active = false; }
void VulkanVideoDecoder::Close() noexcept {
    if (device_) {
        const auto& vk = device_->Functions(); const auto device = device_->Device();
        if (device) (void)vk.DeviceWaitIdle(device);
        if (parameters_) for (std::uint32_t i = 0; i < kParameterSets; ++i) if (parameters_[i].object) vk.DestroyVideoSessionParametersKHR(device, parameters_[i].object, nullptr);
        if (session_) vk.DestroyVideoSessionKHR(device, session_, nullptr);
        for (std::uint32_t i = 0; i < session_memories_; ++i) vk.FreeMemory(device, session_memory_[i], nullptr);
        for (auto* images : {&dpb_, &output_}) {
            for (std::uint32_t i = 0; i < kMaxSurfaces; ++i) {
                if (images->view[i]) vk.DestroyImageView(device, images->view[i], nullptr);
                if (images->image[i]) vk.DestroyImage(device, images->image[i], nullptr);
                if (images->memory[i]) vk.FreeMemory(device, images->memory[i], nullptr);
            }
            *images = {};
        }
        for (auto* buffer : {&bitstream_, &readback_}) { if (*buffer) vk.DestroyBuffer(device, *buffer, nullptr); *buffer = VK_NULL_HANDLE; }
        for (auto* memory : {&bitstream_memory_, &readback_memory_}) { if (memory->object) vk.FreeMemory(device, memory->object, nullptr); *memory = {}; } // Freeing unmaps.
        for (auto* semaphore : {&decoded_, &consumed_}) { if (*semaphore) vk.DestroySemaphore(device, *semaphore, nullptr); *semaphore = VK_NULL_HANDLE; }
        for (auto* pool : {&decode_pool_, &copy_pool_}) { if (*pool) vk.DestroyCommandPool(device, *pool, nullptr); *pool = VK_NULL_HANDLE; }
        if (queries_) vk.DestroyQueryPool(device, queries_, nullptr);
    }
    session_ = VK_NULL_HANDLE; queries_ = VK_NULL_HANDLE; session_memories_ = 0; device_ = nullptr;
    surfaces_ = nullptr; readbacks_ = nullptr; parameters_ = nullptr; leases_.Forget();
    decode_value_ = consumer_value_ = 0; slots_used_ = 0; prepared_ = faulted_ = keeping_ = false; stand_in_ = UINT32_MAX; reset_ = true;
}
}
