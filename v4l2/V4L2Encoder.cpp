// Copyright 2021 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "V4L2Encoder"

#include <v4l2_codec2/v4l2/V4L2Encoder.h>

#include <errno.h>
#include <stdint.h>

#include <algorithm>
#include <optional>
#include <vector>

#include <base/bind.h>
#include <base/files/scoped_file.h>
#include <base/memory/ptr_util.h>
#include <log/log.h>
#include <ui/Rect.h>

#include <v4l2_codec2/common/EncodeHelpers.h>
#include <v4l2_codec2/common/Fourcc.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/v4l2/V4L2Device.h>

namespace android {

namespace {

// Define V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR control code if not present in header files.
#ifndef V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR
#define V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR (V4L2_CID_MPEG_BASE + 644)
#endif

// msm_vidc UBWC NV12 (V4L2_PIX_FMT_NV12_UBWC), the layout of the QTI gralloc UBWC NV12 buffers.
constexpr uint32_t kV4L2PixFmtNV12Ubwc = v4l2_fourcc('Q', '1', '2', '8');
// msm_vidc NV12 with 512-aligned stride and scanlines (V4L2_PIX_FMT_NV12_512).
constexpr uint32_t kV4L2PixFmtNV12_512 = v4l2_fourcc('Q', '5', '1', '2');

// Controls of the Qualcomm video driver (msm_vidc_utils.h), passed through by its standard node.
constexpr uint32_t kVidcBase = V4L2_CTRL_CLASS_MPEG | 0x2000;
constexpr uint32_t kVidcIntraRefreshRandom = kVidcBase + 13;
constexpr uint32_t kVidcLtrCount = kVidcBase + 27;
constexpr uint32_t kVidcUseLtrFrame = kVidcBase + 28;
constexpr uint32_t kVidcMarkLtrFrame = kVidcBase + 29;
constexpr uint32_t kVidcPriority = kVidcBase + 52;
constexpr uint32_t kVidcOperatingRate = kVidcBase + 53;
constexpr uint32_t kVidcLowLatency = kVidcBase + 56;
constexpr uint32_t kVidcColorSpace = kVidcBase + 60;
constexpr uint32_t kVidcFullRange = kVidcBase + 61;
constexpr uint32_t kVidcTransferChars = kVidcBase + 62;
constexpr uint32_t kVidcMatrixCoeffs = kVidcBase + 63;
constexpr uint32_t kVidcImgGridSize = kVidcBase + 117;
constexpr uint32_t kVidcCompressionQuality = kVidcBase + 118;
constexpr uint32_t kVidcMaxHierCodingLayer = kVidcBase + 120;
// Per-frame regions of interest: up to 16 x {left, top, width, height, qp delta} (U32 array).
constexpr uint32_t kVidcRoiRects = kVidcBase + 200;
constexpr size_t kMaxRoiRects = 16;
// The driver's own rate control mode over BITRATE_MODE: 0 follows it, 2 = CBR_VFR.
constexpr uint32_t kVidcRcModeExt = kVidcBase + 201;
constexpr int32_t kVidcRcExtCbrVfr = 2;
// The driver's rate control modes: its CQ is not the upstream V4L2 value (2 is CBR_VFR here).
constexpr int32_t kVidcRcVbr = 0;
constexpr int32_t kVidcRcCbr = 1;
constexpr int32_t kVidcRcCq = 5;

#ifndef V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP
#define V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP (V4L2_CID_CODEC_BASE + 600)
#define V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP (V4L2_CID_CODEC_BASE + 601)
#define V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP (V4L2_CID_CODEC_BASE + 602)
#define V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP (V4L2_CID_CODEC_BASE + 603)
#define V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP (V4L2_CID_CODEC_BASE + 604)
#endif
#ifndef V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH
#define V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH 17
#endif

// Bitstream buffers: the device's sizeimage, at least this much per pixel of the frame.
size_t minOutputBufferSize(const ui::Size& size) {
    const size_t pixels = static_cast<size_t>(size.width) * size.height;
    return std::max<size_t>(pixels * 3 / 2 / 2, 512 * 1024);
}

bool isH264(C2Config::profile_t p) {
    return p >= C2Config::PROFILE_AVC_BASELINE &&
           p <= C2Config::PROFILE_AVC_ENHANCED_MULTIVIEW_DEPTH_HIGH;
}
bool isHevc(C2Config::profile_t p) {
    return p >= C2Config::PROFILE_HEVC_MAIN && p <= C2Config::PROFILE_HEVC_3D_MAIN;
}
bool isVp8(C2Config::profile_t p) {
    return p >= C2Config::PROFILE_VP8_0 && p <= C2Config::PROFILE_VP8_3;
}

int32_t h264Profile(C2Config::profile_t p) {
    if (p == C2Config::PROFILE_AVC_CONSTRAINED_HIGH)
        return V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH;
    return V4L2Device::c2ProfileToV4L2H264Profile(p);
}

int32_t h264Level(C2Config::level_t l) {
    if (l < C2Config::LEVEL_AVC_1 || l > C2Config::LEVEL_AVC_5_2) return -1;
    return V4L2_MPEG_VIDEO_H264_LEVEL_1_0 + (l - C2Config::LEVEL_AVC_1);
}

int32_t hevcProfile(C2Config::profile_t p) {
    switch (p) {
    case C2Config::PROFILE_HEVC_MAIN:
        return V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN;
    case C2Config::PROFILE_HEVC_MAIN_STILL:
        return V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_STILL_PICTURE;
    case C2Config::PROFILE_HEVC_MAIN_10:
        return V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10;
    default:
        return -1;
    }
}

// Level and tier (0 main, 1 high).
std::pair<int32_t, int32_t> hevcLevel(C2Config::level_t l) {
    if (l >= C2Config::LEVEL_HEVC_MAIN_1 && l <= C2Config::LEVEL_HEVC_MAIN_6_2)
        return {V4L2_MPEG_VIDEO_HEVC_LEVEL_1 + (l - C2Config::LEVEL_HEVC_MAIN_1), 0};
    if (l >= C2Config::LEVEL_HEVC_HIGH_4 && l <= C2Config::LEVEL_HEVC_HIGH_6_2)
        return {V4L2_MPEG_VIDEO_HEVC_LEVEL_4 + (l - C2Config::LEVEL_HEVC_HIGH_4), 1};
    return {-1, 0};
}

// C2Color (= ColorAspects) values to the ISO/IEC 23001-8 codes the VUI carries.
int32_t isoPrimaries(uint32_t p) {
    static const int32_t kIso[] = {2, 1, 4, 5, 6, 8, 9, 11, 12, 22};
    return p < sizeof(kIso) / sizeof(kIso[0]) ? kIso[p] : 2;
}
int32_t isoTransfer(uint32_t t) {
    switch (t) {
    case C2Color::TRANSFER_LINEAR: return 8;
    case C2Color::TRANSFER_SRGB: return 13;
    case C2Color::TRANSFER_170M: return 6;
    case C2Color::TRANSFER_GAMMA22: return 4;
    case C2Color::TRANSFER_GAMMA28: return 5;
    case C2Color::TRANSFER_ST2084: return 16;
    case C2Color::TRANSFER_HLG: return 18;
    case C2Color::TRANSFER_240M: return 7;
    case C2Color::TRANSFER_XVYCC: return 11;
    case C2Color::TRANSFER_BT1361: return 12;
    case C2Color::TRANSFER_ST428: return 17;
    default: return 2;
    }
}
int32_t isoMatrix(uint32_t m) {
    switch (m) {
    case C2Color::MATRIX_BT709: return 1;
    case C2Color::MATRIX_FCC47_73_682: return 4;
    case C2Color::MATRIX_BT601: return 6;
    case C2Color::MATRIX_240M: return 7;
    case C2Color::MATRIX_BT2020: return 9;
    case C2Color::MATRIX_BT2020_CONSTANT: return 10;
    default: return 2;
    }
}

c2_status_t errnoToStatus(int err) {
    // ENOTSUPP (524): the driver refuses a session over its load or count limits.
    return (err == ENOMEM || err == EBUSY || err == 524) ? C2_NO_MEMORY : C2_CORRUPTED;
}

}  // namespace

// static
std::unique_ptr<VideoEncoder> V4L2Encoder::create(
        const EncoderConfig& config, FetchOutputBufferCB fetchOutputBufferCb,
        InputBufferDoneCB inputBufferDoneCb, OutputBufferDoneCB outputBufferDoneCb,
        DrainDoneCB drainDoneCb, ErrorCB errorCb,
        scoped_refptr<::base::SequencedTaskRunner> taskRunner, c2_status_t* status) {
    ALOGV("%s()", __func__);

    std::unique_ptr<V4L2Encoder> encoder = ::base::WrapUnique<V4L2Encoder>(new V4L2Encoder(
            std::move(taskRunner), std::move(fetchOutputBufferCb), std::move(inputBufferDoneCb),
            std::move(outputBufferDoneCb), std::move(drainDoneCb), std::move(errorCb)));
    c2_status_t result = C2_CORRUPTED;
    if (!encoder->initialize(config, &result)) {
        if (status) *status = result;
        return nullptr;
    }
    if (status) *status = C2_OK;
    return encoder;
}

V4L2Encoder::V4L2Encoder(scoped_refptr<::base::SequencedTaskRunner> taskRunner,
                         FetchOutputBufferCB fetchOutputBufferCb,
                         InputBufferDoneCB inputBufferDoneCb, OutputBufferDoneCB outputBufferDoneCb,
                         DrainDoneCB drainDoneCb, ErrorCB errorCb)
      : mFetchOutputBufferCb(fetchOutputBufferCb),
        mInputBufferDoneCb(inputBufferDoneCb),
        mOutputBufferDoneCb(outputBufferDoneCb),
        mDrainDoneCb(std::move(drainDoneCb)),
        mErrorCb(std::move(errorCb)),
        mTaskRunner(std::move(taskRunner)) {
    ALOGV("%s()", __func__);

    mWeakThis = mWeakThisFactory.GetWeakPtr();
}

V4L2Encoder::~V4L2Encoder() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mWeakThisFactory.InvalidateWeakPtrs();

    // Flushing the encoder will stop polling and streaming on the V4L2 device queues.
    flush();

    // Deallocate all V4L2 device input and output buffers.
    destroyInputBuffers();
    destroyOutputBuffers();
}

bool V4L2Encoder::encode(std::unique_ptr<InputFrame> frame) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mState != State::UNINITIALIZED);

    // If we're in the error state we can immediately return, freeing the input buffer.
    if (mState == State::ERROR) {
        return false;
    }

    if (!frame) {
        ALOGW("Empty encode request scheduled");
        return false;
    }

    mEncodeRequests.push(EncodeRequest(std::move(frame)));

    // If we were waiting for encode requests, start encoding again.
    if (mState == State::WAITING_FOR_INPUT_FRAME) {
        setState(State::ENCODING);
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(&V4L2Encoder::handleEncodeRequest, mWeakThis));
    }

    return true;
}

void V4L2Encoder::drain() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    // We can only start draining if all the requests in our input queue has been queued on the V4L2
    // device input queue, so we mark the last item in the input queue as EOS.
    if (!mEncodeRequests.empty()) {
        ALOGV("Marking last item (index: %" PRIu64 ") in encode request queue as EOS",
              mEncodeRequests.back().video_frame->index());
        mEncodeRequests.back().end_of_stream = true;
        return;
    }

    // Start a drain operation on the device. If no buffers are currently queued the device will
    // return an empty buffer with the V4L2_BUF_FLAG_LAST flag set.
    handleDrainRequest();
}

void V4L2Encoder::flush() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    handleFlushRequest();
}

bool V4L2Encoder::setBitrate(uint32_t bitrate) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!mDevice->setExtCtrls(V4L2_CTRL_CLASS_MPEG,
                              {V4L2ExtCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, bitrate)})) {
        ALOGE("Setting bitrate to %u failed", bitrate);
        return false;
    }
    return true;
}

bool V4L2Encoder::setPeakBitrate(uint32_t peakBitrate) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!mDevice->setExtCtrls(V4L2_CTRL_CLASS_MPEG,
                              {V4L2ExtCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, peakBitrate)})) {
        // TODO(b/190336806): Our stack doesn't support dynamic peak bitrate changes yet, ignore
        // errors for now.
        ALOGW("Setting peak bitrate to %u failed", peakBitrate);
    }
    return true;
}

bool V4L2Encoder::setFramerate(uint32_t framerate) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (framerate == 0) {
        ALOGE("Requesting invalid framerate 0");
        return false;
    }

    struct v4l2_streamparm parms;
    memset(&parms, 0, sizeof(v4l2_streamparm));
    parms.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    parms.parm.output.timeperframe.numerator = 1;
    parms.parm.output.timeperframe.denominator = framerate;
    if (mDevice->ioctl(VIDIOC_S_PARM, &parms) != 0) {
        ALOGE("Setting framerate to %u failed", framerate);
        return false;
    }
    return true;
}

void V4L2Encoder::requestKeyframe() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mKeyFrameRequested = true;
}

bool V4L2Encoder::applyFrameRequests(const InputFrame::Requests& r) {
    if (r.keyFrame) mKeyFrameRequested = true;
    // Long-term references and the fixed QP apply to the next frame queued, which is this one.
    if (r.ltrMark >= 0) {
        setCtrl(mStdRc ? V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX : kVidcMarkLtrFrame, r.ltrMark);
    }
    if (r.ltrUse >= 0) {
        setCtrl(mStdRc ? V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES : kVidcUseLtrFrame, r.ltrUse);
    }
    if (r.frameQp > 0) {
        // The I frame QP is the one the firmware takes while running.
        if (mStdRc && mH264) {
            setCtrl(V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, r.frameQp);
        } else if (mStdRc && mVp8) {
            setCtrl(V4L2_CID_MPEG_VIDEO_VPX_I_FRAME_QP, r.frameQp);
        } else {
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP, r.frameQp);
        }
    }
    return true;
}

VideoPixelFormat V4L2Encoder::inputFormat() const {
    return mInputLayout ? mInputLayout.value().mFormat : VideoPixelFormat::UNKNOWN;
}

bool V4L2Encoder::setCtrl(uint32_t id, int32_t value, bool required) {
    if (mDevice->setExtCtrls(V4L2_CTRL_ID2WHICH(id), {V4L2ExtCtrl(id, value)})) {
        ALOGV("control %#x = %d", id, value);
        return true;
    }
    if (required) {
        ALOGE("Setting control %#x to %d failed (errno %d)", id, value, errno);
    } else {
        ALOGW("Setting control %#x to %d failed (errno %d), ignored", id, value, errno);
    }
    return false;
}

bool V4L2Encoder::setRoiRects(const std::vector<RoiRect>& rects) {
    std::vector<uint32_t> words;
    const int32_t w = mVisibleSize.width, h = mVisibleSize.height;
    for (const RoiRect& r : rects) {
        if (words.size() / 5 >= kMaxRoiRects) break;
        // Clamp to the frame; drop empty ones.
        int32_t l = std::clamp(r.left, 0, w), t = std::clamp(r.top, 0, h);
        int32_t rr = std::clamp(r.left + r.width, 0, w), b = std::clamp(r.top + r.height, 0, h);
        if (rr <= l || b <= t) continue;
        words.insert(words.end(), {static_cast<uint32_t>(l), static_cast<uint32_t>(t),
                                   static_cast<uint32_t>(rr - l), static_cast<uint32_t>(b - t),
                                   static_cast<uint32_t>(std::clamp(r.qpOffset, -31, 31))});
    }
    if (words.empty()) return true;
    struct v4l2_ext_control ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = kVidcRoiRects;
    ctrl.size = words.size() * sizeof(uint32_t);
    ctrl.p_u32 = words.data();
    struct v4l2_ext_controls ctrls;
    memset(&ctrls, 0, sizeof(ctrls));
    ctrls.which = V4L2_CTRL_WHICH_CUR_VAL;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (mDevice->ioctl(VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ALOGW("Setting %zu regions of interest failed (errno %d)", words.size() / 5, errno);
        return false;
    }
    return true;
}

size_t V4L2Encoder::minBuffers(uint32_t ctrlId, size_t fallback) {
    struct v4l2_control ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = ctrlId;
    if (mDevice->ioctl(VIDIOC_G_CTRL, &ctrl) != 0 || ctrl.value <= 0) return fallback;
    return std::max<size_t>(fallback, static_cast<size_t>(ctrl.value));
}

bool V4L2Encoder::initialize(const EncoderConfig& config, c2_status_t* status) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mVisibleSize = config.visibleSize;
    mProfile = config.profile;
    mRotation = config.rotation;
    mGrid = config.gridSize > 0;
    mKeyFrameRequested = false;
    *status = C2_CORRUPTED;

    uint32_t outputPixelFormat = V4L2Device::c2ProfileToV4L2PixFmt(config.profile, false);
    if (!outputPixelFormat) {
        ALOGE("Invalid output profile %s", profileToString(config.profile));
        *status = C2_BAD_VALUE;
        return false;
    }

    mDevice = V4L2Device::create();
    if (!mDevice) {
        ALOGE("Failed to create V4L2 device");
        return false;
    }

    if (!mDevice->open(V4L2Device::Type::kEncoder, outputPixelFormat)) {
        ALOGE("Failed to open device for profile %s (%s): errno %d",
              profileToString(config.profile), fourccToString(outputPixelFormat).c_str(), errno);
        *status = errnoToStatus(errno);
        return false;
    }

    if (!mDevice->hasCapabilities(V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING)) {
        ALOGE("Device doesn't have the required capabilities");
        return false;
    }
    if (!mDevice->isCommandSupported(V4L2_ENC_CMD_STOP)) {
        ALOGE("Device does not support flushing (V4L2_ENC_CMD_STOP)");
        return false;
    }

    mInputQueue = mDevice->getQueue(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    mOutputQueue = mDevice->getQueue(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    if (!mInputQueue || !mOutputQueue) {
        ALOGE("Failed to get V4L2 device queues");
        return false;
    }

    // An image grid (HEIC) changes how the driver sizes both queues: it goes first. The CAPTURE
    // format keeps the whole image size; the driver programs 512x512 tiles itself and gives one
    // bitstream buffer per tile.
    if (config.gridSize > 0 && !setCtrl(kVidcImgGridSize, static_cast<int32_t>(config.gridSize),
                                        true)) {
        return false;
    }

    // The coded format first: it decides what the input queue accepts.
    if (!configureOutputFormat(config.profile)) {
        *status = errnoToStatus(errno);
        return false;
    }
    if (!configureInputFormat(config.ubwcInput)) {
        *status = errnoToStatus(errno);
        return false;
    }

    // Session controls before the buffers: some of them size the buffers.
    if (!configureDevice(config)) {
        *status = C2_BAD_VALUE;
        return false;
    }
    if (!setFramerate(std::max(1u, static_cast<uint32_t>(config.frameRate + 0.5f)))) return false;

    mInputBufferCount = minBuffers(V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, kInputBufferCount);
    mOutputBufferCount = minBuffers(V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, kOutputBufferCount);
    if (!createInputBuffers() || !createOutputBuffers()) {
        *status = errnoToStatus(errno);
        return false;
    }

    ALOGI("%s %dx%d: input stride %u scanlines %u size %u, %zu input / %zu output buffers of "
          "%u bytes",
          profileToString(config.profile), mVisibleSize.width, mVisibleSize.height,
          mDeviceInputLayout.stride, mDeviceInputLayout.scanlines, mDeviceInputLayout.sizeImage,
          mInputBufferCount, mOutputBufferCount, mOutputBufferSize);

    setState(State::WAITING_FOR_INPUT_FRAME);
    *status = C2_OK;
    return true;
}

void V4L2Encoder::handleEncodeRequest() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mState == State::ENCODING || mState == State::ERROR);

    // If we're in the error state we can immediately return.
    if (mState == State::ERROR) {
        return;
    }

    // It's possible we flushed the encoder since this function was scheduled.
    if (mEncodeRequests.empty()) {
        return;
    }

    // Get the next encode request from the queue.
    EncodeRequest& encodeRequest = mEncodeRequests.front();

    // Check if the device has free input buffers available. If not we'll switch to the
    // WAITING_FOR_INPUT_BUFFERS state, and resume encoding once we've dequeued an input buffer.
    // Note: The input buffers are not copied into the device's input buffers, but rather a memory
    // pointer is imported. We still have to throttle the number of enqueues queued simultaneously
    // on the device however.
    if (mInputQueue->freeBuffersCount() == 0) {
        ALOGV("Waiting for device to return input buffers");
        setState(State::WAITING_FOR_V4L2_BUFFER);
        return;
    }

    // This frame's own requests, then a key frame on request; the periodic ones come from the
    // GOP size.
    applyFrameRequests(encodeRequest.video_frame->requests());
    if (mKeyFrameRequested) {
        mKeyFrameRequested = false;
        if (!setCtrl(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1)) {
            ALOGE("Failed requesting key frame");
            onError();
            return;
        }
    }

    // Enqueue the input frame in the V4L2 device.
    uint64_t index = encodeRequest.video_frame->index();
    uint64_t timestamp = encodeRequest.video_frame->timestamp();
    bool end_of_stream = encodeRequest.end_of_stream;
    if (!enqueueInputBuffer(std::move(encodeRequest.video_frame))) {
        ALOGE("Failed to enqueue input frame (index: %" PRIu64 ", timestamp: %" PRId64 ")", index,
              timestamp);
        onError();
        return;
    }
    mEncodeRequests.pop();

    // Start streaming and polling on the input and output queue if required.
    if (!mInputQueue->isStreaming()) {
        ALOG_ASSERT(!mOutputQueue->isStreaming());
        if (!mOutputQueue->streamon() || !mInputQueue->streamon()) {
            ALOGE("Failed to start streaming on input and output queue");
            onError();
            return;
        }
        startDevicePoll();
    }

    // Queue buffers on output queue. These buffers will be used to store the encoded bitstream.
    while (mOutputQueue->freeBuffersCount() > 0) {
        if (!enqueueOutputBuffer()) return;
    }

    // Drain the encoder if requested.
    if (end_of_stream) {
        handleDrainRequest();
        return;
    }

    if (mEncodeRequests.empty()) {
        setState(State::WAITING_FOR_INPUT_FRAME);
        return;
    }

    // Schedule the next buffer to be encoded.
    mTaskRunner->PostTask(FROM_HERE,
                          ::base::BindOnce(&V4L2Encoder::handleEncodeRequest, mWeakThis));
}

void V4L2Encoder::handleFlushRequest() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    // Stop the device poll thread.
    stopDevicePoll();

    // Stop streaming on the V4L2 device, which stops all currently queued encode operations and
    // releases all buffers currently in use by the device.
    for (auto& queue : {mInputQueue, mOutputQueue}) {
        if (queue && queue->isStreaming() && !queue->streamoff()) {
            ALOGE("Failed to stop streaming on the device queue");
            onError();
        }
    }

    // Clear all outstanding encode requests and references to input and output queue buffers.
    while (!mEncodeRequests.empty()) {
        mEncodeRequests.pop();
    }
    for (auto& buf : mInputBuffers) {
        buf = nullptr;
    }
    for (auto& buf : mOutputBuffers) {
        buf = nullptr;
    }

    // Streaming and polling on the V4L2 device input and output queues will be resumed once new
    // encode work is queued.
    if (mState != State::ERROR) {
        setState(State::WAITING_FOR_INPUT_FRAME);
    }
}

void V4L2Encoder::handleDrainRequest() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mState == State::DRAINING || mState == State::ERROR) {
        return;
    }

    setState(State::DRAINING);

    // If we're not streaming we can consider the request completed immediately.
    if (!mInputQueue->isStreaming()) {
        onDrainDone(true);
        return;
    }

    struct v4l2_encoder_cmd cmd;
    memset(&cmd, 0, sizeof(v4l2_encoder_cmd));
    cmd.cmd = V4L2_ENC_CMD_STOP;
    if (mDevice->ioctl(VIDIOC_ENCODER_CMD, &cmd) != 0) {
        ALOGE("Failed to stop encoder");
        onDrainDone(false);
        return;
    }
    ALOGV("%s(): Sent STOP command to encoder", __func__);
}

void V4L2Encoder::onDrainDone(bool done) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mState == State::DRAINING || mState == State::ERROR);

    if (mState == State::ERROR) {
        return;
    }

    if (!done) {
        ALOGE("draining the encoder failed");
        mDrainDoneCb.Run(false);
        onError();
        return;
    }

    ALOGV("Draining done");
    mDrainDoneCb.Run(true);

    // Draining the encoder is done, we can now start encoding again.
    if (!mEncodeRequests.empty()) {
        setState(State::ENCODING);
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(&V4L2Encoder::handleEncodeRequest, mWeakThis));
    } else {
        setState(State::WAITING_FOR_INPUT_FRAME);
    }
}

bool V4L2Encoder::configureInputFormat(bool ubwc) {
    ALOGV("%s(ubwc %d)", __func__, ubwc);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mInputQueue->isStreaming());

    // One plane of NV12 (or UBWC NV12, the same as the QTI gralloc lays it out); the device
    // chooses stride and scanlines.
    // An image grid reads whole 512x512 tiles: the input planes are padded to 512 (NV12_512),
    // as the QTI HEIC encoder feeds them, or the firmware reads past the buffer end.
    const uint32_t fourcc = ubwc ? kV4L2PixFmtNV12Ubwc
                                 : mGrid ? kV4L2PixFmtNV12_512 : V4L2_PIX_FMT_NV12;
    std::optional<struct v4l2_format> format = mInputQueue->setFormat(fourcc, mVisibleSize, 0, 0);
    if (!format || format->fmt.pix_mp.pixelformat != fourcc) {
        ALOGE("Failed to set the %s input format (errno %d)", fourccToString(fourcc).c_str(),
              errno);
        return false;
    }
    const v4l2_pix_format_mplane& pix = format->fmt.pix_mp;
    if (pix.num_planes != 1 || pix.width < static_cast<uint32_t>(mVisibleSize.width) ||
        pix.height < static_cast<uint32_t>(mVisibleSize.height)) {
        ALOGE("Unusable input format %ux%u, %u planes", pix.width, pix.height, pix.num_planes);
        return false;
    }
    mDeviceInputLayout.stride = pix.plane_fmt[0].bytesperline;
    mDeviceInputLayout.scanlines = pix.height;
    mDeviceInputLayout.sizeImage = pix.plane_fmt[0].sizeimage;
    mDeviceInputLayout.ubwc = ubwc;
    if (mDeviceInputLayout.sizeImage <
        mDeviceInputLayout.stride * mDeviceInputLayout.scanlines * 3 / 2) {
        ALOGE("Input size image %u too small for stride %u x %u", mDeviceInputLayout.sizeImage,
              mDeviceInputLayout.stride, mDeviceInputLayout.scanlines);
        return false;
    }

    auto layout = V4L2Device::v4L2FormatToVideoFrameLayout(*format);
    if (layout) mInputLayout = layout.value();
    mInputCodedSize = ui::Size(pix.width, pix.height);

    // The visible rectangle.
    struct v4l2_selection selection;
    memset(&selection, 0, sizeof(selection));
    selection.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    selection.target = V4L2_SEL_TGT_CROP;
    selection.r.width = mVisibleSize.width;
    selection.r.height = mVisibleSize.height;
    if (mDevice->ioctl(VIDIOC_S_SELECTION, &selection) != 0) {
        ALOGE("Failed to set the visible rectangle %dx%d", mVisibleSize.width,
              mVisibleSize.height);
        return false;
    }
    if (selection.r.width != static_cast<uint32_t>(mVisibleSize.width) ||
        selection.r.height != static_cast<uint32_t>(mVisibleSize.height)) {
        ALOGW("Visible rectangle adjusted to %ux%u", selection.r.width, selection.r.height);
    }

    // The input format can change the bitstream buffer size.
    auto outputFormat = mOutputQueue->getFormat();
    if (outputFormat.first) {
        mOutputBufferSize = std::max<uint32_t>(
                outputFormat.first->fmt.pix_mp.plane_fmt[0].sizeimage,
                minOutputBufferSize(mVisibleSize));
    }
    return true;
}

bool V4L2Encoder::configureOutputFormat(C2Config::profile_t outputProfile) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mOutputQueue->isStreaming());

    // sizeimage 0: the driver's own bitstream buffer size. A quarter turn swaps the coded size.
    ui::Size codedSize = mVisibleSize;
    if (mRotation == 90 || mRotation == 270) {
        codedSize = ui::Size(mVisibleSize.height, mVisibleSize.width);
    }
    auto format = mOutputQueue->setFormat(V4L2Device::c2ProfileToV4L2PixFmt(outputProfile, false),
                                          codedSize, 0);
    if (!format) {
        ALOGE("Failed to set output format to %s (errno %d)", profileToString(outputProfile),
              errno);
        return false;
    }
    mOutputBufferSize = std::max<uint32_t>(format->fmt.pix_mp.plane_fmt[0].sizeimage,
                                           minOutputBufferSize(mVisibleSize));
    return true;
}

bool V4L2Encoder::configureDevice(const EncoderConfig& c) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    const bool h264 = isH264(c.profile);
    const bool hevc = isHevc(c.profile);
    const bool vp8 = isVp8(c.profile);

    // Newer kernels give the node the standard rate control controls (standard QP, CQ and layer
    // semantics). Older ones pass the driver's controls of the same IDs through, with the
    // driver's meaning: packed QP ranges, CQ = 5.
    const bool stdRc = mDevice->isCtrlExposed(V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY);
    ALOGI("%s rate control controls", stdRc ? "standard" : "driver");

    // Profile and level.
    if (h264) {
        const int32_t profile = h264Profile(c.profile);
        if (profile < 0 || !setCtrl(V4L2_CID_MPEG_VIDEO_H264_PROFILE, profile, true)) return false;
        const int32_t level = h264Level(c.level);
        if (level >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_H264_LEVEL, level);
    } else if (hevc) {
        const int32_t profile = hevcProfile(c.profile);
        if (profile < 0 || !setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_PROFILE, profile, true)) return false;
        auto [level, tier] = hevcLevel(c.level);
        if (level >= 0) {
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_TIER, tier);
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_LEVEL, level);
        }
    } else if (isVp8(c.profile)) {
        setCtrl(V4L2_CID_MPEG_VIDEO_VP8_PROFILE, c.profile - C2Config::PROFILE_VP8_0);
        // The firmware takes the VP8 version from the driver's level, which defaults to version
        // 3 (bilinear prediction, simple loop filter); profile N is version N.
        setCtrl(kVidcBase + 20, 1 + (c.profile - C2Config::PROFILE_VP8_0));
    }

    // Rate control. Intra refresh and LTR only work under CBR in this firmware.
    int32_t rc = kVidcRcVbr;
    if (c.bitrateMode == C2Config::BITRATE_IGNORE) {
        rc = stdRc ? V4L2_MPEG_VIDEO_BITRATE_MODE_CQ : kVidcRcCq;
    } else if (c.bitrateMode == C2Config::BITRATE_CONST ||
               c.bitrateMode == C2Config::BITRATE_CONST_SKIP_ALLOWED ||
               c.intraRefreshPeriod > 0 || c.ltrCount > 0) {
        rc = kVidcRcCbr;
    }
    if (!setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, rc, true)) return false;
    // CBR that may skip frames is the driver's CBR_VFR, as the platform encoders map it.
    if (c.bitrateMode == C2Config::BITRATE_CONST_SKIP_ALLOWED && stdRc &&
        mDevice->isCtrlExposed(kVidcRcModeExt)) {
        setCtrl(kVidcRcModeExt, kVidcRcExtCbrVfr);
    }
    // Must follow the mode: the driver takes the mode when rate control is enabled.
    setCtrl(V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1);
    if (c.bitrateMode == C2Config::BITRATE_IGNORE) {
        setCtrl(stdRc ? V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY : kVidcCompressionQuality,
                static_cast<int32_t>(std::clamp(c.quality, 1u, 100u)));
    } else {
        if (!setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, static_cast<int32_t>(c.bitrate), true))
            return false;
    }

    // Key frames: |keyFramePeriod| frames per GOP, 0 = only the first (the node translates).
    if (!setCtrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, static_cast<int32_t>(c.keyFramePeriod))) {
        ALOGW("No GOP size control");
    }

    if (h264 || hevc) {
        setCtrl(V4L2_CID_MPEG_VIDEO_HEADER_MODE,
                V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
        setCtrl(V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR, c.prependHeaders ? 1 : 0);
        setCtrl(V4L2_CID_MPEG_VIDEO_B_FRAMES, static_cast<int32_t>(c.bFrames));
    }

    // QP bounds and initial QPs.
    if (stdRc) {
        // Per frame type, standard meaning.
        struct QpCtrls { uint32_t minI, maxI, minP, maxP, minB, maxB, initI, initP, initB; };
        static const QpCtrls kH264 = {
                V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MAX_QP,
                V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MAX_QP,
                V4L2_CID_MPEG_VIDEO_H264_B_FRAME_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_B_FRAME_MAX_QP,
                V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP,     V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP,
                V4L2_CID_MPEG_VIDEO_H264_B_FRAME_QP};
        static const QpCtrls kHevc = {
                V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_MAX_QP,
                V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_MAX_QP,
                V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_MAX_QP,
                V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP,     V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP,
                V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP};
        if (h264 || hevc) {
            const QpCtrls& q = h264 ? kH264 : kHevc;
            if (c.minQpI >= 0) setCtrl(q.minI, c.minQpI);
            if (c.maxQpI >= 0) setCtrl(q.maxI, c.maxQpI);
            if (c.minQpP >= 0) setCtrl(q.minP, c.minQpP);
            if (c.maxQpP >= 0) setCtrl(q.maxP, c.maxQpP);
            if (c.minQpB >= 0) setCtrl(q.minB, c.minQpB);
            if (c.maxQpB >= 0) setCtrl(q.maxB, c.maxQpB);
            if (c.initQpI >= 0) setCtrl(q.initI, c.initQpI);
            if (c.initQpP >= 0) setCtrl(q.initP, c.initQpP);
            if (c.initQpB >= 0) setCtrl(q.initB, c.initQpB);
        } else if (vp8) {
            // One range for all frame types: the tightest of the requested ones.
            int32_t lo = std::max({c.minQpI, c.minQpP, c.minQpB});
            int32_t hi = -1;
            for (int32_t v : {c.maxQpI, c.maxQpP, c.maxQpB}) {
                if (v >= 0) hi = hi < 0 ? v : std::min(hi, v);
            }
            if (lo >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_VPX_MIN_QP, lo);
            if (hi >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_VPX_MAX_QP, hi);
            if (c.initQpI >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_VPX_I_FRAME_QP, c.initQpI);
            if (c.initQpP >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_VPX_P_FRAME_QP, c.initQpP);
        }
    } else {
        // Packed I | P << 8 | B << 16 for every codec; unset fields take the full range.
        auto pack = [](int32_t i, int32_t p, int32_t b, int32_t dflt) {
            auto v = [dflt](int32_t x) { return static_cast<uint32_t>(x < 0 ? dflt : x) & 0xff; };
            return static_cast<int32_t>(v(i) | (v(p) << 8) | (v(b) << 16));
        };
        const int32_t qpMax = vp8 ? 127 : 51;
        const int32_t qpMin = vp8 ? 0 : 1;
        if (c.minQpI >= 0 || c.minQpP >= 0 || c.minQpB >= 0) {
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, pack(c.minQpI, c.minQpP, c.minQpB, qpMin));
        }
        if (c.maxQpI >= 0 || c.maxQpP >= 0 || c.maxQpB >= 0) {
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, pack(c.maxQpI, c.maxQpP, c.maxQpB, qpMax));
        }
        if (c.initQpI >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP, c.initQpI);
        if (c.initQpP >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP, c.initQpP);
        if (c.initQpB >= 0) setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP, c.initQpB);
    }
    mStdRc = stdRc;
    mH264 = h264;
    mVp8 = vp8;

    // Intra refresh: the whole picture every |intraRefreshPeriod| frames.
    if (c.intraRefreshPeriod > 0) {
        if (stdRc) {
            setCtrl(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE,
                    V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_RANDOM);
            setCtrl(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD,
                    static_cast<int32_t>(c.intraRefreshPeriod));
        } else {
            setCtrl(kVidcIntraRefreshRandom, static_cast<int32_t>(c.intraRefreshPeriod));
        }
    }

    // Temporal layers (hierarchical P).
    if ((h264 || hevc) && c.temporalLayers > 1) {
        const int32_t layers = static_cast<int32_t>(c.temporalLayers);
        if (h264 && stdRc) {
            setCtrl(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING, 1);
            setCtrl(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_TYPE,
                    V4L2_MPEG_VIDEO_H264_HIERARCHICAL_CODING_P);
            setCtrl(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_LAYER, layers);
        } else {
            if (!stdRc) setCtrl(kVidcMaxHierCodingLayer, layers);
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE,
                    V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_P);
            setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER, layers);
        }
        // Per-layer bit rates (standard controls only): the C2 ratios are cumulative up to each
        // layer, the last layer takes the rest.
        if (stdRc && !c.layerBitrateRatios.empty()) {
            static const uint32_t kH264Br[] = {
                    V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L0_BR,
                    V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L1_BR,
                    V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L2_BR,
                    V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L3_BR,
                    V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L4_BR,
                    V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L5_BR};
            static const uint32_t kHevcBr[] = {
                    V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L0_BR,
                    V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L1_BR,
                    V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L2_BR,
                    V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L3_BR,
                    V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L4_BR,
                    V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L5_BR};
            const uint32_t* br = h264 ? kH264Br : kHevcBr;
            float prev = 0.0f;
            for (int32_t i = 0; i < layers && i < 6; ++i) {
                float cum = i < static_cast<int32_t>(c.layerBitrateRatios.size())
                                    ? c.layerBitrateRatios[i]
                                    : 1.0f;
                cum = std::clamp(cum, prev, 1.0f);
                setCtrl(br[i], static_cast<int32_t>((cum - prev) * c.bitrate));
                prev = cum;
            }
        }
    }

    if ((h264 || hevc) && c.ltrCount > 0) {
        setCtrl(stdRc ? V4L2_CID_MPEG_VIDEO_LTR_COUNT : kVidcLtrCount,
                static_cast<int32_t>(c.ltrCount));
    }

    // VUI colour description.
    if (c.colorRange || c.colorPrimaries || c.colorTransfer || c.colorMatrix) {
        setCtrl(kVidcFullRange, c.colorRange == C2Color::RANGE_FULL ? 1 : 0);
        setCtrl(kVidcColorSpace, isoPrimaries(c.colorPrimaries));
        setCtrl(kVidcTransferChars, isoTransfer(c.colorTransfer));
        setCtrl(kVidcMatrixCoeffs, isoMatrix(c.colorMatrix));
    }

    if (c.rotation) setCtrl(V4L2_CID_ROTATE, c.rotation);
    if (c.hFlip) setCtrl(V4L2_CID_HFLIP, 1);
    if (c.vFlip) setCtrl(V4L2_CID_VFLIP, 1);
    if (c.lowLatency) setCtrl(kVidcLowLatency, 1);

    if ((h264 || hevc) && c.sliceMode != 0 && c.sliceSize > 0) {
        if (c.sliceMode == 1) {
            setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                    V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_MB);
            setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_MB, static_cast<int32_t>(c.sliceSize));
        } else {
            setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                    V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_BYTES);
            setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_BYTES, static_cast<int32_t>(c.sliceSize));
        }
    }
    if (h264 && c.entropyMode >= 0) {
        setCtrl(V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
                c.entropyMode ? V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC
                              : V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC);
    }
    if (c.vbvDelayMs > 0) setCtrl(V4L2_CID_MPEG_VIDEO_VBV_DELAY, static_cast<int32_t>(c.vbvDelayMs));
    // Regions of interest have to be enabled before streaming: one neutral rectangle does it.
    mRoi = false;
    if (c.roi && (h264 || hevc) && mDevice->isCtrlExposed(kVidcRoiRects)) {
        mRoi = setRoiRects({{0, 0, 16, 16, 0}});
        ALOGI("regions of interest %s", mRoi ? "on" : "unavailable");
    }
    // Codec2 priority 0 is real time, 1 best effort; the driver's control is a real-time switch.
    if (c.priority >= 0) setCtrl(kVidcPriority, c.priority == 0 ? 1 : 0);
    if (c.operatingRate > 0) {
        // Q16 frames per second.
        setCtrl(kVidcOperatingRate,
                static_cast<int32_t>(std::min(c.operatingRate, 32767.0f) * 65536.0f));
    }
    return true;
}

bool V4L2Encoder::startDevicePoll() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!mDevice->startPolling(mTaskRunner,
                               ::base::BindRepeating(&V4L2Encoder::serviceDeviceTask, mWeakThis),
                               ::base::BindRepeating(&V4L2Encoder::onPollError, mWeakThis))) {
        ALOGE("Device poll thread failed to start");
        onError();
        return false;
    }

    ALOGV("Device poll started");
    return true;
}

bool V4L2Encoder::stopDevicePoll() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!mDevice->stopPolling()) {
        ALOGE("Failed to stop polling on the device");
        onError();
        return false;
    }

    ALOGV("Device poll stopped");
    return true;
}

void V4L2Encoder::onPollError() {
    ALOGV("%s()", __func__);
    onError();
}

void V4L2Encoder::serviceDeviceTask(bool /*event*/) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mState != State::UNINITIALIZED);

    if (mState == State::ERROR) {
        return;
    }

    // Dequeue completed input (VIDEO_OUTPUT) buffers, and recycle to the free list.
    while (mInputQueue->queuedBuffersCount() > 0) {
        if (!dequeueInputBuffer()) break;
    }

    // Dequeue completed output (VIDEO_CAPTURE) buffers, and recycle to the free list.
    while (mOutputQueue->queuedBuffersCount() > 0) {
        if (!dequeueOutputBuffer()) break;
    }

    ALOGV("%s() - done", __func__);
}

bool V4L2Encoder::enqueueInputBuffer(std::unique_ptr<InputFrame> frame) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mInputQueue->freeBuffersCount() > 0);
    ALOG_ASSERT(mState == State::ENCODING);
    ALOG_ASSERT(frame);

    auto format = frame->pixelFormat();
    auto& planes = frame->planes();
    auto index = frame->index();
    auto timestamp = frame->timestamp();

    ALOGV("%s(): queuing input buffer (index: %" PRId64 ")", __func__, index);

    auto buffer = mInputQueue->getFreeBuffer();
    if (!buffer) {
        ALOGE("Failed to get free buffer from device input queue");
        return false;
    }

    // Mark the buffer with the frame's timestamp so we can identify the associated output buffers.
    buffer->setTimeStamp(
            {.tv_sec = static_cast<time_t>(timestamp / ::base::Time::kMicrosecondsPerSecond),
             .tv_usec = static_cast<time_t>(timestamp % ::base::Time::kMicrosecondsPerSecond)});
    size_t bufferId = buffer->bufferId();

    // Regions of interest apply to the next frame queued.
    if (mRoi && !frame->roi().empty()) setRoiRects(frame->roi());

    // One plane: the picture starts |offset| bytes into the buffer (data_offset, which the
    // driver passes to the firmware) and the device reads sizeimage bytes from there.
    std::vector<int> fds = frame->fds();
    fds.resize(1);
    const uint32_t offset = planes.empty() ? 0 : planes[0].mOffset;
    const uint32_t bytesUsed = offset + mDeviceInputLayout.sizeImage;
    buffer->setPlaneDataOffset(0, offset);
    buffer->setPlaneSize(0, bytesUsed);
    buffer->setPlaneBytesUsed(0, bytesUsed);
    (void)format;

    if (!std::move(*buffer).queueDMABuf(fds)) {
        ALOGE("Failed to queue input buffer using QueueDMABuf");
        onError();
        return false;
    }

    ALOGV("Queued buffer in input queue (index: %" PRId64 ", timestamp: %" PRId64
          ", bufferId: %zu)",
          index, timestamp, bufferId);

    ALOG_ASSERT(!mInputBuffers[bufferId]);
    mInputBuffers[bufferId] = std::move(frame);

    return true;
}

bool V4L2Encoder::enqueueOutputBuffer() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mOutputQueue->freeBuffersCount() > 0);

    auto buffer = mOutputQueue->getFreeBuffer();
    if (!buffer) {
        ALOGE("Failed to get free buffer from device output queue");
        onError();
        return false;
    }

    std::unique_ptr<BitstreamBuffer> bitstreamBuffer;
    mFetchOutputBufferCb.Run(mOutputBufferSize, &bitstreamBuffer);
    if (!bitstreamBuffer) {
        ALOGE("Failed to fetch output block");
        onError();
        return false;
    }

    size_t bufferId = buffer->bufferId();

    std::vector<int> fds;
    fds.push_back(bitstreamBuffer->dmabuf->handle()->data[0]);
    if (!std::move(*buffer).queueDMABuf(fds)) {
        ALOGE("Failed to queue output buffer using QueueDMABuf");
        onError();
        return false;
    }

    ALOG_ASSERT(!mOutputBuffers[bufferId]);
    mOutputBuffers[bufferId] = std::move(bitstreamBuffer);
    ALOGV("%s(): Queued buffer in output queue (bufferId: %zu)", __func__, bufferId);
    return true;
}

bool V4L2Encoder::dequeueInputBuffer() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mState != State::UNINITIALIZED);
    ALOG_ASSERT(mInputQueue->queuedBuffersCount() > 0);

    if (mState == State::ERROR) {
        return false;
    }

    bool success;
    V4L2ReadableBufferRef buffer;
    std::tie(success, buffer) = mInputQueue->dequeueBuffer();
    if (!success) {
        ALOGE("Failed to dequeue buffer from input queue");
        onError();
        return false;
    }
    if (!buffer) {
        // No more buffers ready to be dequeued in input queue.
        return false;
    }

    uint64_t index = mInputBuffers[buffer->bufferId()]->index();
    int64_t timestamp = buffer->getTimeStamp().tv_usec +
                        buffer->getTimeStamp().tv_sec * ::base::Time::kMicrosecondsPerSecond;
    ALOGV("Dequeued buffer from input queue (index: %" PRId64 ", timestamp: %" PRId64
          ", bufferId: %zu)",
          index, timestamp, buffer->bufferId());

    mInputBuffers[buffer->bufferId()] = nullptr;

    mInputBufferDoneCb.Run(index);

    // If we previously used up all input queue buffers we can start encoding again now.
    if ((mState == State::WAITING_FOR_V4L2_BUFFER) && !mEncodeRequests.empty()) {
        setState(State::ENCODING);
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(&V4L2Encoder::handleEncodeRequest, mWeakThis));
    }

    return true;
}

bool V4L2Encoder::dequeueOutputBuffer() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mState != State::UNINITIALIZED);
    ALOG_ASSERT(mOutputQueue->queuedBuffersCount() > 0);

    if (mState == State::ERROR) {
        return false;
    }

    bool success;
    V4L2ReadableBufferRef buffer;
    std::tie(success, buffer) = mOutputQueue->dequeueBuffer();
    if (!success) {
        ALOGE("Failed to dequeue buffer from output queue");
        onError();
        return false;
    }
    if (!buffer) {
        // No more buffers ready to be dequeued in output queue.
        return false;
    }

    size_t encodedDataSize = buffer->getPlaneBytesUsed(0) - buffer->getPlaneDataOffset(0);
    ::base::TimeDelta timestamp = ::base::TimeDelta::FromMicroseconds(
            buffer->getTimeStamp().tv_usec +
            buffer->getTimeStamp().tv_sec * ::base::Time::kMicrosecondsPerSecond);

    ALOGV("Dequeued buffer from output queue (timestamp: %" PRId64
          ", bufferId: %zu, data size: %zu, EOS: %d)",
          timestamp.InMicroseconds(), buffer->bufferId(), encodedDataSize, buffer->isLast());

    if (!mOutputBuffers[buffer->bufferId()]) {
        ALOGE("Failed to find output block associated with output buffer");
        onError();
        return false;
    }

    std::unique_ptr<BitstreamBuffer> bitstreamBuffer =
            std::move(mOutputBuffers[buffer->bufferId()]);
    // Empty buffers (the header-only buffer, frames the rate control skipped) carry nothing.
    if (encodedDataSize > 0) {
        mOutputBufferDoneCb.Run(encodedDataSize, timestamp.InMicroseconds(), buffer->isKeyframe(),
                                std::move(bitstreamBuffer));
    }

    // If the buffer is marked as last and we were flushing the encoder, flushing is now done.
    if ((mState == State::DRAINING) && buffer->isLast()) {
        onDrainDone(true);
        // Start the encoder again.
        struct v4l2_encoder_cmd cmd;
        memset(&cmd, 0, sizeof(v4l2_encoder_cmd));
        cmd.cmd = V4L2_ENC_CMD_START;
        if (mDevice->ioctl(VIDIOC_ENCODER_CMD, &cmd) != 0) {
            ALOGE("Failed to restart encoder after draining (V4L2_ENC_CMD_START)");
            onError();
            return false;
        }
    }

    // Queue a new output buffer to replace the one we dequeued.
    buffer = nullptr;
    enqueueOutputBuffer();

    return true;
}

bool V4L2Encoder::createInputBuffers() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mInputQueue->isStreaming());
    ALOG_ASSERT(mInputBuffers.empty());

    // No memory is allocated here, we just generate a list of buffers on the input queue, which
    // will hold memory handles to the real buffers.
    if (mInputQueue->allocateBuffers(mInputBufferCount, V4L2_MEMORY_DMABUF) < mInputBufferCount) {
        ALOGE("Failed to create V4L2 input buffers.");
        return false;
    }

    mInputBuffers.resize(mInputQueue->allocatedBuffersCount());
    // The driver may give more buffers than asked for (its minimum, more for B frames or high
    // frame rates). The firmware keeps some input frames back (B frames wait for their forward
    // reference), so the client needs as many frames in flight as there are buffers: report the
    // real count, which also sizes the input converter's pool.
    mInputBufferCount = mInputBuffers.size();
    return true;
}

bool V4L2Encoder::createOutputBuffers() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mOutputQueue->isStreaming());
    ALOG_ASSERT(mOutputBuffers.empty());

    // No memory is allocated here, we just generate a list of buffers on the output queue, which
    // will hold memory handles to the real buffers.
    if (mOutputQueue->allocateBuffers(mOutputBufferCount, V4L2_MEMORY_DMABUF) <
        mOutputBufferCount) {
        ALOGE("Failed to create V4L2 output buffers.");
        return false;
    }

    mOutputBuffers.resize(mOutputQueue->allocatedBuffersCount());
    return true;
}

void V4L2Encoder::destroyInputBuffers() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mInputQueue->isStreaming());

    if (!mInputQueue || mInputQueue->allocatedBuffersCount() == 0) return;
    mInputQueue->deallocateBuffers();
    mInputBuffers.clear();
}

void V4L2Encoder::destroyOutputBuffers() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mOutputQueue->isStreaming());

    if (!mOutputQueue || mOutputQueue->allocatedBuffersCount() == 0) return;
    mOutputQueue->deallocateBuffers();
    mOutputBuffers.clear();
}

void V4L2Encoder::onError() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mState != State::ERROR) {
        setState(State::ERROR);
        mErrorCb.Run();
    }
}

void V4L2Encoder::setState(State state) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    // Check whether the state change is valid.
    switch (state) {
    case State::UNINITIALIZED:
        break;
    case State::WAITING_FOR_INPUT_FRAME:
        ALOG_ASSERT(mState != State::ERROR);
        break;
    case State::WAITING_FOR_V4L2_BUFFER:
        ALOG_ASSERT(mState == State::ENCODING);
        break;
    case State::ENCODING:
        ALOG_ASSERT(mState == State::WAITING_FOR_INPUT_FRAME ||
                    mState == State::WAITING_FOR_V4L2_BUFFER || mState == State::DRAINING);
        break;
    case State::DRAINING:
        ALOG_ASSERT(mState == State::ENCODING || mState == State::WAITING_FOR_INPUT_FRAME);
        break;
    case State::ERROR:
        break;
    }

    ALOGV("Changed encoder state from %s to %s", stateToString(mState), stateToString(state));
    mState = state;
}

const char* V4L2Encoder::stateToString(State state) {
    switch (state) {
    case State::UNINITIALIZED:
        return "UNINITIALIZED";
    case State::WAITING_FOR_INPUT_FRAME:
        return "WAITING_FOR_INPUT_FRAME";
    case State::WAITING_FOR_V4L2_BUFFER:
        return "WAITING_FOR_V4L2_BUFFER";
    case State::ENCODING:
        return "ENCODING";
    case State::DRAINING:
        return "DRAINING";
    case State::ERROR:
        return "ERROR";
    }
}

}  // namespace android
