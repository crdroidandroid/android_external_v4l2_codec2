// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define ATRACE_TAG ATRACE_TAG_VIDEO
#define LOG_TAG "V4L2Decoder"

#include <cutils/properties.h>
#include <v4l2_codec2/v4l2/V4L2Decoder.h>

#include <errno.h>
#include <stdint.h>
#include <unistd.h>

#include <algorithm>
#include <vector>

#include <base/bind.h>
#include <base/files/scoped_file.h>
#include <base/memory/ptr_util.h>
#include <C2PlatformSupport.h>
#include <log/log.h>
#include <utils/Trace.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/Fourcc.h>
#include <v4l2_codec2/common/H264NalParser.h>
#include <v4l2_codec2/common/HEVCNalParser.h>
#include <v4l2_codec2/plugin_store/DmabufHelpers.h>

namespace android {

namespace {

// msm_vidc private control V4L2_CID_MPEG_VIDC_VIDEO_SECURE (V4L2_CID_MPEG_MSM_VIDC_BASE + 16)
constexpr uint32_t kV4L2CidVidcSecure = V4L2_CTRL_CLASS_MPEG | 0x2000 | 16;

// The errors msm_vidc refuses a session with when it has no room for one more
// (524 is the kernel's ENOTSUPP).
bool isOutOfResources(int err) {
    return err == 524 || err == EBUSY || err == ENOMEM;
}
// msm_vidc private control V4L2_CID_MPEG_VIDC_VIDEO_FRAME_RATE (V4L2_CID_MPEG_MSM_VIDC_BASE + 119),
// in Q16. msm_vidc sizes the core clock from it and assumes 30 fps until told.
constexpr uint32_t kV4L2CidVidcFrameRate = V4L2_CTRL_CLASS_MPEG | 0x2000 | 119;
// msm_vidc private V4L2_CID_MPEG_VIDC_VIDEO_PRIORITY (BASE + 52): 1 = realtime
// session (counted in admission control), 0 = best effort.
constexpr uint32_t kV4L2CidVidcPriority = V4L2_CTRL_CLASS_MPEG | 0x2000 | 52;
// msm_vidc private V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE (BASE + 53), Q16 fps.
// The clock is voted for max(frame rate, operating rate); INT_MAX means turbo.
constexpr uint32_t kV4L2CidVidcOperatingRate = V4L2_CTRL_CLASS_MPEG | 0x2000 | 53;
// msm_vidc private V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_MODE (BASE + 56) and
// LOWLATENCY_HINT (BASE + 133): single-stage work mode, no batching.
constexpr uint32_t kV4L2CidVidcLowLatencyMode = V4L2_CTRL_CLASS_MPEG | 0x2000 | 56;
constexpr uint32_t kV4L2CidVidcLowLatencyHint = V4L2_CTRL_CLASS_MPEG | 0x2000 | 133;
// More msm_vidc decoder controls (V4L2_CID_MPEG_MSM_VIDC_BASE + n).
constexpr uint32_t kV4L2CidVidcStreamFormat = V4L2_CTRL_CLASS_MPEG | 0x2000 | 2;
constexpr uint32_t kV4L2CidVidcDecodeOrder = V4L2_CTRL_CLASS_MPEG | 0x2000 | 3;
constexpr uint32_t kV4L2CidVidcSyncFrameDecode = V4L2_CTRL_CLASS_MPEG | 0x2000 | 15;
constexpr uint32_t kV4L2CidVidcConcealColor8Bit = V4L2_CTRL_CLASS_MPEG | 0x2000 | 109;
constexpr uint32_t kV4L2CidVidcConcealColor10Bit = V4L2_CTRL_CLASS_MPEG | 0x2000 | 110;
constexpr uint32_t kV4L2CidVidcHeifMode = V4L2_CTRL_CLASS_MPEG | 0x2000 | 134;
constexpr uint32_t kV4L2CidVidcDisableTimestampReorder = V4L2_CTRL_CLASS_MPEG | 0x2000 | 136;
// msm_vidc private V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA (V4L2_CID_MPEG_MSM_VIDC_BASE + 17):
// EXTRADATA_DEFAULT turns on the firmware's per-frame metadata.
constexpr uint32_t kV4L2CidVidcExtradata = V4L2_CTRL_CLASS_MPEG | 0x2000 | 17;
constexpr int32_t kVidcExtradataDefault = 1;
// V4L2_MPEG_VIDC_VIDEO_NAL_FORMAT_FOUR_BYTE_LENGTH
constexpr int32_t kVidcNalFormatFourByteLength = 4;
// Concealed macroblocks are painted black, as on the QCOM decoders
// (packed 0x0YYYUUVV-style conceal colors of the 8- and 10-bit pipes).
constexpr int32_t kDefaultConcealColor8Bit = 0x08020010;
constexpr int32_t kDefaultConcealColor10Bit = 0x20080040;
// The control's minimum and default: msm_vidc never votes below 30 fps.
constexpr int32_t kDefaultOperatingRateQ16 = 30 << 16;

// Q16 operating rate for msm_vidc. A negative rate, rates the 16.16 format
// cannot hold, and Short.MAX_VALUE (what apps pass for "as fast as possible")
// mean turbo, as with the QCOM codecs.
int32_t operatingRateToQ16(float fps) {
    constexpr float kTurboFps = 32767.0f;
    if (fps < 0.0f) return INT32_MAX;
    if (!(fps > 0.0f)) return kDefaultOperatingRateQ16;
    if (fps >= kTurboFps) return INT32_MAX;
    const double q16 = static_cast<double>(fps) * 65536.0;
    if (q16 >= static_cast<double>(INT32_MAX)) return INT32_MAX;
    return std::max(static_cast<int32_t>(q16), kDefaultOperatingRateQ16);
}

// msm_vidc UBWC capture formats (v4l2_fourcc('Q','1','2','8') / ('Q','1','2','A')):
// NV12 and 10-bit TP10 in Qualcomm's compressed tiled layout, one plane each.
// The display engine reads them directly and rotates them inline, which
// linear NV12/P010 cannot do at 4K60.
constexpr uint32_t kV4L2PixFmtNV12Ubwc = v4l2_fourcc('Q', '1', '2', '8');
constexpr uint32_t kV4L2PixFmtTP10Ubwc = v4l2_fourcc('Q', '1', '2', 'A');

bool isUbwcPixFmt(uint32_t pixfmt) {
    return pixfmt == kV4L2PixFmtNV12Ubwc || pixfmt == kV4L2PixFmtTP10Ubwc;
}

// The UBWC format with the bit depth of |pixfmt|.
uint32_t toUbwcPixFmt(uint32_t pixfmt) {
    if (isUbwcPixFmt(pixfmt)) return pixfmt;
    return pixfmt == V4L2_PIX_FMT_P010 ? kV4L2PixFmtTP10Ubwc : kV4L2PixFmtNV12Ubwc;
}

// The linear format with the bit depth of |pixfmt|.
uint32_t toLinearPixFmt(uint32_t pixfmt) {
    if (pixfmt == kV4L2PixFmtTP10Ubwc) return V4L2_PIX_FMT_P010;
    if (pixfmt == kV4L2PixFmtNV12Ubwc) return V4L2_PIX_FMT_NV12;
    return pixfmt;
}

// Extra buffers for transmitting in the whole video pipeline.
constexpr size_t kNumExtraOutputBuffers = 4;
// Extra buffers with UBWC output, where the driver holds the reference frames.
constexpr size_t kNumExtraUbwcOutputBuffers = 2;

bool waitForDRC(const C2ConstLinearBlock& input, std::optional<VideoCodec> codec) {
    C2ReadView view = input.map().get();
    const uint8_t* pos = view.data();
    // frame type takes the (2) position in first byte of VP9  uncompressed header
    const uint8_t kVP9FrameTypeMask = 0x4;
    // frame type takes the (0) position in first byte of VP8 uncompressed header
    const uint8_t kVP8FrameTypeMask = 0x1;

    switch (*codec) {
    case VideoCodec::H264: {
        H264NalParser parser(view.data(), view.capacity());
        return parser.locateIDR();
    }
    case VideoCodec::HEVC: {
        HEVCNalParser parser(view.data(), view.capacity());
        return parser.locateIDR();
    }
    // For VP8 and VP9 it is assumed that the input buffer contains a single
    // frame that is not fragmented.
    case VideoCodec::VP9:
        // 0 - key frame; 1 - interframe
        return ((pos[0] & kVP9FrameTypeMask) == 0);
    case VideoCodec::VP8:
        // 0 - key frame; 1 - interframe;
        return ((pos[0] & kVP8FrameTypeMask) == 0);
    case VideoCodec::AV1:
        // This is not easily checked and is not breaking to ignore
        break;
    case VideoCodec::MPEG2: {
        // A sequence header (00 00 01 B3) starts a new stream configuration.
        const size_t size = view.capacity();
        for (size_t i = 0; i + 3 < size; ++i) {
            if (pos[i] == 0 && pos[i + 1] == 0 && pos[i + 2] == 1 && pos[i + 3] == 0xB3) {
                return true;
            }
        }
        break;
    }
    }

    return false;
}

}  // namespace

// static
std::unique_ptr<VideoDecoder> V4L2Decoder::Create(
        uint32_t debugStreamId, const VideoCodec& codec, const size_t inputBufferSize,
        const size_t minNumOutputBuffers, GetPoolCB getPoolCb, OutputCB outputCb, ErrorCB errorCb,
        scoped_refptr<::base::SequencedTaskRunner> taskRunner, bool isSecure,
        const DecoderControls& controls, CompressedOutputCB compressedOutputCb,
        bool* outOfResources) {
    std::unique_ptr<V4L2Decoder> decoder =
            ::base::WrapUnique<V4L2Decoder>(new V4L2Decoder(debugStreamId, taskRunner));
    if (!decoder->start(codec, inputBufferSize, minNumOutputBuffers, std::move(getPoolCb),
                        std::move(outputCb), std::move(errorCb), isSecure, controls,
                        std::move(compressedOutputCb))) {
        if (outOfResources) *outOfResources = decoder->mOutOfResources;
        return nullptr;
    }
    return decoder;
}

V4L2Decoder::V4L2Decoder(uint32_t debugStreamId,
                         scoped_refptr<::base::SequencedTaskRunner> taskRunner)
      : mDebugStreamId(debugStreamId), mTaskRunner(std::move(taskRunner)) {
    ALOGV("%s()", __func__);

    mWeakThis = mWeakThisFactory.GetWeakPtr();
}

V4L2Decoder::~V4L2Decoder() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mWeakThisFactory.InvalidateWeakPtrs();

    // Streamoff input and output queue.
    if (mOutputQueue) {
        mOutputQueue->streamoff();
        mOutputQueue->deallocateBuffers();
        mOutputQueue = nullptr;
    }
    if (mInputQueue) {
        mInputQueue->streamoff();
        mInputQueue->deallocateBuffers();
        mInputQueue = nullptr;
    }
    if (mDevice) {
        mDevice->stopPolling();
        mDevice = nullptr;
    }
    if (mInitialEosBuffer) {
        mInitialEosBuffer = nullptr;
    }
}

bool V4L2Decoder::start(const VideoCodec& codec, const size_t inputBufferSize,
                        const size_t minNumOutputBuffers, GetPoolCB getPoolCb, OutputCB outputCb,
                        ErrorCB errorCb, bool isSecure, const DecoderControls& controls,
                        CompressedOutputCB compressedOutputCb) {
    ATRACE_CALL();
    ALOGV("%s(codec=%s, inputBufferSize=%zu, minNumOutputBuffers=%zu)", __func__,
          VideoCodecToString(codec), inputBufferSize, minNumOutputBuffers);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mMinNumOutputBuffers = minNumOutputBuffers;
    mGetPoolCb = std::move(getPoolCb);
    mCompressedOutputCb = std::move(compressedOutputCb);
    mOutputCb = std::move(outputCb);
    mErrorCb = std::move(errorCb);
    mCodec = codec;
    mIsSecure = isSecure;
    mMpeg2Headers.clear();

    if (mState == State::Error) {
        ALOGE("Ignore due to error state.");
        return false;
    }

    mDevice = V4L2Device::create(mDebugStreamId);

    const uint32_t inputPixelFormat = V4L2Device::videoCodecToPixFmt(codec);
    if (!mDevice->open(V4L2Device::Type::kDecoder, inputPixelFormat)) {
        // msm_vidc fails the open itself over its total session limit.
        const int err = errno;
        mOutOfResources = isOutOfResources(err);
        ALOGE("Failed to open device for %s: errno %d", VideoCodecToString(codec), err);
        return false;
    }

    if (!mDevice->hasCapabilities(V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING)) {
        ALOGE("Device does not have VIDEO_M2M_MPLANE and STREAMING capabilities.");
        return false;
    }

    // A secure session is decided when the driver opens its firmware session, on the first
    // S_FMT of the bitstream queue, so the control has to be set before any format.
    if (mIsSecure) {
        struct v4l2_control ctrl = {.id = kV4L2CidVidcSecure, .value = 1};
        if (mDevice->ioctl(VIDIOC_S_CTRL, &ctrl) != 0) {
            // msm_vidc refuses a secure session over its secure instance limit
            // with ENOTSUPP (524): that is a resource shortage, not a fault.
            const int err = errno;
            mOutOfResources = isOutOfResources(err);
            ALOGE("Failed to enable secure mode (VIDIOC_S_CTRL %#x): errno %d",
                  kV4L2CidVidcSecure, err);
            return false;
        }
    }

    // Session controls go in before the formats: msm_vidc checks the load of
    // realtime sessions when the bitstream format is set.
    if (!controls.realtime) setVidcCtrl(kV4L2CidVidcPriority, 0, "priority");
    if (controls.operatingRate != 0.0f) applyOperatingRate(controls.operatingRate);
    if (controls.lowLatency) applyLowLatency(true);
    setVidcCtrl(kV4L2CidVidcConcealColor8Bit,
                property_get_int32("ro.vendor.v4l2_codec2.decoder.conceal_color_8bit",
                                   kDefaultConcealColor8Bit),
                "conceal color 8-bit");
    setVidcCtrl(kV4L2CidVidcConcealColor10Bit,
                property_get_int32("ro.vendor.v4l2_codec2.decoder.conceal_color_10bit",
                                   kDefaultConcealColor10Bit),
                "conceal color 10-bit");
    if (controls.heif) setVidcCtrl(kV4L2CidVidcHeifMode, 1, "HEIF mode");
    if (controls.nalLength4) {
        setVidcCtrl(kV4L2CidVidcStreamFormat, kVidcNalFormatFourByteLength, "NAL length format");
    }
    // Thumbnails decode the sync frames only, in decode order.
    if (controls.decodeOrder || controls.thumbnail) {
        setVidcCtrl(kV4L2CidVidcDecodeOrder, 1, "decode order");
        setVidcCtrl(kV4L2CidVidcDisableTimestampReorder, 1, "timestamp reorder off");
    } else if (!controls.timestampReorder) {
        setVidcCtrl(kV4L2CidVidcDisableTimestampReorder, 1, "timestamp reorder off");
    }
    if (controls.thumbnail) setVidcCtrl(kV4L2CidVidcSyncFrameDecode, 1, "sync frame decode");
    mControls = controls;

    // Per-frame metadata from the firmware, where userspace cannot get it:
    // the field order of H.264 and MPEG-2 frames (both may be interlaced),
    // and the HDR10 SEI of secure HEVC, whose bitstream is not readable.
    // The property takes the HDR10 SEI from the driver for clear streams
    // too, to check this path against the bitstream parser.
    const bool wantField = codec == VideoCodec::H264 || codec == VideoCodec::MPEG2;
    const bool wantHdr = codec == VideoCodec::HEVC &&
                         (mIsSecure || property_get_bool(kDecoderHdrMetadataProp, false));
    mFrameMetadata = false;
    mHdrMetadata = false;
    if (wantField || wantHdr) {
        mFrameMetadata = setVidcCtrl(kV4L2CidVidcExtradata, kVidcExtradataDefault, "metadata");
        mHdrMetadata = mFrameMetadata && wantHdr;
    }

    if (!tryV4L2DecoderCmd(false)) {
        ALOGE("Device does not support flushing (V4L2_DEC_CMD_STOP)");
        return false;
    }

    // Subscribe to the resolution change event.
    struct v4l2_event_subscription sub;
    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_SOURCE_CHANGE;
    if (mDevice->ioctl(VIDIOC_SUBSCRIBE_EVENT, &sub) != 0) {
        ALOGE("ioctl() failed: VIDIOC_SUBSCRIBE_EVENT: V4L2_EVENT_SOURCE_CHANGE");
        return false;
    }

    // Create Input/Output V4L2Queue, and setup input queue.
    mInputQueue = mDevice->getQueue(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    mOutputQueue = mDevice->getQueue(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    if (!mInputQueue || !mOutputQueue) {
        ALOGE("Failed to create V4L2 queue.");
        return false;
    }
    // msm_vidc checks its session, load and per-codec limits when the formats
    // are set and the queues start (the VP9 session limit at the bitstream
    // S_FMT): being refused there is a resource shortage too.
    if (!setupInputFormat(inputPixelFormat, inputBufferSize)) {
        const int err = errno;
        mOutOfResources = isOutOfResources(err);
        ALOGE("Failed to setup input format: errno %d", err);
        return false;
    }
    if (!setupInitialOutput()) {
        const int err = errno;
        mOutOfResources = isOutOfResources(err);
        ALOGE("Unable to setup initial output: errno %d", err);
        return false;
    }

    if (!mDevice->startPolling(mTaskRunner,
                               ::base::BindRepeating(&V4L2Decoder::serviceDeviceTask, mWeakThis),
                               ::base::BindRepeating(&V4L2Decoder::onError, mWeakThis))) {
        ALOGE("Failed to start polling V4L2 device.");
        return false;
    }

    setState(State::Idle);
    return true;
}

bool V4L2Decoder::setupInputFormat(const uint32_t inputPixelFormat, const size_t inputBufferSize) {
    ALOGV("%s(inputPixelFormat=%u, inputBufferSize=%zu)", __func__, inputPixelFormat,
          inputBufferSize);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    // Check if the format is supported.
    std::vector<uint32_t> formats =
            mDevice->enumerateSupportedPixelformats(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    if (std::find(formats.begin(), formats.end(), inputPixelFormat) == formats.end()) {
        ALOGE("Input codec s not supported by device.");
        return false;
    }

    // Setup the input format.
    auto format = mInputQueue->setFormat(inputPixelFormat, ui::Size(), inputBufferSize, 0);
    if (!format) {
        ALOGE("Failed to call IOCTL to set input format.");
        return false;
    }
    ALOG_ASSERT(format->fmt.pix_mp.pixelformat == inputPixelFormat);
    mInputBufferSize = format->fmt.pix_mp.plane_fmt[0].sizeimage;

    if (mInputQueue->allocateBuffers(kNumInputBuffers, V4L2_MEMORY_DMABUF) == 0) {
        ALOGE("Failed to allocate input buffer.");
        return false;
    }
    if (!mInputQueue->streamon()) {
        ALOGE("Failed to streamon input queue.");
        return false;
    }
    return true;
}

bool V4L2Decoder::setupInitialOutput() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!setupMinimalOutputFormat()) {
        ALOGE("Failed to set minimal resolution for initial output buffers");
        return false;
    }

    if (!startOutputQueue(1, V4L2_MEMORY_DMABUF, false)) {
        ALOGE("Failed to start initialy output queue");
        return false;
    }

    // A secure session maps only secure buffers (msm_vidc refuses a non-secure
    // CAPTURE buffer and fails the session), so this one has to be protected too.
    uint32_t eosUsage = GraphicBuffer::USAGE_HW_VIDEO_ENCODER;
    if (mIsSecure) eosUsage |= GraphicBuffer::USAGE_PROTECTED;
    // Sized like the output format: a UBWC buffer is larger than a linear one.
    const std::optional<struct v4l2_format> outFormat = getFormatInfo();
    HalPixelFormat eosFormat = HalPixelFormat::YCBCR_420_888;
    if (outFormat && outFormat->fmt.pix_mp.pixelformat == kV4L2PixFmtNV12Ubwc) {
        eosFormat = HalPixelFormat::NV12_UBWC;
    } else if (outFormat && outFormat->fmt.pix_mp.pixelformat == kV4L2PixFmtTP10Ubwc) {
        eosFormat = HalPixelFormat::TP10_UBWC;
    }
    mInitialEosBuffer =
            new GraphicBuffer(mCodedSize.getWidth(), mCodedSize.getHeight(),
                              static_cast<PixelFormat>(eosFormat), eosUsage,
                              "V4L2DecodeComponent");

    if (mInitialEosBuffer->initCheck() != NO_ERROR) {
        return false;
    }

    return queueInitialEosBuffer();
}

bool V4L2Decoder::queueInitialEosBuffer() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    std::optional<V4L2WritableBufferRef> eosBuffer = mOutputQueue->getFreeBuffer();
    if (!eosBuffer) {
        ALOGE("Failed to acquire initial EOS buffer");
        return false;
    }

    std::vector<int> fds;
    for (size_t i = 0; i < mInitialEosBuffer->handle->numFds; i++) {
        fds.push_back(mInitialEosBuffer->handle->data[i]);
    }

    if (!std::move(*eosBuffer).queueDMABuf(fds)) {
        ALOGE("Failed to queue initial EOS buffer");
        return false;
    }

    return true;
}

bool V4L2Decoder::setupMinimalOutputFormat() {
    ui::Size minResolution, maxResolution;

    for (const uint32_t& pixfmt :
         mDevice->enumerateSupportedPixelformats(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        if (std::find(kSupportedOutputFourccs.begin(), kSupportedOutputFourccs.end(), pixfmt) ==
            kSupportedOutputFourccs.end()) {
            ALOGD("Pixel format %s is not supported, skipping...", fourccToString(pixfmt).c_str());
            continue;
        }

        mDevice->getSupportedResolution(pixfmt, &minResolution, &maxResolution);
        if (minResolution.isEmpty()) {
            minResolution.set(128, 128);
        }

        if (mOutputQueue->setFormat(pixfmt, minResolution, 0) != std::nullopt) {
            return true;
        }
    }
    // A stream the driver decodes only into UBWC (MPEG-2) lists no linear
    // format.
    if (mOutputQueue->setFormat(kV4L2PixFmtNV12Ubwc, ui::Size(128, 128), 0) != std::nullopt) {
        ALOGI("Initial output in UBWC");
        return true;
    }

    ALOGE("Failed to find supported pixel format");
    return false;
}

bool V4L2Decoder::startOutputQueue(size_t minOutputBuffersCount, enum v4l2_memory memory,
                                   bool clientBuffers) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    const std::optional<struct v4l2_format> format = getFormatInfo();
    if (!format) {
        return false;
    }

    if (mOutputQueue->isStreaming()) {
        mOutputQueue->streamoff();
    }
    if (mOutputQueue->allocatedBuffersCount() > 0) {
        mOutputQueue->deallocateBuffers();
    }

    const ui::Size codedSize(format->fmt.pix_mp.width, format->fmt.pix_mp.height);
    uint32_t pixfmt = format->fmt.pix_mp.pixelformat;
    // The initial output (before the first resolution change) has no client
    // buffers and stays linear. After that, frames for a Surface go UBWC when
    // the component allows it; for 10-bit frames that depends on the Surface's
    // consumer.
    const bool tenBit = toLinearPixFmt(pixfmt) == V4L2_PIX_FMT_P010;
    const bool ubwc = clientBuffers && mCompressedOutputCb && mCompressedOutputCb.Run(tenBit);
    pixfmt = ubwc ? toUbwcPixFmt(pixfmt) : toLinearPixFmt(pixfmt);
    if (!setupOutputFormat(codedSize, pixfmt)) {
        // Some streams decode only into UBWC (interlaced H.264, MPEG-2); the
        // component then copies each frame to a linear one for the client.
        if (ubwc || !setupOutputFormat(codedSize, toUbwcPixFmt(pixfmt))) {
            return false;
        }
        ALOGI("Linear output unsupported for this stream, decoding to UBWC");
    }

    const std::optional<struct v4l2_format> adjustedFormat = getFormatInfo();
    // The minimum depends on the format: with UBWC the driver decodes into the
    // client buffers (no separate reference buffers) and keeps the reference
    // frames among them, so it asks for more, and a few more keep the display
    // fed while it holds them.
    std::optional<size_t> numOutputBuffers = getNumOutputBuffers();
    if (!adjustedFormat || !numOutputBuffers) {
        return false;
    }
    if (isUbwcPixFmt(adjustedFormat->fmt.pix_mp.pixelformat)) {
        *numOutputBuffers += kNumExtraUbwcOutputBuffers;
    }
    *numOutputBuffers = std::max(*numOutputBuffers, minOutputBuffersCount);
    mCodedSize.set(adjustedFormat->fmt.pix_mp.width, adjustedFormat->fmt.pix_mp.height);
    mVisibleRect = getVisibleRect(mCodedSize);

    ALOGI("Need %zu output buffers. coded size: %s, visible rect: %s", *numOutputBuffers,
          toString(mCodedSize).c_str(), toString(mVisibleRect).c_str());
    if (isEmpty(mCodedSize)) {
        ALOGE("Failed to get resolution from V4L2 driver.");
        return false;
    }

    mFrameAtDevice.clear();
    mBlockIdToV4L2Id.clear();
    while (!mReuseFrameQueue.empty()) {
        mReuseFrameQueue.pop();
    }

    const size_t adjustedNumOutputBuffers =
            mOutputQueue->allocateBuffers(*numOutputBuffers, memory);
    if (adjustedNumOutputBuffers == 0) {
        ALOGE("Failed to allocate output buffer.");
        return false;
    }

    ALOGV("Allocated %zu output buffers.", adjustedNumOutputBuffers);
    if (!mOutputQueue->streamon()) {
        ALOGE("Failed to streamon output queue.");
        return false;
    }

    return true;
}

void V4L2Decoder::decode(std::unique_ptr<ConstBitstreamBuffer> buffer, DecodeCB decodeCb) {
    ATRACE_CALL();
    ALOGV("%s(id=%d)", __func__, buffer->id);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mState == State::Error) {
        ALOGE("Ignore due to error state.");
        mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(std::move(decodeCb),
                                                          VideoDecoder::DecodeStatus::kError));
        return;
    }

    if (mState == State::Idle) {
        setState(State::Decoding);
    }

    // To determine if the DRC is pending, the access to the frame data is
    // required. It's not possible to access the frame directly for the secure
    // playback, so this check must be skipped. b/279834186
    if (!mIsSecure && mInitialEosBuffer && !mPendingDRC)
        mPendingDRC = waitForDRC(buffer->dmabuf, mCodec);

    mDecodeRequests.push(DecodeRequest(std::move(buffer), std::move(decodeCb)));
    pumpDecodeRequest();
}

void V4L2Decoder::drain(DecodeCB drainCb) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    switch (mState) {
    case State::Idle:
        ALOGV("Nothing need to drain, ignore.");
        mTaskRunner->PostTask(
                FROM_HERE, ::base::BindOnce(std::move(drainCb), VideoDecoder::DecodeStatus::kOk));
        return;

    case State::Decoding:
        mDecodeRequests.push(DecodeRequest(nullptr, std::move(drainCb)));
        pumpDecodeRequest();
        return;

    case State::Draining:
    case State::Error:
        ALOGE("Ignore due to wrong state: %s", StateToString(mState));
        mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(std::move(drainCb),
                                                          VideoDecoder::DecodeStatus::kError));
        return;
    }
}

void V4L2Decoder::pumpDecodeRequest() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mState != State::Decoding) return;

    while (!mDecodeRequests.empty()) {
        // Drain the decoder.
        if (mDecodeRequests.front().buffer == nullptr) {
            ALOGV("Get drain request.");
            // Send the flush command after all input buffers are dequeued. This makes
            // sure all previous resolution changes have been handled because the
            // driver must hold the input buffer that triggers resolution change. The
            // driver cannot decode data in it without new output buffers. If we send
            // the flush now and a queued input buffer triggers resolution change
            // later, the driver will send an output buffer that has
            // V4L2_BUF_FLAG_LAST. But some queued input buffer have not been decoded
            // yet. Also, V4L2VDA calls STREAMOFF and STREAMON after resolution
            // change. They implicitly send a V4L2_DEC_CMD_STOP and V4L2_DEC_CMD_START
            // to the decoder.
            if (mInputQueue->queuedBuffersCount() > 0) {
                ALOGV("Wait for all input buffers dequeued.");
                return;
            }

            // If output queue is not streaming, then device is unable to notify
            // whenever draining is finished. (EOS frame cannot be dequeued).
            // This is likely to happen in the event of that the first resolution
            // change event wasn't dequeued before the drain request.
            if (!mOutputQueue->isStreaming()) {
                ALOGV("Wait for output queue to start streaming");
                return;
            }

            auto request = std::move(mDecodeRequests.front());
            mDecodeRequests.pop();

            // There is one more case that EOS frame cannot be dequeued because
            // the first resolution change event wasn't dequeued before - output
            // queues on the host are not streaming but ARCVM has no knowledge about
            // it. Check if first resolution change event was received and if there
            // was no previously sent non-empty frame (other than SPS/PPS/EOS) that
            // may trigger config from host side.
            // Drain can only be finished if we are sure there was no stream = no
            // single frame in the stack.
            if (mInitialEosBuffer && !mPendingDRC) {
                ALOGV("Terminate drain, because there was no stream");
                mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(std::move(request.decodeCb),
                                                                  VideoDecoder::DecodeStatus::kOk));
                return;
            }

            if (!sendV4L2DecoderCmd(false)) {
                std::move(request.decodeCb).Run(VideoDecoder::DecodeStatus::kError);
                onError();
                return;
            }
            mDrainCb = std::move(request.decodeCb);
            setState(State::Draining);
            return;
        }

        if (needsInputCopy(*mDecodeRequests.front().buffer)) {
            if (!queueInputCopy()) return;
            continue;
        }

        auto dma_buf_id = getDmabufId(mDecodeRequests.front().buffer->dmabuf.handle()->data[0]);
        if (!dma_buf_id) {
            ALOGE("Failed to get dmabuf id");
            onError();
            return;
        }

        std::optional<V4L2WritableBufferRef> inputBuffer;
        size_t targetIndex = 0;

        // If there's an existing input buffer for this dma buffer, use it.
        for (; targetIndex < mNextInputBufferId; targetIndex++) {
            if (mLastDmaBufferId[targetIndex] == dma_buf_id) {
                break;
            }
        }

        if (targetIndex < kNumInputBuffers) {
            // If we didn't find a buffer and there is an unused buffer, use that one.
            if (targetIndex == mNextInputBufferId) {
                mNextInputBufferId++;
            }

            inputBuffer = mInputQueue->getFreeBuffer(targetIndex);
        }

        // If we didn't find a reusable/unused input buffer, clobber a free one.
        if (!inputBuffer) {
            inputBuffer = mInputQueue->getFreeBuffer();
        }

        // Pause if no free input buffer. We resume decoding after dequeueing input buffers.
        if (!inputBuffer) {
            ALOGV("There is no free input buffer.");
            return;
        }

        mLastDmaBufferId[inputBuffer->bufferId()] = *dma_buf_id;

        auto request = std::move(mDecodeRequests.front());
        mDecodeRequests.pop();

        const int32_t bitstreamId = request.buffer->id;
        ALOGV("QBUF to input queue, bitstreadId=%d", bitstreamId);
        inputBuffer->setTimeStamp({.tv_sec = bitstreamId});
        size_t planeSize = inputBuffer->getPlaneSize(0);
        if (request.buffer->size > planeSize) {
            ALOGE("The input size (%zu) is not enough, we need %zu", planeSize,
                  request.buffer->size);
            onError();
            return;
        }

        ALOGV("Set bytes_used=%zu, offset=%zu", request.buffer->offset + request.buffer->size,
              request.buffer->offset);
        inputBuffer->setPlaneDataOffset(0, request.buffer->offset);
        inputBuffer->setPlaneBytesUsed(0, request.buffer->offset + request.buffer->size);
        std::vector<int> fds;
        fds.push_back(std::move(request.buffer->dmabuf.handle()->data[0]));
        if (!std::move(*inputBuffer).queueDMABuf(fds)) {
            ALOGE("%s(): Failed to QBUF to input queue, bitstreamId=%d", __func__, bitstreamId);
            onError();
            return;
        }

        mPendingDecodeCbs.insert(std::make_pair(bitstreamId, std::move(request.decodeCb)));
    }
}

namespace {

// MPEG-TS extraction splits MPEG-2 access units at picture start codes, so the
// sequence and GOP headers of the next GOP end the access unit before it.
// Venus takes a header at the end of a buffer for the start of a picture and
// reads on past the end of the buffer looking for it (SMMU fault, SYS_ERROR).
// Returns where such trailing headers start, or |size| when there are none.
size_t mpeg2TrailingHeaders(const uint8_t* p, size_t size) {
    bool sawPicture = false;
    size_t split = size;
    for (size_t i = 0; i + 3 < size; i++) {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) continue;
        const uint8_t code = p[i + 3];
        if (code <= 0xAF) {
            // Picture or slice: any header seen so far belongs to it.
            sawPicture = true;
            split = size;
        } else if ((code == 0xB3 || code == 0xB8) && sawPicture && split == size) {
            split = i;
        }
        i += 2;
    }
    return split;
}

}  // namespace

bool V4L2Decoder::needsInputCopy(const ConstBitstreamBuffer& buffer) const {
    // Secure input lives in memory the CPU cannot read.
    if (mIsSecure || mInputBufferSize == 0) return false;
    // MPEG-2 input is copied to move trailing headers to the next input.
    if (mCodec == VideoCodec::MPEG2 &&
        buffer.size + mMpeg2Headers.size() <= mInputBufferSize) {
        return true;
    }
    const off_t size = lseek(buffer.dmabuf.handle()->data[0], 0, SEEK_END);
    return size > 0 && static_cast<size_t>(size) < mInputBufferSize;
}

// Copies the front request into a block of the driver's input size and queues
// it. Returns false when decoding has to pause (no free buffer) or failed.
bool V4L2Decoder::queueInputCopy() {
    std::optional<V4L2WritableBufferRef> inputBuffer = mInputQueue->getFreeBuffer();
    if (!inputBuffer) {
        ALOGV("There is no free input buffer.");
        return false;
    }
    const size_t index = inputBuffer->bufferId();

    auto request = std::move(mDecodeRequests.front());
    mDecodeRequests.pop();
    const int32_t bitstreamId = request.buffer->id;

    std::shared_ptr<C2LinearBlock>& block = mInputCopyBlocks[index];
    if (!block) {
        if (!mInputCopyPool &&
            GetCodec2BlockPool(C2BlockPool::BASIC_LINEAR, nullptr, &mInputCopyPool) != C2_OK) {
            ALOGE("Failed to get a linear block pool for input copies");
            std::move(request.decodeCb).Run(VideoDecoder::DecodeStatus::kError);
            onError();
            return false;
        }
        if (mInputCopyPool->fetchLinearBlock(
                    mInputBufferSize, {C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE},
                    &block) != C2_OK) {
            ALOGE("Failed to allocate a %zu-byte input copy", mInputBufferSize);
            std::move(request.decodeCb).Run(VideoDecoder::DecodeStatus::kError);
            onError();
            return false;
        }
    }

    const size_t size = request.buffer->size;
    size_t bytesUsed = size;
    {
        C2ReadView src = request.buffer->dmabuf.map().get();
        C2WriteView dst = block->map().get();
        if (src.error() != C2_OK || dst.error() != C2_OK || size > dst.capacity() ||
            size > src.capacity()) {
            ALOGE("Failed to copy %zu input bytes", size);
            std::move(request.decodeCb).Run(VideoDecoder::DecodeStatus::kError);
            onError();
            return false;
        }
        if (mCodec == VideoCodec::MPEG2) {
            const size_t split = mpeg2TrailingHeaders(src.data(), size);
            const size_t carried = mMpeg2Headers.size();
            if (carried + split > dst.capacity()) {
                ALOGW("No room for %zu bytes of MPEG-2 headers: dropped", carried);
                mMpeg2Headers.clear();
            }
            if (!mMpeg2Headers.empty()) memcpy(dst.data(), mMpeg2Headers.data(), carried);
            bytesUsed = mMpeg2Headers.size() + split;
            memcpy(dst.data() + mMpeg2Headers.size(), src.data(), split);
            mMpeg2Headers.assign(src.data() + split, src.data() + size);
        } else {
            memcpy(dst.data(), src.data(), size);
        }
        // Clear what an earlier, longer input left in this block.
        if (mInputCopyUsed[index] > bytesUsed) {
            memset(dst.data() + bytesUsed, 0,
                   std::min<size_t>(mInputCopyUsed[index], dst.capacity()) - bytesUsed);
        }
        mInputCopyUsed[index] = bytesUsed;
    }

    const int fd = block->handle()->data[0];
    if (auto id = getDmabufId(fd)) mLastDmaBufferId[index] = *id;

    ALOGV("QBUF copied input to input queue, bitstreamId=%d, size=%zu", bitstreamId, bytesUsed);
    inputBuffer->setTimeStamp({.tv_sec = bitstreamId});
    inputBuffer->setPlaneDataOffset(0, 0);
    inputBuffer->setPlaneBytesUsed(0, bytesUsed);
    if (!std::move(*inputBuffer).queueDMABuf({fd})) {
        ALOGE("%s(): Failed to QBUF to input queue, bitstreamId=%d", __func__, bitstreamId);
        std::move(request.decodeCb).Run(VideoDecoder::DecodeStatus::kError);
        onError();
        return false;
    }
    mPendingDecodeCbs.insert(std::make_pair(bitstreamId, std::move(request.decodeCb)));
    return true;
}

void V4L2Decoder::flush() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mMpeg2Headers.clear();
    if (mState == State::Idle) {
        ALOGV("Nothing need to flush, ignore.");
        return;
    }
    if (mState == State::Error) {
        ALOGE("Ignore due to error state.");
        return;
    }

    // Call all pending callbacks.
    for (auto& item : mPendingDecodeCbs) {
        std::move(item.second).Run(VideoDecoder::DecodeStatus::kAborted);
    }
    mPendingDecodeCbs.clear();
    if (mDrainCb) {
        std::move(mDrainCb).Run(VideoDecoder::DecodeStatus::kAborted);
    }

    // Streamoff both V4L2 queues to drop input and output buffers.
    const bool isOutputStreaming = mOutputQueue->isStreaming();
    mDevice->stopPolling();
    mOutputQueue->streamoff();

    // Extract currently enqueued output picture buffers to be queued later first.
    // See b/270003218 and b/297228544.
    for (auto& [v4l2Id, frame] : mFrameAtDevice) {
        // Find corresponding mapping block ID (DMABUF ID) to V4L2 buffer ID.
        // The buffer was enqueued to device therefore such mapping have to exist.
        auto blockIdIter =
                std::find_if(mBlockIdToV4L2Id.begin(), mBlockIdToV4L2Id.end(),
                             [v4l2Id = v4l2Id](const auto& el) { return el.second == v4l2Id; });

        ALOG_ASSERT(blockIdIter != mBlockIdToV4L2Id.end());
        size_t blockId = blockIdIter->first;
        mReuseFrameQueue.push(std::make_pair(blockId, std::move(frame)));
    }
    mFrameAtDevice.clear();

    mInputQueue->streamoff();

    // Streamon both V4L2 queues.
    mInputQueue->streamon();
    if (isOutputStreaming) {
        mOutputQueue->streamon();
        // STREAMOFF returned the initial buffer too. Before the first resolution
        // change it is the only CAPTURE buffer, and the decoder does not report
        // the stream's sequence without one.
        if (mInitialEosBuffer && !queueInitialEosBuffer()) {
            onError();
            return;
        }
    }

    // If there is no free buffer at mOutputQueue, tryFetchVideoFrame() should be triggerred after
    // a buffer is DQBUF from output queue. Now all the buffers are dropped at mOutputQueue, we
    // have to trigger tryFetchVideoFrame() here.
    if (mVideoFramePool) {
        tryFetchVideoFrame();
    }

    if (!mDevice->startPolling(mTaskRunner,
                               ::base::BindRepeating(&V4L2Decoder::serviceDeviceTask, mWeakThis),
                               ::base::BindRepeating(&V4L2Decoder::onError, mWeakThis))) {
        ALOGE("Failed to start polling V4L2 device.");
        onError();
        return;
    }

    setState(State::Idle);

    // A source change the decoder raised while the queues were being stopped
    // (a flush right after start, before the first one was handled) is still
    // pending; polling was off then, so look for it now instead of waiting
    // for an event that has already arrived.
    mTaskRunner->PostTask(FROM_HERE,
                          ::base::BindOnce(&V4L2Decoder::serviceDeviceTask, mWeakThis, true));
}

void V4L2Decoder::serviceDeviceTask(bool event) {
    ATRACE_CALL();
    ALOGV("%s(event=%d) state=%s InputQueue(%s):%zu+%zu/%zu, OutputQueue(%s):%zu+%zu/%zu", __func__,
          event, StateToString(mState), (mInputQueue->isStreaming() ? "streamon" : "streamoff"),
          mInputQueue->freeBuffersCount(), mInputQueue->queuedBuffersCount(),
          mInputQueue->allocatedBuffersCount(),
          (mOutputQueue->isStreaming() ? "streamon" : "streamoff"),
          mOutputQueue->freeBuffersCount(), mOutputQueue->queuedBuffersCount(),
          mOutputQueue->allocatedBuffersCount());

    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mState == State::Error) return;

    // Dequeue output and input queue.
    bool inputDequeued = false;
    while (mInputQueue->queuedBuffersCount() > 0) {
        bool success;
        V4L2ReadableBufferRef dequeuedBuffer;
        std::tie(success, dequeuedBuffer) = mInputQueue->dequeueBuffer();
        if (!success) {
            ALOGE("Failed to dequeue buffer from input queue.");
            onError();
            return;
        }
        if (!dequeuedBuffer) break;

        inputDequeued = true;

        // Run the corresponding decode callback.
        int32_t id = dequeuedBuffer->getTimeStamp().tv_sec;
        ALOGV("DQBUF from input queue, bitstreamId=%d", id);
        auto it = mPendingDecodeCbs.find(id);
        if (it == mPendingDecodeCbs.end()) {
            ALOGW("Callback is already abandoned.");
            continue;
        }
        std::move(it->second).Run(VideoDecoder::DecodeStatus::kOk);
        mPendingDecodeCbs.erase(it);
    }

    bool outputDequeued = false;
    while (mOutputQueue->queuedBuffersCount() > 0) {
        bool success;
        V4L2ReadableBufferRef dequeuedBuffer;
        std::tie(success, dequeuedBuffer) = mOutputQueue->dequeueBuffer();
        if (!success) {
            ALOGE("Failed to dequeue buffer from output queue.");
            onError();
            return;
        }
        if (!dequeuedBuffer) break;

        outputDequeued = true;

        const size_t bufferId = dequeuedBuffer->bufferId();
        const int32_t bitstreamId = static_cast<int32_t>(dequeuedBuffer->getTimeStamp().tv_sec);
        const size_t bytesUsed = dequeuedBuffer->getPlaneBytesUsed(0);
        const bool isLast = dequeuedBuffer->isLast();
        ALOGV("DQBUF from output queue, bufferId=%zu, bitstreamId=%d, bytesused=%zu, isLast=%d",
              bufferId, bitstreamId, bytesUsed, isLast);

        // Get the corresponding VideoFrame of the dequeued buffer.
        auto it = mFrameAtDevice.find(bufferId);
        if (it == mFrameAtDevice.end() && isLast) continue;
        ALOG_ASSERT(it != mFrameAtDevice.end(), "buffer %zu is not found at mFrameAtDevice",
                    bufferId);
        auto frame = std::move(it->second);
        mFrameAtDevice.erase(it);

        if (bytesUsed > 0) {
            ALOGV("Send output frame(bitstreamId=%d) to client", bitstreamId);
            frame->setBitstreamId(bitstreamId);
            // The crop can change without a resolution change (a new sequence
            // that still fits the buffers), and that raises no event: re-read it.
            // A rectangle that does not fit the buffers belongs to another
            // sequence: keep the current one rather than report the coded size.
            bool valid = true;
            const Rect rect = getVisibleRect(mCodedSize, &valid);
            if (valid) mVisibleRect = rect;
            frame->setVisibleRect(mVisibleRect);
            if (mFrameMetadata) {
                const uint32_t field = dequeuedBuffer->getField();
                frame->setInterlaced(field != V4L2_FIELD_NONE && field != V4L2_FIELD_ANY);
                if (mHdrMetadata) {
                    std::optional<HEVCNalParser::HdrSei> sei = readHdrMetadata();
                    if (sei) frame->setHdrSei(*sei);
                }
            }
            mOutputCb.Run(std::move(frame));
        } else {
            // Workaround(b/168750131): If the buffer is not enqueued before the next drain is done,
            // then the driver will fail to notify EOS. So we recycle the buffer immediately.
            ALOGV("Recycle empty buffer %zu back to V4L2 output queue.", bufferId);
            dequeuedBuffer.reset();
            auto outputBuffer = mOutputQueue->getFreeBuffer(bufferId);
            ALOG_ASSERT(outputBuffer, "V4L2 output queue slot %zu is not freed.", bufferId);

            if (!std::move(*outputBuffer).queueDMABuf(frame->getFDs())) {
                ALOGE("%s(): Failed to recycle empty buffer to output queue.", __func__);
                onError();
                return;
            }
            mFrameAtDevice.insert(std::make_pair(bufferId, std::move(frame)));
        }

        if (mDrainCb && isLast) {
            ALOGV("All buffers are drained.");
            sendV4L2DecoderCmd(true);
            std::move(mDrainCb).Run(VideoDecoder::DecodeStatus::kOk);
            setState(State::Idle);
        }
    }

    // Handle resolution change event.
    if (event && dequeueResolutionChangeEvent()) {
        if (!changeResolution()) {
            onError();
            return;
        }
    }

    // We freed some input buffers, continue handling decode requests.
    if (inputDequeued) {
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(&V4L2Decoder::pumpDecodeRequest, mWeakThis));
    }
    // We free some output buffers, try to get VideoFrame.
    if (outputDequeued) {
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(&V4L2Decoder::tryFetchVideoFrame, mWeakThis));
    }
}

bool V4L2Decoder::dequeueResolutionChangeEvent() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_event ev;
    memset(&ev, 0, sizeof(ev));
    while (mDevice->ioctl(VIDIOC_DQEVENT, &ev) == 0) {
        if (ev.type == V4L2_EVENT_SOURCE_CHANGE &&
            ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION) {
            return true;
        }
    }
    return false;
}

bool V4L2Decoder::changeResolution() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mInitialEosBuffer) {
        mInitialEosBuffer = nullptr;
    }

    if (!startOutputQueue(mMinNumOutputBuffers, V4L2_MEMORY_DMABUF, true)) {
        ALOGE("Failed to start output queue during DRC.");
        return false;
    }

    // If drain request is pending then it means that previous call to pumpDecodeRequest
    // stalled the request, bacause there was no way of notifing the component that
    // drain has finished. Send this request the drain to device.
    if (!mDecodeRequests.empty() && mDecodeRequests.front().buffer == nullptr) {
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(&V4L2Decoder::pumpDecodeRequest, mWeakThis));
    }

    // Release the previous VideoFramePool before getting a new one to guarantee only one pool
    // exists at the same time.
    mVideoFramePool.reset();
    // Use flexible pixel 420 format YCBCR_420_888 for 8-bit and P010 for 10-bit.
    const std::optional<struct v4l2_format> format = getFormatInfo();
    HalPixelFormat outputFormat;
    switch (format->fmt.pix_mp.pixelformat) {
    case V4L2_PIX_FMT_P010:
        outputFormat = HalPixelFormat::YCBCR_P010;
        break;
    case kV4L2PixFmtNV12Ubwc:
        outputFormat = HalPixelFormat::NV12_UBWC;
        break;
    case kV4L2PixFmtTP10Ubwc:
        outputFormat = HalPixelFormat::TP10_UBWC;
        break;
    default:
        outputFormat = HalPixelFormat::YCBCR_420_888;
        break;
    }
    mVideoFramePool =
            mGetPoolCb.Run(mCodedSize, outputFormat, mOutputQueue->allocatedBuffersCount());
    if (!mVideoFramePool) {
        ALOGE("Failed to get block pool with size: %s", toString(mCodedSize).c_str());
        return false;
    }

    tryFetchVideoFrame();
    return true;
}

bool V4L2Decoder::setupOutputFormat(const ui::Size& size, const uint32_t requestedpixfmt) {
    if (isUbwcPixFmt(requestedpixfmt)) {
        if (mOutputQueue->setFormat(requestedpixfmt, size, 0) != std::nullopt) {
            ALOGI("Output %s in UBWC", toString(size).c_str());
            return true;
        }
        // A driver without UBWC capture: linear it is.
        ALOGW("UBWC output not supported, using linear");
        return setupOutputFormat(size, toLinearPixFmt(requestedpixfmt));
    }
    if (requestedpixfmt != 0) {
        if (std::find(kSupportedOutputFourccs.begin(), kSupportedOutputFourccs.end(),
                      requestedpixfmt) != kSupportedOutputFourccs.end()) {
            if (mOutputQueue->setFormat(requestedpixfmt, size, 0) != std::nullopt) {
                return true;
            }
        }
        ALOGD("Decoder requested pixel format %s is not supported, skipping...",
              fourccToString(requestedpixfmt).c_str());
    }

    for (const uint32_t& pixfmt :
         mDevice->enumerateSupportedPixelformats(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        if (std::find(kSupportedOutputFourccs.begin(), kSupportedOutputFourccs.end(), pixfmt) ==
            kSupportedOutputFourccs.end()) {
            ALOGD("Pixel format %s is not supported, skipping...", fourccToString(pixfmt).c_str());
            continue;
        }

        if (mOutputQueue->setFormat(pixfmt, size, 0) != std::nullopt) {
            return true;
        }
    }

    ALOGE("Failed to find supported pixel format");
    return false;
}

void V4L2Decoder::tryFetchVideoFrame() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!mVideoFramePool) {
        ALOGE("mVideoFramePool is null, failed to get the instance after resolution change?");
        onError();
        return;
    }

    if (mOutputQueue->freeBuffersCount() == 0) {
        ALOGV("No free V4L2 output buffers, ignore.");
        return;
    }

    if (mReuseFrameQueue.empty()) {
        if (!mVideoFramePool->getVideoFrame(
                    ::base::BindOnce(&V4L2Decoder::onVideoFrameReady, mWeakThis))) {
            ALOGV("%s(): Previous callback is running, ignore.", __func__);
        }

        return;
    }

    // Reuse output picture buffers that were abandoned after STREAMOFF first.
    // NOTE(b/270003218 and b/297228544): This avoids issues with lack of
    // ability to return all picture buffers on STREAMOFF from VDA and
    // saves on IPC with BufferQueue increasing overall responsiveness.
    uint32_t blockId = mReuseFrameQueue.front().first;
    std::unique_ptr<VideoFrame> frame = std::move(mReuseFrameQueue.front().second);
    mReuseFrameQueue.pop();

    // Avoid recursive calls
    mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(&V4L2Decoder::onVideoFrameReady, mWeakThis,
                                                      std::make_pair(std::move(frame), blockId)));
}

void V4L2Decoder::onVideoFrameReady(
        std::optional<VideoFramePool::FrameWithBlockId> frameWithBlockId) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!frameWithBlockId) {
        ALOGE("Got nullptr VideoFrame.");
        onError();
        return;
    }

    // Unwrap our arguments.
    std::unique_ptr<VideoFrame> frame;
    uint32_t blockId;
    std::tie(frame, blockId) = std::move(*frameWithBlockId);

    std::optional<V4L2WritableBufferRef> outputBuffer;
    // Find the V4L2 buffer that is associated with this block.
    auto iter = mBlockIdToV4L2Id.find(blockId);
    if (iter != mBlockIdToV4L2Id.end()) {
        // If we have met this block in the past, reuse the same V4L2 buffer.
        outputBuffer = mOutputQueue->getFreeBuffer(iter->second);
        if (!outputBuffer) {
            // NOTE(b/281477122): There is a bug in C2BufferQueueBlock. Its buffer queue slots
            // cache is inconsistent when MediaSync is used and a buffer with the same dmabuf id
            // can be returned twice despite being already in use by V4L2Decoder. We drop the
            // buffer here in order to prevent unwanted errors. It is safe, bacause its allocation
            // will be kept alive by the C2GraphicBlock instance.
            ALOGW("%s(): The frame have been supplied again, despite being already enqueued",
                  __func__);
            tryFetchVideoFrame();
            return;
        }
    } else if (mBlockIdToV4L2Id.size() < mOutputQueue->allocatedBuffersCount()) {
        // If this is the first time we see this block, give it the next
        // available V4L2 buffer.
        const size_t v4l2BufferId = mBlockIdToV4L2Id.size();
        mBlockIdToV4L2Id.emplace(blockId, v4l2BufferId);
        outputBuffer = mOutputQueue->getFreeBuffer(v4l2BufferId);
        ALOG_ASSERT(v4l2BufferId == outputBuffer->bufferId());
    } else {
        // A block we have not seen while every V4L2 buffer already has one: the
        // output surface changed and its BufferQueue allocated new buffers. The
        // old blocks are gone or held by the client, so hand the new block a free
        // V4L2 buffer (DMABUF memory takes any dmabuf on QBUF) and forget the
        // block that used it before.
        outputBuffer = mOutputQueue->getFreeBuffer();
        if (outputBuffer) {
            const size_t v4l2BufferId = outputBuffer->bufferId();
            for (auto it = mBlockIdToV4L2Id.begin(); it != mBlockIdToV4L2Id.end();) {
                it = (it->second == v4l2BufferId) ? mBlockIdToV4L2Id.erase(it) : std::next(it);
            }
            mBlockIdToV4L2Id.emplace(blockId, v4l2BufferId);
            ALOGV("%s(): New block %u takes over V4L2 buffer %zu", __func__, blockId,
                  v4l2BufferId);
        } else {
            // The pool answered after the last free V4L2 buffer went to a reused
            // frame. Keep the block until the driver returns a buffer.
            ALOGV("%s(): No free V4L2 buffer for block %u, keep it for later", __func__,
                  blockId);
            mReuseFrameQueue.push(std::make_pair(blockId, std::move(frame)));
            return;
        }
    }

    if (!outputBuffer) {
        ALOGE("V4L2 buffer not available. blockId=%u", blockId);
        onError();
        return;
    }

    uint32_t v4l2Id = outputBuffer->bufferId();
    ALOGV("QBUF to output queue, blockId=%u, V4L2Id=%u", blockId, v4l2Id);

    if (!std::move(*outputBuffer).queueDMABuf(frame->getFDs())) {
        ALOGE("%s(): Failed to QBUF to output queue, blockId=%u, V4L2Id=%u", __func__, blockId,
              v4l2Id);
        onError();
        return;
    }
    if (mFrameAtDevice.find(v4l2Id) != mFrameAtDevice.end()) {
        ALOGE("%s(): V4L2 buffer %d already enqueued.", __func__, v4l2Id);
        onError();
        return;
    }
    mFrameAtDevice.insert(std::make_pair(v4l2Id, std::move(frame)));

    tryFetchVideoFrame();
}

std::optional<size_t> V4L2Decoder::getNumOutputBuffers() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_control ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    if (mDevice->ioctl(VIDIOC_G_CTRL, &ctrl) != 0) {
        ALOGE("ioctl() failed: VIDIOC_G_CTRL");
        return std::nullopt;
    }
    ALOGV("%s() V4L2_CID_MIN_BUFFERS_FOR_CAPTURE returns %u", __func__, ctrl.value);

    return ctrl.value + kNumExtraOutputBuffers;
}

std::optional<struct v4l2_format> V4L2Decoder::getFormatInfo() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_format format;
    memset(&format, 0, sizeof(format));
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (mDevice->ioctl(VIDIOC_G_FMT, &format) != 0) {
        ALOGE("ioctl() failed: VIDIOC_G_FMT");
        return std::nullopt;
    }

    return format;
}

Rect V4L2Decoder::getVisibleRect(const ui::Size& codedSize, bool* valid) {
    if (valid) *valid = true;
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_rect* visible_rect = nullptr;
    struct v4l2_selection selection_arg;
    memset(&selection_arg, 0, sizeof(selection_arg));
    selection_arg.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    selection_arg.target = V4L2_SEL_TGT_COMPOSE;

    if (mDevice->ioctl(VIDIOC_G_SELECTION, &selection_arg) == 0) {
        ALOGV("VIDIOC_G_SELECTION is supported");
        visible_rect = &selection_arg.r;
    } else {
        ALOGV("Fallback to VIDIOC_G_CROP");
        struct v4l2_crop crop_arg;
        memset(&crop_arg, 0, sizeof(crop_arg));
        crop_arg.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

        if (mDevice->ioctl(VIDIOC_G_CROP, &crop_arg) != 0) {
            ALOGW("ioctl() VIDIOC_G_CROP failed");
            return Rect(codedSize.width, codedSize.height);
        }
        visible_rect = &crop_arg.c;
    }

    Rect rect(visible_rect->left, visible_rect->top, visible_rect->left + visible_rect->width,
              visible_rect->top + visible_rect->height);
    ALOGV("visible rectangle is %s", toString(rect).c_str());
    if (!contains(Rect(codedSize.width, codedSize.height), rect)) {
        ALOGW("visible rectangle %s is not inside coded size %s", toString(rect).c_str(),
              toString(codedSize).c_str());
        if (valid) *valid = false;
        return Rect(codedSize.width, codedSize.height);
    }
    if (rect.isEmpty()) {
        ALOGW("visible size is empty");
        return Rect(codedSize.width, codedSize.height);
    }

    return rect;
}

bool V4L2Decoder::sendV4L2DecoderCmd(bool start) {
    ALOGV("%s(start=%d)", __func__, start);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_decoder_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd = start ? V4L2_DEC_CMD_START : V4L2_DEC_CMD_STOP;
    if (mDevice->ioctl(VIDIOC_DECODER_CMD, &cmd) != 0) {
        ALOGE("ioctl() VIDIOC_DECODER_CMD failed: start=%d", start);
        return false;
    }

    return true;
}

bool V4L2Decoder::tryV4L2DecoderCmd(bool start) {
    ALOGV("%s(start=%d)", __func__, start);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_decoder_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd = start ? V4L2_DEC_CMD_START : V4L2_DEC_CMD_STOP;
    if (mDevice->ioctl(VIDIOC_TRY_DECODER_CMD, &cmd) != 0) {
        return false;
    }

    return true;
}

void V4L2Decoder::onError() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    setState(State::Error);
    mErrorCb.Run();
}

void V4L2Decoder::setState(State newState) {
    ALOGV("%s(%s)", __func__, StateToString(newState));
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mState == newState) return;
    if (mState == State::Error) {
        ALOGV("Already in Error state.");
        return;
    }

    switch (newState) {
    case State::Idle:
        break;
    case State::Decoding:
        break;
    case State::Draining:
        if (mState != State::Decoding) newState = State::Error;
        break;
    case State::Error:
        break;
    }

    ALOGI("Set state %s => %s", StateToString(mState), StateToString(newState));
    mState = newState;
}

// static
const char* V4L2Decoder::StateToString(State state) {
    switch (state) {
    case State::Idle:
        return "Idle";
    case State::Decoding:
        return "Decoding";
    case State::Draining:
        return "Draining";
    case State::Error:
        return "Error";
    }
}

void V4L2Decoder::setFrameRate(uint32_t fps) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    struct v4l2_control ctrl = {.id = kV4L2CidVidcFrameRate, .value = static_cast<int32_t>(fps << 16)};
    if (mDevice->ioctl(VIDIOC_S_CTRL, &ctrl) != 0) {
        ALOGW("Failed to set frame rate %u (VIDIOC_S_CTRL %#x): errno %d", fps,
              kV4L2CidVidcFrameRate, errno);
        return;
    }
    ALOGI("Frame rate set to %u", fps);
}

std::optional<HEVCNalParser::HdrSei> V4L2Decoder::readHdrMetadata() {
    struct v4l2_ctrl_hdr10_cll_info cll = {};
    struct v4l2_ctrl_hdr10_mastering_display mdcv = {};
    struct v4l2_ext_control ctrls[2] = {};
    ctrls[0].id = V4L2_CID_COLORIMETRY_HDR10_CLL_INFO;
    ctrls[0].size = sizeof(cll);
    ctrls[0].ptr = &cll;
    ctrls[1].id = V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY;
    ctrls[1].size = sizeof(mdcv);
    ctrls[1].ptr = &mdcv;
    struct v4l2_ext_controls ext = {};
    ext.which = V4L2_CTRL_WHICH_CUR_VAL;
    ext.count = 2;
    ext.controls = ctrls;
    if (mDevice->ioctl(VIDIOC_G_EXT_CTRLS, &ext) != 0) {
        ALOGW("Failed to read the HDR10 metadata: errno %d; not trying again", errno);
        mHdrMetadata = false;
        return std::nullopt;
    }

    // The controls start zeroed: zero means the stream has not carried it.
    HEVCNalParser::HdrSei sei;
    if (mdcv.max_display_mastering_luminance != 0) {
        sei.hasMasteringDisplay = true;
        for (int c = 0; c < 3; ++c) {
            sei.primariesX[c] = mdcv.display_primaries_x[c];
            sei.primariesY[c] = mdcv.display_primaries_y[c];
        }
        sei.whitePointX = mdcv.white_point_x;
        sei.whitePointY = mdcv.white_point_y;
        sei.maxLuminance = mdcv.max_display_mastering_luminance;
        sei.minLuminance = mdcv.min_display_mastering_luminance;
    }
    if (cll.max_content_light_level != 0 || cll.max_pic_average_light_level != 0) {
        sei.hasContentLightLevel = true;
        sei.maxContentLightLevel = cll.max_content_light_level;
        sei.maxPicAverageLightLevel = cll.max_pic_average_light_level;
    }
    if (!sei.hasMasteringDisplay && !sei.hasContentLightLevel) return std::nullopt;
    return sei;
}

bool V4L2Decoder::setVidcCtrl(uint32_t id, int32_t value, const char* name) {
    struct v4l2_control ctrl = {.id = id, .value = value};
    if (mDevice->ioctl(VIDIOC_S_CTRL, &ctrl) != 0) {
        ALOGW("Failed to set %s %d (VIDIOC_S_CTRL %#x): errno %d", name, value, id, errno);
        return false;
    }
    ALOGV("Set %s %d", name, value);
    return true;
}

void V4L2Decoder::applyOperatingRate(float fps) {
    const int32_t q16 = operatingRateToQ16(fps);
    if (setVidcCtrl(kV4L2CidVidcOperatingRate, q16, "operating rate")) {
        ALOGI("Operating rate %.1f fps%s", fps, q16 == INT32_MAX ? " (turbo)" : "");
    }
}

void V4L2Decoder::applyLowLatency(bool enable) {
    // The work mode follows the mode at the next stream start; the clock and
    // batching follow at once.
    if (setVidcCtrl(kV4L2CidVidcLowLatencyMode, enable ? 1 : 0, "low latency")) {
        setVidcCtrl(kV4L2CidVidcLowLatencyHint, enable ? 1 : 0, "low latency hint");
        ALOGI("Low latency %s", enable ? "on" : "off");
    }
}

void V4L2Decoder::setControls(const DecoderControls& controls) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (controls == mControls || mState == State::Error) return;

    if (controls.realtime != mControls.realtime) {
        setVidcCtrl(kV4L2CidVidcPriority, controls.realtime ? 1 : 0, "priority");
    }
    if (controls.operatingRate != mControls.operatingRate) {
        // Going back to no rate restores the driver default (and leaves turbo).
        applyOperatingRate(controls.operatingRate);
    }
    if (controls.lowLatency != mControls.lowLatency) applyLowLatency(controls.lowLatency);
    if (controls.timestampReorder != mControls.timestampReorder && !mControls.decodeOrder &&
        !mControls.thumbnail) {
        setVidcCtrl(kV4L2CidVidcDisableTimestampReorder, controls.timestampReorder ? 0 : 1,
                    "timestamp reorder");
    }
    // The other controls only take effect at the start of a session.
    const DecoderControls applied = mControls;
    mControls = controls;
    mControls.decodeOrder = applied.decodeOrder;
    mControls.thumbnail = applied.thumbnail;
    mControls.heif = applied.heif;
    mControls.nalLength4 = applied.nalLength4;
}

}  // namespace android
