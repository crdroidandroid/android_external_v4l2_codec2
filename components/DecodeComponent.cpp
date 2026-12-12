// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define ATRACE_TAG ATRACE_TAG_VIDEO
#define LOG_TAG "DecodeComponent"

#include <v4l2_codec2/components/DecodeComponent.h>

#include <algorithm>
#include <android/hardware/graphics/common/1.0/types.h>
#include <inttypes.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <sys/mman.h>

#include <cstring>
#include <memory>
#include <optional>

#include <C2.h>
#include <C2AllocatorGralloc.h>
#include <C2PlatformSupport.h>
#include <unistd.h>
#include <Codec2Mapper.h>
#include <SimpleC2Interface.h>
#include <base/bind.h>
#include <base/callback_helpers.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <cutils/properties.h>
#include <log/log.h>
#include <gr_priv_handle.h>
#include <media/stagefright/foundation/ColorUtils.h>
#include <qdMetaData.h>
#include <utils/Trace.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/H264NalParser.h>
#include <v4l2_codec2/common/HEVCNalParser.h>
#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/components/VideoFramePool.h>

namespace android {
namespace {

using android::hardware::graphics::common::V1_0::BufferUsage;

// Mask against 30 bits to avoid (undefined) wraparound on signed integer.
int32_t frameIndexToBitstreamId(c2_cntr64_t frameIndex) {
    return static_cast<int32_t>(frameIndex.peeku() & 0x3FFFFFFF);
}

std::optional<Rect> parseH264PictureCrop(const C2ConstLinearBlock& input) {
    C2ReadView view = input.map().get();
    if (view.error() != C2_OK) return std::nullopt;
    H264NalParser parser(view.data(), view.capacity());
    if (!parser.locateSPS()) return std::nullopt;
    H264NalParser::PictureCrop crop;
    if (!parser.findPictureCrop(&crop)) return std::nullopt;
    ALOGV("Parsed picture crop from SPS: (%u,%u) %ux%u", crop.left, crop.top, crop.width,
          crop.height);
    return Rect(crop.left, crop.top, crop.left + crop.width, crop.top + crop.height);
}

// Reads the colour description of an MPEG-2 sequence display extension
// (ISO/IEC 13818-2 6.2.2.4). MPEG-2 has no full range flag: video is limited.
// The picture_structure of an MPEG-2 access unit holding a single picture:
// 1 top field, 2 bottom field, 3 frame; 0 when it holds no picture or more.
int mpeg2PictureStructure(const C2ConstLinearBlock& input) {
    C2ReadView view = input.map().get();
    if (view.error() != C2_OK) return 0;
    const uint8_t* p = view.data();
    const size_t size = view.capacity();
    int pictures = 0;
    int structure = 0;
    for (size_t i = 0; i + 7 <= size; i++) {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) continue;
        if (p[i + 3] == 0x00) {
            if (++pictures > 1) return 0;
        } else if (p[i + 3] == 0xB5 && (p[i + 4] >> 4) == 8 && pictures == 1) {
            // picture_coding_extension: picture_structure ends its third byte.
            structure = p[i + 6] & 3;
        }
        i += 2;
    }
    return pictures == 1 ? structure : 0;
}

bool parseMpeg2ColorAspects(const C2ConstLinearBlock& input,
                            C2StreamColorAspectsInfo::input* codedAspects) {
    C2ReadView view = input.map().get();
    if (view.error() != C2_OK) return false;
    const uint8_t* p = view.data();
    const size_t size = view.capacity();
    for (size_t i = 0; i + 8 <= size; i++) {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) continue;
        // A picture comes after the sequence header and its extensions.
        if (p[i + 3] == 0x00) return false;
        // extension_start_code, sequence_display_extension_id (2)
        if (p[i + 3] != 0xB5 || (p[i + 4] >> 4) != 2) continue;
        if (!(p[i + 4] & 1)) return false;  // colour_description
        ColorAspects colorAspects;
        ColorUtils::convertIsoColorAspectsToCodecAspects(p[i + 5], p[i + 6], p[i + 7],
                                                         /*fullRange=*/false, colorAspects);
        if (!C2Mapper::map(colorAspects.mPrimaries, &codedAspects->primaries)) {
            codedAspects->primaries = C2Color::PRIMARIES_UNSPECIFIED;
        }
        if (!C2Mapper::map(colorAspects.mRange, &codedAspects->range)) {
            codedAspects->range = C2Color::RANGE_UNSPECIFIED;
        }
        if (!C2Mapper::map(colorAspects.mMatrixCoeffs, &codedAspects->matrix)) {
            codedAspects->matrix = C2Color::MATRIX_UNSPECIFIED;
        }
        if (!C2Mapper::map(colorAspects.mTransfer, &codedAspects->transfer)) {
            codedAspects->transfer = C2Color::TRANSFER_UNSPECIFIED;
        }
        ALOGV("MPEG-2 colour description: P %u T %u M %u", p[i + 5], p[i + 6], p[i + 7]);
        return true;
    }
    return false;
}

// Reads the color config of a VP9 key frame's uncompressed header (VP9
// bitstream spec 6.2): only the matrix (color_space) and the range are coded.
bool parseVp9ColorAspects(const C2ConstLinearBlock& input,
                          C2StreamColorAspectsInfo::input* codedAspects) {
    C2ReadView view = input.map().get();
    if (view.error() != C2_OK || view.capacity() < 4) return false;
    const uint8_t* data = view.data();
    const size_t size = view.capacity();
    size_t bit = 0;
    auto read = [&](int n) -> int {
        int v = 0;
        for (int i = 0; i < n; ++i, ++bit) {
            if (bit / 8 >= size) return -1;
            v = (v << 1) | ((data[bit / 8] >> (7 - bit % 8)) & 1);
        }
        return v;
    };
    if (read(2) != 2) return false;  // frame_marker
    const int profileLow = read(1);
    const int profile = (read(1) << 1) | profileLow;
    if (profile == 3) read(1);
    if (read(1) != 0) return false;  // show_existing_frame
    if (read(1) != 0) return false;  // frame_type: only key frames
    read(2);                         // show_frame, error_resilient_mode
    if (read(8) != 0x49 || read(8) != 0x83 || read(8) != 0x42) return false;
    if (profile >= 2) read(1);  // ten_or_twelve_bit
    const int colorSpace = read(3);
    if (colorSpace < 0) return false;
    constexpr int kCsRgb = 7;
    const int colorRange = colorSpace == kCsRgb ? 1 : read(1);
    if (colorRange < 0) return false;

    C2Color::matrix_t matrix = C2Color::MATRIX_UNSPECIFIED;
    switch (colorSpace) {
    case 1:  // CS_BT_601
    case 3:  // CS_SMPTE_170
        matrix = C2Color::MATRIX_BT601;
        break;
    case 2:  // CS_BT_709
        matrix = C2Color::MATRIX_BT709;
        break;
    case 4:  // CS_SMPTE_240
        matrix = C2Color::MATRIX_240M;
        break;
    case 5:  // CS_BT_2020
        matrix = C2Color::MATRIX_BT2020;
        break;
    default:  // CS_UNKNOWN, reserved, RGB
        break;
    }
    codedAspects->range = colorRange ? C2Color::RANGE_FULL : C2Color::RANGE_LIMITED;
    codedAspects->primaries = C2Color::PRIMARIES_UNSPECIFIED;
    codedAspects->transfer = C2Color::TRANSFER_UNSPECIFIED;
    codedAspects->matrix = matrix;
    ALOGV("VP9 color config: color_space %d range %d", colorSpace, colorRange);
    return true;
}

bool parseCodedColorAspects(const C2ConstLinearBlock& input, std::optional<VideoCodec> codec,
                            C2StreamColorAspectsInfo::input* codedAspects) {
    C2ReadView view = input.map().get();
    NalParser::ColorAspects aspects;
    std::unique_ptr<NalParser> parser;
    if (codec == VideoCodec::H264) {
        parser = std::make_unique<H264NalParser>(view.data(), view.capacity());
    } else if (codec == VideoCodec::HEVC) {
        parser = std::make_unique<HEVCNalParser>(view.data(), view.capacity());
    } else {
        ALOGV("Unsupported codec for finding color aspects");
        return false;
    }

    if (!parser->locateSPS()) {
        ALOGV("Couldn't find SPS");
        return false;
    }

    if (!parser->findCodedColorAspects(&aspects)) {
        ALOGV("Couldn't find color description in SPS");
        return false;
    }

    // Convert ISO color aspects to ColorUtils::ColorAspects.
    ColorAspects colorAspects;
    ColorUtils::convertIsoColorAspectsToCodecAspects(
            aspects.primaries, aspects.transfer, aspects.coeffs, aspects.fullRange, colorAspects);
    ALOGV("Parsed ColorAspects from bitstream: (R:%d, P:%d, M:%d, T:%d)", colorAspects.mRange,
          colorAspects.mPrimaries, colorAspects.mMatrixCoeffs, colorAspects.mTransfer);

    // Map ColorUtils::ColorAspects to C2StreamColorAspectsInfo::input parameter.
    if (!C2Mapper::map(colorAspects.mPrimaries, &codedAspects->primaries)) {
        codedAspects->primaries = C2Color::PRIMARIES_UNSPECIFIED;
    }
    if (!C2Mapper::map(colorAspects.mRange, &codedAspects->range)) {
        codedAspects->range = C2Color::RANGE_UNSPECIFIED;
    }
    if (!C2Mapper::map(colorAspects.mMatrixCoeffs, &codedAspects->matrix)) {
        codedAspects->matrix = C2Color::MATRIX_UNSPECIFIED;
    }
    if (!C2Mapper::map(colorAspects.mTransfer, &codedAspects->transfer)) {
        codedAspects->transfer = C2Color::TRANSFER_UNSPECIFIED;
    }

    return true;
}

bool hdrStaticEqual(const C2HdrStaticMetadataStruct& a, const C2HdrStaticMetadataStruct& b) {
    const auto& m = a.mastering;
    const auto& n = b.mastering;
    return m.red.x == n.red.x && m.red.y == n.red.y && m.green.x == n.green.x &&
           m.green.y == n.green.y && m.blue.x == n.blue.x && m.blue.y == n.blue.y &&
           m.white.x == n.white.x && m.white.y == n.white.y &&
           m.maxLuminance == n.maxLuminance && m.minLuminance == n.minLuminance &&
           a.maxCll == b.maxCll && a.maxFall == b.maxFall;
}

// Overlays the values a mastering display / light level SEI carries on |info|.
// As with the QCOM decoders, the stream wins over the container field by field,
// and a zero in the stream keeps the value it had.
void mergeHdrSei(const HEVCNalParser::HdrSei& sei, C2HdrStaticMetadataStruct* info) {
    auto pick = [](float coded, float* value) {
        if (coded != 0.0f) *value = coded;
    };
    if (sei.hasMasteringDisplay) {
        // HEVC (D.3.28) lists the primaries as green, blue, red. Take them in
        // that order as the QCOM decoders and CTS do, even when a stream put
        // them in another order.
        constexpr int green = 0;
        constexpr int blue = 1;
        constexpr int red = 2;
        constexpr float kChromaUnit = 0.00002f;
        constexpr float kLuminanceUnit = 0.0001f;
        auto& m = info->mastering;
        pick(sei.primariesX[red] * kChromaUnit, &m.red.x);
        pick(sei.primariesY[red] * kChromaUnit, &m.red.y);
        pick(sei.primariesX[green] * kChromaUnit, &m.green.x);
        pick(sei.primariesY[green] * kChromaUnit, &m.green.y);
        pick(sei.primariesX[blue] * kChromaUnit, &m.blue.x);
        pick(sei.primariesY[blue] * kChromaUnit, &m.blue.y);
        pick(sei.whitePointX * kChromaUnit, &m.white.x);
        pick(sei.whitePointY * kChromaUnit, &m.white.y);
        pick(sei.maxLuminance * kLuminanceUnit, &m.maxLuminance);
        pick(sei.minLuminance * kLuminanceUnit, &m.minLuminance);
    }
    if (sei.hasContentLightLevel) {
        pick(sei.maxContentLightLevel, &info->maxCll);
        pick(sei.maxPicAverageLightLevel, &info->maxFall);
    }
}

bool isWorkDone(const C2Work& work) {
    const int32_t bitstreamId = frameIndexToBitstreamId(work.input.ordinal.frameIndex);

    // Exception: EOS work should be processed by reportEOSWork().
    // Always return false here no matter the work is actually done.
    if (work.input.flags & C2FrameData::FLAG_END_OF_STREAM) return false;

    // Work is done when all conditions meet:
    // 1. mDecoder has released the work's input buffer.
    // 2. mDecoder has returned the work's output buffer in normal case,
    //    or the input buffer is CSD, or we decide to drop the frame.
    bool inputReleased = (work.input.buffers.front() == nullptr);
    bool outputReturned = !work.worklets.front()->output.buffers.empty();
    bool ignoreOutput = (work.input.flags & C2FrameData::FLAG_CODEC_CONFIG) ||
                        (work.worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME);
    ALOGV("work(%d): inputReleased: %d, outputReturned: %d, ignoreOutput: %d", bitstreamId,
          inputReleased, outputReturned, ignoreOutput);
    return inputReleased && (outputReturned || ignoreOutput);
}

bool isNoShowFrameWork(const C2Work& work, const C2WorkOrdinalStruct& currOrdinal) {
    // We consider Work contains no-show frame when all conditions meet:
    // 1. Work's ordinal is smaller than current ordinal.
    // 2. Work's output buffer is not returned.
    // 3. Work is not EOS, CSD, or marked with dropped frame.
    bool smallOrdinal = (work.input.ordinal.timestamp < currOrdinal.timestamp) &&
                        (work.input.ordinal.frameIndex < currOrdinal.frameIndex);
    bool outputReturned = !work.worklets.front()->output.buffers.empty();
    bool specialWork = (work.input.flags & C2FrameData::FLAG_END_OF_STREAM) ||
                       (work.input.flags & C2FrameData::FLAG_CODEC_CONFIG) ||
                       (work.worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME);
    return smallOrdinal && !outputReturned && !specialWork;
}

// Marks the buffer's frame as two woven fields (or not) in its gralloc
// metadata, where the display looks for it and deinterlaces the layer.
void setGrallocInterlaced(const C2ConstGraphicBlock& block, bool interlaced) {
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(block.handle());
    if (handle == nullptr) return;
    if (private_handle_t::validate(handle) == 0) {
        const int fd = reinterpret_cast<const private_handle_t*>(handle)->fd_metadata;
        // Map the metadata here: addresses in the handle belong to whichever
        // process mapped it.
        const size_t size = getMetaDataSize();
        void* base = fd >= 0 ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
                             : MAP_FAILED;
        if (base != MAP_FAILED) {
            int32_t flag = interlaced ? 1 : 0;
            if (setMetaDataVa(static_cast<MetaData_t*>(base), PP_PARAM_INTERLACED, &flag) != 0) {
                ALOGW("Failed to set the interlace flag of the frame");
            }
            munmap(base, size);
        }
    }
    native_handle_delete(handle);
}

}  // namespace

DecodeComponent::DecodeComponent(uint32_t debugStreamId, const std::string& name, c2_node_id_t id,
                                 const std::shared_ptr<DecodeInterface>& intfImpl)
      : mDebugStreamId(debugStreamId),
        mIntfImpl(intfImpl),
        mIntf(std::make_shared<SimpleInterface<DecodeInterface>>(name.c_str(), id, mIntfImpl)) {
    ALOGV("%s(%s)", __func__, name.c_str());
    mIsSecure = name.find(".secure") != std::string::npos;
    mDecoderHdrMetadata = mIsSecure || property_get_bool(kDecoderHdrMetadataProp, false);
}

DecodeComponent::~DecodeComponent() {
    ALOGV("%s()", __func__);
    if (mDecoderThread.IsRunning() && !mDecoderTaskRunner->RunsTasksInCurrentSequence()) {
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::releaseTask, mWeakThis));
        mDecoderThread.Stop();
    }
    ALOGV("%s() done", __func__);
}

c2_status_t DecodeComponent::start() {
    ALOGV("%s()", __func__);
    std::lock_guard<std::mutex> lock(mStartStopLock);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::STOPPED) {
        ALOGE("Could not start at %s state", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    // MPEG-2 always, and interlaced H.264, decode to UBWC, which is copied
    // to linear for clients that read frames. Set the copy up beforehand:
    // the first frame would otherwise come seconds late.
    if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::MPEG2) {
        UbwcConverter::Warm(/*wait=*/true);
    } else if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::H264) {
        UbwcConverter::Warm(/*wait=*/false);
    }

    if (!mDecoderThread.Start()) {
        ALOGE("Decoder thread failed to start.");
        return C2_CORRUPTED;
    }
    mDecoderTaskRunner = mDecoderThread.task_runner();
    mReportedPictureSize = ui::Size();
    mWeakThis = mWeakThisFactory.GetWeakPtr();

    c2_status_t status = C2_CORRUPTED;
    ::base::WaitableEvent done;
    mDecoderTaskRunner->PostTask(
            FROM_HERE, ::base::BindOnce(&DecodeComponent::startTask, mWeakThis,
                                        ::base::Unretained(&status), ::base::Unretained(&done)));
    done.Wait();

    if (status == C2_OK) mComponentState.store(ComponentState::RUNNING);
    return status;
}

std::unique_ptr<VideoFramePool> DecodeComponent::getVideoFramePool(const ui::Size& size,
                                                                   HalPixelFormat pixelFormat,
                                                                   size_t numBuffers) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    auto sharedThis = weak_from_this().lock();
    if (sharedThis == nullptr) {
        ALOGE("%s(): DecodeComponent instance is destroyed.", __func__);
        return nullptr;
    }

    // (b/157113946): Prevent malicious dynamic resolution change exhausts system memory.
    constexpr int kMaximumSupportedArea = 4096 * 4096;
    if (getArea(size).value_or(INT_MAX) > kMaximumSupportedArea) {
        ALOGE("The output size (%dx%d) is larger than supported size (4096x4096)", size.width,
              size.height);
        reportError(C2_BAD_VALUE);
        return nullptr;
    }

    // Get block pool ID configured from the client.
    auto poolId = mIntfImpl->getBlockPoolId();
    ALOGI("Using C2BlockPool ID = %" PRIu64 " for allocating output buffers", poolId);
    std::shared_ptr<C2BlockPool> blockPool;
    auto status = GetCodec2BlockPool(poolId, std::move(sharedThis), &blockPool);
    if (status != C2_OK) {
        ALOGE("Graphic block allocator is invalid: %d", status);
        reportError(status);
        return nullptr;
    }

    mOutputBlockPool = blockPool;
    // The client gets UBWC frames only if it could have asked for them.
    const bool ubwc =
            pixelFormat == HalPixelFormat::NV12_UBWC || pixelFormat == HalPixelFormat::TP10_UBWC;
    mUbwcTenBit = pixelFormat == HalPixelFormat::TP10_UBWC;
    mConvertUbwc = ubwc && !canUseCompressedOutput(mUbwcTenBit);
    if (mConvertUbwc) {
        ALOGI("UBWC-only stream for a client that reads frames: copying them to linear");
        if (!mUbwcConverter) mUbwcConverter = UbwcConverter::Get();
        if (!mUbwcConverter) {
            reportError(C2_OMITTED);
            return nullptr;
        }
        // The decoder's UBWC buffers come from a pool of our own; the
        // client's pool (a Surface's BufferQueue, or CCodec's) only provides
        // the linear copies it gets.
        if (!mUbwcBlockPool) {
            status = CreateCodec2BlockPool(C2PlatformAllocatorStore::GRALLOC,
                                           weak_from_this().lock(), &mUbwcBlockPool);
            if (status != C2_OK || !mUbwcBlockPool) {
                ALOGE("Cannot create the UBWC block pool: %d", status);
                reportError(status != C2_OK ? status : C2_CORRUPTED);
                return nullptr;
            }
        }
        blockPool = mUbwcBlockPool;
    }
    return VideoFramePool::Create(std::move(blockPool), numBuffers, size, pixelFormat, mIsSecure,
                                  mDecoderTaskRunner);
}

bool DecodeComponent::canUseCompressedOutput(bool tenBit) {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());
    static const bool kEnabled =
            property_get_bool("ro.vendor.v4l2_codec2.decoder.ubwc", true);
    if (!kEnabled || mIntfImpl->forceLinearOutput()) return false;
    // A client that reads the frames (ByteBuffer mode, ImageReader for YUV)
    // configures a YUV color format; a plain Surface gets the opaque one.
    if (mIntfImpl->getPixelFormat() != HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) return false;

    auto sharedThis = weak_from_this().lock();
    if (sharedThis == nullptr) return false;
    std::shared_ptr<C2BlockPool> blockPool;
    if (GetCodec2BlockPool(mIntfImpl->getBlockPoolId(), std::move(sharedThis), &blockPool) !=
                C2_OK ||
        !blockPool) {
        return false;
    }
    const C2Allocator::id_t allocator = blockPool->getAllocatorId();
    const bool toSurface = allocator == C2PlatformAllocatorStore::BUFFERQUEUE ||
                           allocator == C2PlatformAllocatorStore::IGBA;
    ALOGV("%s(): allocator %u -> %d", __func__, allocator, toSurface);
    if (!toSurface || !tenBit) return toSurface;

    // GLES cannot sample TP10 UBWC (SurfaceTexture fails in updateTexImage),
    // so 10-bit frames go UBWC only when the display composes the Surface,
    // and stay P010 for a Surface the GPU alone consumes.
    // ro.vendor.v4l2_codec2.decoder.ubwc_10bit forces UBWC.
    static const bool kForceUbwc10Bit =
            property_get_bool("ro.vendor.v4l2_codec2.decoder.ubwc_10bit", false);
    bool ubwc = kForceUbwc10Bit;
    if (!ubwc) {
        // Keep the last decision if no buffer can be dequeued now (the
        // previous frames may still hold them all).
        ubwc = surfaceIsComposed(*blockPool).value_or(mLastUbwc10Bit.value_or(false));
    }
    if (mLastUbwc10Bit != ubwc) {
        ALOGI("10-bit output for a Surface: %s%s", ubwc ? "TP10 UBWC" : "P010",
              kForceUbwc10Bit ? " (forced)" : "");
        mLastUbwc10Bit = ubwc;
    }
    return ubwc;
}

std::optional<bool> DecodeComponent::surfaceIsComposed(C2BlockPool& blockPool) {
    // The Surface does not report its consumer usage to the component (the
    // client adds composer and texture bits to what it passes in
    // C2StreamUsageTuning::output), but the producer merges it into the usage
    // of every buffer it allocates. SurfaceFlinger's consumer (SurfaceView,
    // BLASTBufferQueue) asks for COMPOSER_OVERLAY | GPU_TEXTURE, a
    // SurfaceTexture (GLConsumer) for GPU_TEXTURE alone. Dequeue a small
    // buffer to read it; it goes back to the Surface when released.
    uint64_t usage = static_cast<uint64_t>(BufferUsage::VIDEO_DECODER);
    if (mIsSecure) usage |= C2MemoryUsage::READ_PROTECTED;
    std::shared_ptr<C2GraphicBlock> block;
    const c2_status_t status = blockPool.fetchGraphicBlock(
            64, 64, HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, C2MemoryUsage(usage), &block);
    if (status != C2_OK || !block) {
        ALOGW("%s(): cannot dequeue a buffer (%d)", __func__, status);
        return std::nullopt;
    }
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(block->handle());
    if (handle == nullptr) return std::nullopt;
    std::optional<bool> composed;
    if (private_handle_t::validate(handle) == 0) {
        const uint64_t bufferUsage = reinterpret_cast<const private_handle_t*>(handle)->usage;
        const bool composer =
                (bufferUsage & static_cast<uint64_t>(BufferUsage::COMPOSER_OVERLAY)) != 0;
        const bool texture = (bufferUsage & static_cast<uint64_t>(BufferUsage::GPU_TEXTURE)) != 0;
        ALOGI("Surface buffer usage %#" PRIx64 " (composer %d, gpu texture %d)", bufferUsage,
              composer, texture);
        composed = composer;
    } else {
        ALOGW("%s(): not a gralloc buffer", __func__);
    }
    native_handle_delete(handle);
    return composed;
}

c2_status_t DecodeComponent::stop() {
    ALOGV("%s()", __func__);
    std::lock_guard<std::mutex> lock(mStartStopLock);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING && currentState != ComponentState::ERROR) {
        ALOGE("Could not stop at %s state", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    if (mDecoderThread.IsRunning()) {
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::stopTask, mWeakThis));
        mDecoderThread.Stop();
        mDecoderTaskRunner = nullptr;
    }

    mComponentState.store(ComponentState::STOPPED);
    return C2_OK;
}

void DecodeComponent::stopTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    reportAbandonedWorks();
    mIsDraining = false;
    mPendingSpsCrops.clear();
    mSpsCrop.reset();
    mPendingHdrStatic.clear();
    mSawInterlaced = false;
    mLastInterlaced = false;
    mLastUbwc10Bit.reset();
    mLastHdrStatic.reset();
    mCurrentHdrStatic.reset();
    mSeiHdr10Plus.clear();
    mLastCodedAspects.reset();
    mUbwcBlockPool.reset();
    mPendingField.reset();
    mLinearPool.reset();

    releaseTask();
}

c2_status_t DecodeComponent::reset() {
    ALOGV("%s()", __func__);
    auto currentState = mComponentState.load();

    if (currentState == ComponentState::STOPPED)
        return C2_OK;

    return stop();
}

c2_status_t DecodeComponent::release() {
    ALOGV("%s()", __func__);
    std::lock_guard<std::mutex> lock(mStartStopLock);

    if (mDecoderThread.IsRunning()) {
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::releaseTask, mWeakThis));
        mDecoderThread.Stop();
        mDecoderTaskRunner = nullptr;
    }

    mComponentState.store(ComponentState::RELEASED);
    return C2_OK;
}

void DecodeComponent::releaseTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    mWeakThisFactory.InvalidateWeakPtrs();
    mDecoder = nullptr;
}

c2_status_t DecodeComponent::setListener_vb(const std::shared_ptr<C2Component::Listener>& listener,
                                            c2_blocking_t mayBlock) {
    ALOGV("%s()", __func__);

    auto currentState = mComponentState.load();
    if (currentState == ComponentState::RELEASED ||
        (currentState == ComponentState::RUNNING && listener)) {
        ALOGE("Could not set listener at %s state", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }
    if (currentState == ComponentState::RUNNING && mayBlock != C2_MAY_BLOCK) {
        ALOGE("Could not set listener at %s state non-blocking",
              ComponentStateToString(currentState));
        return C2_BLOCKING;
    }

    // If the decoder thread is not running it's safe to update the listener directly.
    if (!mDecoderThread.IsRunning()) {
        mListener = listener;
        return C2_OK;
    }

    ::base::WaitableEvent done;
    mDecoderTaskRunner->PostTask(
            FROM_HERE, ::base::Bind(&DecodeComponent::setListenerTask, mWeakThis, listener, &done));
    done.Wait();
    return C2_OK;
}

void DecodeComponent::setListenerTask(const std::shared_ptr<Listener>& listener,
                                      ::base::WaitableEvent* done) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    mListener = listener;
    done->Signal();
}

c2_status_t DecodeComponent::queue_nb(std::list<std::unique_ptr<C2Work>>* const items) {
    ALOGV("%s()", __func__);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGE("Could not queue at state: %s", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    // HDR10+ metadata set with setParameters() belongs to the frame queued
    // right after it: hand it over with that work, as the framework does for
    // its own codecs.
    if (!items->empty()) {
        for (auto& info : mIntfImpl->takeClientHdrDynamicInfo()) {
            items->front()->input.configUpdate.push_back(std::move(info));
        }
    }

    while (!items->empty()) {
        if (ATRACE_ENABLED()) {
            const std::string atraceLabel = ::base::StringPrintf("#%u C2Work", mDebugStreamId);
            ATRACE_ASYNC_BEGIN(atraceLabel.c_str(),
                               items->front()->input.ordinal.frameIndex.peekull());
        }

        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::queueTask, mWeakThis,
                                                      std::move(items->front())));
        items->pop_front();
    }
    return C2_OK;
}

void DecodeComponent::queueTask(std::unique_ptr<C2Work> work) {
    ATRACE_CALL();
    ALOGV("%s(): flags=0x%x, index=%llu, timestamp=%llu", __func__, work->input.flags,
          work->input.ordinal.frameIndex.peekull(), work->input.ordinal.timestamp.peekull());
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (work->worklets.size() != 1u || work->input.buffers.size() > 1u) {
        ALOGE("Invalid work: worklets.size()=%zu, input.buffers.size()=%zu", work->worklets.size(),
              work->input.buffers.size());
        work->result = C2_CORRUPTED;
        reportWork(std::move(work));
        return;
    }

    work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    if (work->input.buffers.empty()) {
        // Client may queue a work with no input buffer for either it's EOS or empty CSD, otherwise
        // every work must have one input buffer.
        if ((work->input.flags & C2FrameData::FLAG_END_OF_STREAM) == 0 &&
            (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) == 0) {
            ALOGE("Invalid work: work with no input buffer should be EOS or CSD.");
            reportError(C2_BAD_VALUE);
            return;
        }

        // Emplace a nullptr to unify the check for work done.
        ALOGV("Got a work with no input buffer! Emplace a nullptr inside.");
        work->input.buffers.emplace_back(nullptr);
    }

    mPendingWorks.push(std::move(work));
    pumpPendingWorks();
}

void DecodeComponent::pumpPendingWorks() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGW("Could not pump C2Work at state: %s", ComponentStateToString(currentState));
        return;
    }

    while (!mPendingWorks.empty() && !mIsDraining) {
        std::unique_ptr<C2Work> pendingWork(std::move(mPendingWorks.front()));
        mPendingWorks.pop();

        const int32_t bitstreamId = frameIndexToBitstreamId(pendingWork->input.ordinal.frameIndex);
        const bool isCSDWork = pendingWork->input.flags & C2FrameData::FLAG_CODEC_CONFIG;
        const bool isEmptyWork = pendingWork->input.buffers.front() == nullptr;
        const bool isEOSWork = pendingWork->input.flags & C2FrameData::FLAG_END_OF_STREAM;
        const C2Work* work = pendingWork.get();
        ALOGV("Process C2Work bitstreamId=%d isCSDWork=%d, isEmptyWork=%d", bitstreamId, isCSDWork,
              isEmptyWork);

        auto res = mWorksAtDecoder.insert(std::make_pair(bitstreamId, std::move(pendingWork)));
        ALOGW_IF(!res.second, "We already inserted bitstreamId %d to decoder?", bitstreamId);

        if (!isEmptyWork) {
            if (isCSDWork) {
                processCSDWork(bitstreamId, work);
            } else {
                processWork(bitstreamId, work);
            }
        }

        if (isEOSWork) {
            flushPendingField();
            mDecoder->drain(::base::BindOnce(&DecodeComponent::onDrainDone, mWeakThis));
            mIsDraining = true;
        }

        // Directly report the empty CSD work as finished.
        if (isCSDWork && isEmptyWork) reportWorkIfFinished(bitstreamId);
    }
}

void DecodeComponent::processCSDWork(const int32_t bitstreamId, const C2Work* work) {
    // If input.buffers is not empty, the buffer should have meaningful content inside.
    C2ConstLinearBlock linearBlock = work->input.buffers.front()->data().linearBlocks().front();
    ALOG_ASSERT(linearBlock.size() > 0u, "Input buffer of work(%d) is empty.", bitstreamId);

    if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::MPEG2) {
        updateStreamColorAspects(linearBlock, work->input.ordinal.frameIndex.peeku());
    }
    if (mIntfImpl->getVideoCodec() == VideoCodec::VP9) {
        // The VP9 decoder does not support and does not need the Codec Specific Data (CSD):
        // https://www.webmproject.org/docs/container/#vp9-codec-feature-metadata-codecprivate.
        // The most of its content (profile, level, bit depth and chroma subsampling)
        // can be extracted directly from VP9 bitstream. Ignore CSD if it was passed.
        reportWorkIfFinished(bitstreamId);
        return;
    } else if (!mIsSecure && (mIntfImpl->getVideoCodec() == VideoCodec::H264 ||
                              mIntfImpl->getVideoCodec() == VideoCodec::HEVC)) {
        // Try to parse color aspects from bitstream for CSD work of non-secure H264 and HEVC
        // codecs. Secure input lives in content-protected memory the CPU cannot map.
        C2StreamColorAspectsInfo::input codedAspects = {0u};
        if (parseCodedColorAspects(linearBlock, mIntfImpl->getVideoCodec(), &codedAspects)) {
            std::vector<std::unique_ptr<C2SettingResult>> failures;
            c2_status_t status = mIntfImpl->config({&codedAspects}, C2_MAY_BLOCK, &failures);
            if (status != C2_OK) {
                ALOGE("Failed to config color aspects to interface: %d", status);
                reportError(status);
                return;
            }
            // Record current frame index, color aspects should be updated only for output
            // buffers whose frame indices are not less than this one.
            mPendingColorAspectsChange = true;
            mPendingColorAspectsChangeFrameIndex = work->input.ordinal.frameIndex.peeku();
        }
        if (mIntfImpl->getVideoCodec() == VideoCodec::HEVC) {
            parseHdrSei(linearBlock, work->input.ordinal.frameIndex.peeku());
        }
        if (mIntfImpl->getVideoCodec() == VideoCodec::H264) {
            std::optional<Rect> crop = parseH264PictureCrop(linearBlock);
            if (crop) {
                mPendingSpsCrops.emplace_back(work->input.ordinal.frameIndex.peeku(), *crop);
            }
        }
    }

    processWorkBuffer(bitstreamId, linearBlock);
}

void DecodeComponent::processWork(const int32_t bitstreamId, const C2Work* work) {
    // If input.buffers is not empty, the buffer should have meaningful content inside.
    C2ConstLinearBlock linearBlock = work->input.buffers.front()->data().linearBlocks().front();
    ALOG_ASSERT(linearBlock.size() > 0u, "Input buffer of work(%d) is empty.", bitstreamId);

    // H.264 streams may carry a new SPS in-band (an adaptive stream switching
    // resolution has no codec config work for it): its crop starts at this frame.
    if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::H264) {
        std::optional<Rect> crop = parseH264PictureCrop(linearBlock);
        if (crop) {
            mPendingSpsCrops.emplace_back(work->input.ordinal.frameIndex.peeku(), *crop);
        }
    }

    // VP9 codes its color config in every key frame header, MPEG-2 in the
    // sequence display extension that may follow any sequence header.
    if (!mIsSecure && (mIntfImpl->getVideoCodec() == VideoCodec::VP9 ||
                       mIntfImpl->getVideoCodec() == VideoCodec::MPEG2)) {
        updateStreamColorAspects(linearBlock, work->input.ordinal.frameIndex.peeku());
    }

    // HEVC carries HDR static info (and HDR10+) in SEI ahead of the slices.
    if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::HEVC) {
        parseHdrSei(linearBlock, work->input.ordinal.frameIndex.peeku());
    }

    // Venus takes a frame per input buffer: an MPEG-2 stream that comes one
    // field picture per access unit (as MPEG-TS extracts it) is decoded with
    // each field pair in one buffer, under the first field's work.
    if (!mIsSecure && mIntfImpl->getVideoCodec() == VideoCodec::MPEG2) {
        const int structure = mpeg2PictureStructure(linearBlock);
        if (mPendingField) {
            if ((structure == 1 || structure == 2) && structure != mPendingField->structure) {
                decodeFieldPair(bitstreamId, linearBlock);
                return;
            }
            flushPendingField();
        }
        if (structure == 1 || structure == 2) {
            updateFrameRate(work->input.ordinal.timestamp.peeku());
            mPendingField = PendingField{bitstreamId, linearBlock, structure};
            return;
        }
    }

    updateFrameRate(work->input.ordinal.timestamp.peeku());
    // Clients change priority and operating rate with setParameters(), which
    // configures the interface directly: pick up the changes per frame.
    mDecoder->setControls(mIntfImpl->getDecoderControls());
    processWorkBuffer(bitstreamId, linearBlock);
}

void DecodeComponent::flushPendingField() {
    if (!mPendingField) return;
    const PendingField field = std::move(*mPendingField);
    mPendingField.reset();
    mDecoder->setControls(mIntfImpl->getDecoderControls());
    processWorkBuffer(field.bitstreamId, field.block);
}

void DecodeComponent::decodeFieldPair(const int32_t bitstreamId,
                                      const C2ConstLinearBlock& second) {
    const PendingField first = std::move(*mPendingField);
    mPendingField.reset();
    if (!mLinearPool && GetCodec2BlockPool(C2BlockPool::BASIC_LINEAR, weak_from_this().lock(),
                                           &mLinearPool) != C2_OK) {
        mLinearPool.reset();
    }
    std::shared_ptr<C2LinearBlock> pair;
    const size_t size = first.block.size() + second.size();
    if (mLinearPool) {
        mLinearPool->fetchLinearBlock(
                size, C2MemoryUsage(C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE), &pair);
    }
    bool joined = false;
    if (pair) {
        C2ReadView a = first.block.map().get();
        C2ReadView b = second.map().get();
        C2WriteView dst = pair->map().get();
        if (a.error() == C2_OK && b.error() == C2_OK && dst.error() == C2_OK) {
            memcpy(dst.data(), a.data(), first.block.size());
            memcpy(dst.data() + first.block.size(), b.data(), second.size());
            joined = true;
        }
    }
    if (!joined) {
        ALOGW("Cannot join a field pair: decoding the fields one by one");
        mDecoder->setControls(mIntfImpl->getDecoderControls());
        processWorkBuffer(first.bitstreamId, first.block);
        processWorkBuffer(bitstreamId, second);
        return;
    }
    ALOGV("Field pair %d+%d: %zu bytes", first.bitstreamId, bitstreamId, size);
    mDecoder->setControls(mIntfImpl->getDecoderControls());
    processWorkBuffer(first.bitstreamId, pair->share(0, size, C2Fence()));

    // The second field's work is done: its picture comes out with the first.
    auto it = mWorksAtDecoder.find(bitstreamId);
    if (it == mWorksAtDecoder.end()) return;
    C2Work* secondWork = it->second.get();
    secondWork->input.buffers.front().reset();
    secondWork->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(
            secondWork->worklets.front()->output.flags | C2FrameData::FLAG_DROP_FRAME);
    reportWorkIfFinished(bitstreamId);
}

void DecodeComponent::updateStreamColorAspects(const C2ConstLinearBlock& input,
                                               uint64_t frameIndex) {
    C2StreamColorAspectsInfo::input codedAspects = {0u};
    const bool vp9 = mIntfImpl->getVideoCodec() == VideoCodec::VP9;
    if (!(vp9 ? parseVp9ColorAspects(input, &codedAspects)
              : parseMpeg2ColorAspects(input, &codedAspects))) {
        return;
    }
    if (mLastCodedAspects && mLastCodedAspects->range == codedAspects.range &&
        mLastCodedAspects->primaries == codedAspects.primaries &&
        mLastCodedAspects->transfer == codedAspects.transfer &&
        mLastCodedAspects->matrix == codedAspects.matrix) {
        return;
    }
    std::vector<std::unique_ptr<C2SettingResult>> failures;
    if (mIntfImpl->config({&codedAspects}, C2_MAY_BLOCK, &failures) == C2_OK) {
        mLastCodedAspects = codedAspects;
        mPendingColorAspectsChange = true;
        mPendingColorAspectsChangeFrameIndex = frameIndex;
    }
}

void DecodeComponent::parseHdrSei(const C2ConstLinearBlock& input, uint64_t frameIndex) {
    C2ReadView view = input.map().get();
    if (view.error() != C2_OK) return;
    HEVCNalParser parser(view.data(), view.capacity());
    HEVCNalParser::HdrSei sei;
    if (!parser.findHdrSei(&sei)) return;
    if (!sei.hdr10Plus.empty()) mSeiHdr10Plus[frameIndex] = std::move(sei.hdr10Plus);
    // The static part comes with the decoded frames instead.
    if (mDecoderHdrMetadata) return;
    std::optional<C2HdrStaticMetadataStruct> info = updateStreamHdrStatic(sei);
    if (info) mPendingHdrStatic.emplace_back(frameIndex, *info);
}

std::optional<C2HdrStaticMetadataStruct> DecodeComponent::updateStreamHdrStatic(
        const HEVCNalParser::HdrSei& sei) {
    if (!sei.hasMasteringDisplay && !sei.hasContentLightLevel) return std::nullopt;

    // Start from what the stream said before, else from the container.
    C2HdrStaticMetadataStruct info{};
    if (mLastHdrStatic) {
        info = *mLastHdrStatic;
    } else {
        mIntfImpl->getHdrStaticInfo(&info);
    }
    mergeHdrSei(sei, &info);
    if (mLastHdrStatic && hdrStaticEqual(info, *mLastHdrStatic)) return std::nullopt;

    ALOGV("Stream HDR10: R(%.4f,%.4f) G(%.4f,%.4f) B(%.4f,%.4f) W(%.4f,%.4f) "
          "lum %.4f-%.1f cll %.0f fall %.0f",
          info.mastering.red.x, info.mastering.red.y, info.mastering.green.x,
          info.mastering.green.y, info.mastering.blue.x, info.mastering.blue.y,
          info.mastering.white.x, info.mastering.white.y, info.mastering.minLuminance,
          info.mastering.maxLuminance, info.maxCll, info.maxFall);
    mLastHdrStatic = info;
    return info;
}

void DecodeComponent::attachHdrDynamicInfo(C2Work* work, C2Buffer* buffer) {
    const uint64_t frameIndex = work->input.ordinal.frameIndex.peeku();
    // Drop SEI metadata of frames that never came out (no-show, flushed).
    while (!mSeiHdr10Plus.empty() && mSeiHdr10Plus.begin()->first < frameIndex) {
        mSeiHdr10Plus.erase(mSeiHdr10Plus.begin());
    }

    // The stream's own HDR10+ SEI wins over what the client passed.
    std::shared_ptr<C2StreamHdrDynamicMetadataInfo::output> info;
    auto it = mSeiHdr10Plus.find(frameIndex);
    if (it != mSeiHdr10Plus.end()) {
        info = C2StreamHdrDynamicMetadataInfo::output::AllocShared(
                it->second.size(), 0u, C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40);
        if (info) memcpy(info->m.data, it->second.data(), it->second.size());
        mSeiHdr10Plus.erase(it);
    } else {
        for (const std::unique_ptr<C2Param>& param : work->input.configUpdate) {
            if (!param) continue;
            const uint8_t* data = nullptr;
            size_t size = 0;
            if (param->type() == C2StreamHdrDynamicMetadataInfo::input::PARAM_TYPE) {
                const auto* in = static_cast<const C2StreamHdrDynamicMetadataInfo::input*>(
                        param.get());
                if (in->m.type_ != C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40) continue;
                data = in->m.data;
                size = in->flexCount();
            } else if (param->type() == C2StreamHdr10PlusInfo::input::PARAM_TYPE) {
                const auto* in = static_cast<const C2StreamHdr10PlusInfo::input*>(param.get());
                data = in->m.value;
                size = in->flexCount();
            } else {
                continue;
            }
            if (size == 0) continue;
            info = C2StreamHdrDynamicMetadataInfo::output::AllocShared(
                    size, 0u, C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40);
            if (info) memcpy(info->m.data, data, size);
        }
    }
    if (!info) return;

    ALOGV("HDR10+ metadata (%zu bytes) on frame %" PRIu64, info->flexCount(), frameIndex);
    buffer->setInfo(info);
    work->worklets.front()->output.configUpdate.push_back(C2Param::Copy(*info));
}

void DecodeComponent::updateFrameRate(uint64_t timestampUs) {
    // Frames per measurement window. Decode order differs from display order with
    // B-frames, so the rate comes from the span of the window, not from neighbours.
    // The first window is short: until the rate is known the driver clocks for 30 fps.
    const uint32_t kWindow = mFrameRate == 0 ? 8 : 32;
    constexpr uint64_t kGapUs = 1000000;
    constexpr uint32_t kMinFps = 30;  // msm_vidc's default; never clock below it.
    constexpr uint32_t kMaxFps = 240;

    if (mRateCount == 0 || timestampUs + kGapUs < mRateMinTs || timestampUs > mRateMaxTs + kGapUs) {
        // First frame, a seek or a gap: start a new window.
        mRateMinTs = mRateMaxTs = timestampUs;
        mRateCount = 1;
        return;
    }
    mRateMinTs = std::min(mRateMinTs, timestampUs);
    mRateMaxTs = std::max(mRateMaxTs, timestampUs);
    if (++mRateCount < kWindow) return;

    const uint64_t span = mRateMaxTs - mRateMinTs;
    mRateCount = 0;
    if (span == 0) return;
    uint32_t fps = static_cast<uint32_t>(((kWindow - 1) * 1000000ull + span / 2) / span);
    fps = std::clamp(fps, kMinFps, kMaxFps);
    if (mFrameRate != 0 && fps + 2 > mFrameRate && fps < mFrameRate + 2) return;

    ALOGV("Input frame rate %u fps", fps);
    mFrameRate = fps;
    mDecoder->setFrameRate(fps);
}

void DecodeComponent::processWorkBuffer(const int32_t bitstreamId,
                                        const C2ConstLinearBlock& linearBlock) {
    std::unique_ptr<ConstBitstreamBuffer> buffer = std::make_unique<ConstBitstreamBuffer>(
            bitstreamId, linearBlock, linearBlock.offset(), linearBlock.size());
    if (!buffer) {
        reportError(C2_CORRUPTED);
        return;
    }
    mDecoder->decode(std::move(buffer),
                     ::base::BindOnce(&DecodeComponent::onDecodeDone, mWeakThis, bitstreamId));
}

void DecodeComponent::onDecodeDone(int32_t bitstreamId, VideoDecoder::DecodeStatus status) {
    ATRACE_CALL();
    ALOGV("%s(bitstreamId=%d, status=%s)", __func__, bitstreamId,
          VideoDecoder::DecodeStatusToString(status));
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    auto it = mWorksAtDecoder.find(bitstreamId);
    ALOG_ASSERT(it != mWorksAtDecoder.end());
    C2Work* work = it->second.get();

    switch (status) {
    case VideoDecoder::DecodeStatus::kAborted:
        work->input.buffers.front().reset();
        work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(
                work->worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME);
        mOutputBitstreamIds.push(bitstreamId);

        pumpReportWork();
        return;

    case VideoDecoder::DecodeStatus::kError:
        reportError(C2_CORRUPTED);
        return;

    case VideoDecoder::DecodeStatus::kOk:
        // Release the input buffer.
        work->input.buffers.front().reset();

        // CSD Work doesn't have output buffer, the corresponding onOutputFrameReady() won't be
        // called. Push the bitstreamId here.
        if (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG)
            mOutputBitstreamIds.push(bitstreamId);

        pumpReportWork();
        return;
    }
}

// A 10-bit (P010) frame for a client that asked for flexible 8-bit YUV: the
// framework won't convert across bit depths, so copy the top 8 bits of each
// sample into an 8-bit block. Returns nullopt for 8-bit frames.
std::optional<C2ConstGraphicBlock> DecodeComponent::convertTo8Bit(
        const C2ConstGraphicBlock& src) {
    if (!mOutputBlockPool) return std::nullopt;
    C2GraphicView srcView = src.map().get();
    if (srcView.error() != C2_OK) return std::nullopt;
    const C2PlanarLayout& sl = srcView.layout();
    if (sl.type != C2PlanarLayout::TYPE_YUV || sl.numPlanes < 3 ||
        sl.planes[C2PlanarLayout::PLANE_Y].allocatedDepth != 16) {
        return std::nullopt;
    }
    const C2Rect crop = src.crop();
    std::shared_ptr<C2GraphicBlock> dst;
    c2_status_t err = mOutputBlockPool->fetchGraphicBlock(
            crop.width, crop.height, HAL_PIXEL_FORMAT_YCBCR_420_888,
            C2MemoryUsage(C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE), &dst);
    if (err != C2_OK || !dst) {
        ALOGE("No 8-bit block for a 10-bit frame (%d)", err);
        return std::nullopt;
    }
    C2GraphicView dstView = dst->map().get();
    if (dstView.error() != C2_OK) return std::nullopt;
    const C2PlanarLayout& dl = dstView.layout();

    for (uint32_t p = 0; p < 3; p++) {
        const C2PlaneInfo& si = sl.planes[p];
        const C2PlaneInfo& di = dl.planes[p];
        const uint32_t w = crop.width / si.colSampling;
        const uint32_t h = crop.height / si.rowSampling;
        const uint8_t* s = srcView.data()[p] +
                           (ptrdiff_t)(crop.top / si.rowSampling) * si.rowInc +
                           (ptrdiff_t)(crop.left / si.colSampling) * si.colInc;
        uint8_t* d = dstView.data()[p];
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t* sr = s + (ptrdiff_t)y * si.rowInc;
            uint8_t* dr = d + (ptrdiff_t)y * di.rowInc;
            for (uint32_t x = 0; x < w; x++) {
                // P010 keeps the sample in the high bits of each 16-bit word.
                uint16_t v;
                memcpy(&v, sr + (ptrdiff_t)x * si.colInc, sizeof(v));
                dr[(ptrdiff_t)x * di.colInc] = (uint8_t)(v >> 8);
            }
        }
    }
    return dst->share(C2Rect(crop.width, crop.height), C2Fence());
}

std::optional<C2ConstGraphicBlock> DecodeComponent::convertFromUbwc(
        const C2ConstGraphicBlock& src, bool interlaced, bool bob) {
    if (!mOutputBlockPool || !mUbwcConverter) return std::nullopt;
    std::shared_ptr<C2GraphicBlock> dst;
    // A Surface may still hold its buffers for a while: wait up to a second.
    c2_status_t err = C2_OK;
    for (int i = 0; i < 200; i++) {
        err = mOutputBlockPool->fetchGraphicBlock(
                src.width(), src.height(), HAL_PIXEL_FORMAT_YCBCR_420_888,
                C2MemoryUsage(C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE), &dst);
        if (err != C2_BLOCKING && err != C2_TIMED_OUT) break;
        ::usleep(5000);
    }
    if (err != C2_OK || !dst) {
        ALOGE("No linear block for a UBWC frame (%d)", err);
        return std::nullopt;
    }
    // MediaCodec's placeholder for a detached output Surface takes RGBA
    // buffers and shows nothing: hand the block on without a copy.
    if (UbwcConverter::IsRgbTarget(*dst)) {
        ALOGW_IF(!mRgbTargetSeen, "RGB output Surface: frames are not copied to it");
        mRgbTargetSeen = true;
        return dst->share(src.crop(), C2Fence());
    }
    if (!mUbwcConverter->convert(src, mUbwcTenBit, interlaced, bob, *dst)) {
        ALOGE("Failed to copy a UBWC frame to linear");
        return std::nullopt;
    }
    return dst->share(src.crop(), C2Fence());
}

void DecodeComponent::onOutputFrameReady(std::unique_ptr<VideoFrame> frame) {
    ALOGV("%s(bitstreamId=%d)", __func__, frame->getBitstreamId());
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    const int32_t bitstreamId = frame->getBitstreamId();
    auto it = mWorksAtDecoder.find(bitstreamId);
    if (it == mWorksAtDecoder.end()) {
        ALOGE("Work with bitstreamId=%d not found, already abandoned?", bitstreamId);
        reportError(C2_CORRUPTED);
        return;
    }
    C2Work* work = it->second.get();

    // Use the crop of the SPS this frame was decoded with (H.264).
    const uint64_t frameIndex = work->input.ordinal.frameIndex.peeku();
    while (!mPendingSpsCrops.empty() && mPendingSpsCrops.front().first <= frameIndex) {
        mSpsCrop = mPendingSpsCrops.front().second;
        mPendingSpsCrops.pop_front();
    }
    if (mSpsCrop && mSpsCrop->right <= static_cast<int32_t>(frame->blockWidth()) &&
        mSpsCrop->bottom <= static_cast<int32_t>(frame->blockHeight()) &&
        !(frame->getVisibleRect() == *mSpsCrop)) {
        ALOGV("Frame %" PRIu64 ": SPS crop %s replaces %s", frameIndex,
              toString(*mSpsCrop).c_str(), toString(frame->getVisibleRect()).c_str());
        frame->setVisibleRect(*mSpsCrop);
    }

    // Tell the client when the picture size changes. In ByteBuffer mode CCodec
    // sizes its output buffers from the output format; without the update a
    // stream larger than the configured size never fits and the codec fails.
    const Rect& visibleRect = frame->getVisibleRect();
    if (visibleRect.width() != mReportedPictureSize.width ||
        visibleRect.height() != mReportedPictureSize.height) {
        mReportedPictureSize = ui::Size(visibleRect.width(), visibleRect.height());
        work->worklets.front()->output.configUpdate.push_back(
                std::make_unique<C2StreamPictureSizeInfo::output>(
                        0u, visibleRect.width(), visibleRect.height()));
    }

    // Metadata the decoder read from the stream for this frame.
    bool interlaced = frame->isInterlaced();
    if (frame->getHdrSei()) {
        std::optional<C2HdrStaticMetadataStruct> info = updateStreamHdrStatic(*frame->getHdrSei());
        if (info) mPendingHdrStatic.emplace_back(frameIndex, *info);
    }

    C2ConstGraphicBlock constBlock = std::move(frame)->getGraphicBlock();
    // qti-ext-dec-deinterlace: frames copied to linear are bob-deinterlaced
    // and go out progressive, as on the QCOM decoders. Surface frames keep the
    // interlace flag, and the display deinterlaces them.
    const bool bob = interlaced && mConvertUbwc && mIntfImpl->deinterlace();
    if (mConvertUbwc) {
        std::optional<C2ConstGraphicBlock> linear = convertFromUbwc(constBlock, interlaced, bob);
        if (!linear) {
            reportError(C2_CORRUPTED);
            return;
        }
        constBlock = std::move(*linear);
    }
    if (bob) interlaced = false;
    if (interlaced != mLastInterlaced) {
        ALOGI("Frame %" PRIu64 " is %s", frameIndex, interlaced ? "interlaced" : "progressive");
        mLastInterlaced = interlaced;
        mIntfImpl->setInterlaced(interlaced);
    }
    mSawInterlaced |= interlaced;
    if (mSawInterlaced) setGrallocInterlaced(constBlock, interlaced);
    if (mIntfImpl->getPixelFormat() == HAL_PIXEL_FORMAT_YCBCR_420_888) {
        std::optional<C2ConstGraphicBlock> converted = convertTo8Bit(constBlock);
        if (converted) constBlock = std::move(*converted);
    }
    std::shared_ptr<C2Buffer> buffer = C2Buffer::CreateGraphicBuffer(std::move(constBlock));
    if (mPendingColorAspectsChange &&
        work->input.ordinal.frameIndex.peeku() >= mPendingColorAspectsChangeFrameIndex) {
        mIntfImpl->queryColorAspects(&mCurrentColorAspects);
        mPendingColorAspectsChange = false;
    }
    if (mCurrentColorAspects) {
        buffer->setInfo(mCurrentColorAspects);
    }
    // HDR static info from the stream takes over from the container's, from
    // the frame whose SEI carried it.
    bool hdrStaticChanged = false;
    while (!mPendingHdrStatic.empty() && mPendingHdrStatic.front().first <= frameIndex) {
        auto info = std::make_shared<C2StreamHdrStaticInfo::output>(0u);
        info->mastering = mPendingHdrStatic.front().second.mastering;
        info->maxCll = mPendingHdrStatic.front().second.maxCll;
        info->maxFall = mPendingHdrStatic.front().second.maxFall;
        mCurrentHdrStatic = std::move(info);
        mPendingHdrStatic.pop_front();
        hdrStaticChanged = true;
    }
    if (mCurrentHdrStatic) {
        buffer->setInfo(mCurrentHdrStatic);
        if (hdrStaticChanged) {
            work->worklets.front()->output.configUpdate.push_back(
                    C2Param::Copy(*mCurrentHdrStatic));
        }
    }
    attachHdrDynamicInfo(work, buffer.get());
    work->worklets.front()->output.buffers.emplace_back(std::move(buffer));

    // Check no-show frame by timestamps for VP8/VP9 cases before reporting the current work.
    // In thumbnail mode the driver decodes the sync frames only; the works of
    // the frames it skips are finished the same way.
    if (mIntfImpl->getVideoCodec() == VideoCodec::VP8 ||
        mIntfImpl->getVideoCodec() == VideoCodec::VP9 || mThumbnailMode) {
        detectNoShowFrameWorksAndReportIfFinished(work->input.ordinal);
    }

    mOutputBitstreamIds.push(bitstreamId);
    pumpReportWork();
}

void DecodeComponent::detectNoShowFrameWorksAndReportIfFinished(
        const C2WorkOrdinalStruct& currOrdinal) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    std::vector<int32_t> noShowFrameBitstreamIds;
    for (auto& kv : mWorksAtDecoder) {
        const int32_t bitstreamId = kv.first;
        const C2Work* work = kv.second.get();

        // A work in mWorksAtDecoder would be considered to have no-show frame if there is no
        // corresponding output buffer returned while the one of the work with latter timestamp is
        // already returned. (VD is outputted in display order.)
        if (isNoShowFrameWork(*work, currOrdinal)) {
            work->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;

            // We need to call reportWorkIfFinished() for all detected no-show frame works. However,
            // we should do it after the detection loop since reportWorkIfFinished() may erase
            // entries in |mWorksAtDecoder|.
            noShowFrameBitstreamIds.push_back(bitstreamId);
            ALOGV("Detected no-show frame work index=%llu timestamp=%llu",
                  work->input.ordinal.frameIndex.peekull(),
                  work->input.ordinal.timestamp.peekull());
        }
    }

    // Try to report works with no-show frame.
    for (const int32_t bitstreamId : noShowFrameBitstreamIds) reportWorkIfFinished(bitstreamId);
}

void DecodeComponent::pumpReportWork() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    while (!mOutputBitstreamIds.empty()) {
        if (!reportWorkIfFinished(mOutputBitstreamIds.front())) break;
        mOutputBitstreamIds.pop();
    }
}

bool DecodeComponent::reportWorkIfFinished(int32_t bitstreamId) {
    ATRACE_CALL();
    ALOGV("%s(bitstreamId = %d)", __func__, bitstreamId);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    // EOS work will not be reported here. reportEOSWork() does it.
    if (mIsDraining && mWorksAtDecoder.size() == 1u) {
        ALOGV("work(bitstreamId = %d) is EOS Work.", bitstreamId);
        return false;
    }

    auto it = mWorksAtDecoder.find(bitstreamId);
    if (it == mWorksAtDecoder.end()) {
        ALOGI("work(bitstreamId = %d) is dropped, skip.", bitstreamId);
        return true;
    }

    if (!isWorkDone(*(it->second))) {
        ALOGV("work(bitstreamId = %d) is not done yet.", bitstreamId);
        return false;
    }

    std::unique_ptr<C2Work> work = std::move(it->second);
    mWorksAtDecoder.erase(it);

    work->result = C2_OK;
    work->workletsProcessed = static_cast<uint32_t>(work->worklets.size());
    // A work with neither flags nor output buffer would be treated as no-corresponding
    // output by C2 framework, and regain pipeline capacity immediately.
    if (work->worklets.front()->output.flags & C2FrameData::FLAG_DROP_FRAME)
        work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0);

    return reportWork(std::move(work));
}

bool DecodeComponent::reportEOSWork() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    const auto it =
            std::find_if(mWorksAtDecoder.begin(), mWorksAtDecoder.end(), [](const auto& kv) {
                return kv.second->input.flags & C2FrameData::FLAG_END_OF_STREAM;
            });
    if (it == mWorksAtDecoder.end()) {
        ALOGE("Failed to find EOS work.");
        return false;
    }

    std::unique_ptr<C2Work> eosWork(std::move(it->second));
    mWorksAtDecoder.erase(it);

    eosWork->result = C2_OK;
    eosWork->workletsProcessed = static_cast<uint32_t>(eosWork->worklets.size());
    eosWork->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
    if (!eosWork->input.buffers.empty()) eosWork->input.buffers.front().reset();

    if (!mWorksAtDecoder.empty()) {
        ALOGW("There are remaining works except EOS work. abandon them.");
        for (const auto& kv : mWorksAtDecoder) {
            ALOGW("bitstreamId(%d) => Work index=%llu, timestamp=%llu", kv.first,
                  kv.second->input.ordinal.frameIndex.peekull(),
                  kv.second->input.ordinal.timestamp.peekull());
        }
        reportAbandonedWorks();
    }

    return reportWork(std::move(eosWork));
}

bool DecodeComponent::reportWork(std::unique_ptr<C2Work> work) {
    ATRACE_CALL();
    ALOGV("%s(work=%llu)", __func__, work->input.ordinal.frameIndex.peekull());
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (!mListener) {
        ALOGE("mListener is nullptr, setListener_vb() not called?");
        return false;
    }

    if (ATRACE_ENABLED()) {
        const std::string atraceLabel = ::base::StringPrintf("#%u C2Work", mDebugStreamId);
        ATRACE_ASYNC_END(atraceLabel.c_str(), work->input.ordinal.frameIndex.peekull());
    }
    std::list<std::unique_ptr<C2Work>> finishedWorks;
    finishedWorks.emplace_back(std::move(work));
    mListener->onWorkDone_nb(weak_from_this(), std::move(finishedWorks));
    return true;
}

c2_status_t DecodeComponent::flush_sm(flush_mode_t mode,
                                      std::list<std::unique_ptr<C2Work>>* const /* flushedWork */) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGE("Could not flush at state: %s", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }
    if (mode != FLUSH_COMPONENT) {
        return C2_OMITTED;  // Tunneling is not supported by now
    }

    mDecoderTaskRunner->PostTask(FROM_HERE,
                                 ::base::BindOnce(&DecodeComponent::flushTask, mWeakThis));
    return C2_OK;
}

void DecodeComponent::flushTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    mPendingField.reset();
    mDecoder->flush();
    reportAbandonedWorks();

    // Pending EOS work will be abandoned here due to component flush if any.
    mIsDraining = false;
}

void DecodeComponent::reportAbandonedWorks() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    std::list<std::unique_ptr<C2Work>> abandonedWorks;
    while (!mPendingWorks.empty()) {
        abandonedWorks.emplace_back(std::move(mPendingWorks.front()));
        mPendingWorks.pop();
    }
    for (auto& kv : mWorksAtDecoder) {
        abandonedWorks.emplace_back(std::move(kv.second));
    }
    mWorksAtDecoder.clear();

    for (auto& work : abandonedWorks) {
        // TODO: correlate the definition of flushed work result to framework.
        work->result = C2_NOT_FOUND;
        // When the work is abandoned, buffer in input.buffers shall reset by component.
        if (!work->input.buffers.empty()) {
            work->input.buffers.front().reset();
        }

        if (ATRACE_ENABLED()) {
            const std::string atraceLabel = ::base::StringPrintf("#%u C2Work", mDebugStreamId);
            ATRACE_ASYNC_END(atraceLabel.c_str(), work->input.ordinal.frameIndex.peekull());
        }
    }
    if (!abandonedWorks.empty()) {
        if (!mListener) {
            ALOGE("mListener is nullptr, setListener_vb() not called?");
            return;
        }
        mListener->onWorkDone_nb(weak_from_this(), std::move(abandonedWorks));
    }
}

c2_status_t DecodeComponent::drain_nb(drain_mode_t mode) {
    ALOGV("%s(mode=%u)", __func__, mode);

    auto currentState = mComponentState.load();
    if (currentState != ComponentState::RUNNING) {
        ALOGE("Could not drain at state: %s", ComponentStateToString(currentState));
        return C2_BAD_STATE;
    }

    switch (mode) {
    case DRAIN_CHAIN:
        return C2_OMITTED;  // Tunneling is not supported.

    case DRAIN_COMPONENT_NO_EOS:
        return C2_OK;  // Do nothing special.

    case DRAIN_COMPONENT_WITH_EOS:
        mDecoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&DecodeComponent::drainTask, mWeakThis));
        return C2_OK;
    }
}

void DecodeComponent::drainTask() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (!mPendingWorks.empty()) {
        ALOGV("Set EOS flag at last queued work.");
        auto& flags = mPendingWorks.back()->input.flags;
        flags = static_cast<C2FrameData::flags_t>(flags | C2FrameData::FLAG_END_OF_STREAM);
        return;
    }

    if (!mWorksAtDecoder.empty()) {
        ALOGV("Drain the pending works at the decoder.");
        mDecoder->drain(::base::BindOnce(&DecodeComponent::onDrainDone, mWeakThis));
        mIsDraining = true;
    }
}

void DecodeComponent::onDrainDone(VideoDecoder::DecodeStatus status) {
    ALOGV("%s(status=%s)", __func__, VideoDecoder::DecodeStatusToString(status));
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    switch (status) {
    case VideoDecoder::DecodeStatus::kAborted:
        return;

    case VideoDecoder::DecodeStatus::kError:
        reportError(C2_CORRUPTED);
        return;

    case VideoDecoder::DecodeStatus::kOk:
        mIsDraining = false;
        if (!reportEOSWork()) {
            reportError(C2_CORRUPTED);
            return;
        }

        mDecoderTaskRunner->PostTask(
                FROM_HERE, ::base::BindOnce(&DecodeComponent::pumpPendingWorks, mWeakThis));
        return;
    }
}

void DecodeComponent::reportError(c2_status_t error) {
    ALOGE("%s(error=%u)", __func__, static_cast<uint32_t>(error));
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());

    if (mComponentState.load() == ComponentState::ERROR) return;
    mComponentState.store(ComponentState::ERROR);

    if (!mListener) {
        ALOGE("mListener is nullptr, setListener_vb() not called?");
        return;
    }
    mListener->onError_nb(weak_from_this(), static_cast<uint32_t>(error));
}

c2_status_t DecodeComponent::announce_nb(const std::vector<C2WorkOutline>& /* items */) {
    return C2_OMITTED;  // Tunneling is not supported by now
}

std::shared_ptr<C2ComponentInterface> DecodeComponent::intf() {
    return mIntf;
}

// static
const char* DecodeComponent::ComponentStateToString(ComponentState state) {
    switch (state) {
    case ComponentState::STOPPED:
        return "STOPPED";
    case ComponentState::RUNNING:
        return "RUNNING";
    case ComponentState::RELEASED:
        return "RELEASED";
    case ComponentState::ERROR:
        return "ERROR";
    }
}

}  // namespace android
