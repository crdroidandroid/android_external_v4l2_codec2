// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "DecodeInterface"

#include <v4l2_codec2/components/DecodeInterface.h>

#include <C2PlatformSupport.h>
#include <SimpleC2Interface.h>
#include <android/hardware/graphics/common/1.0/types.h>
#include <log/log.h>
#include <media/stagefright/foundation/MediaDefs.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/plugin_store/V4L2AllocatorId.h>

namespace android {

// Field list of the vendor parameter struct declared in DecodeInterface.h.
const std::vector<C2FieldDescriptor> C2V4L2DecPictureOrderStruct::FieldList() {
    return {C2FieldDescriptor(&((C2V4L2DecPictureOrderStruct*)(nullptr))->enable, "enable")};
}

namespace {

C2R PictureOrderSetter(bool /* mayBlock */, C2InterfaceHelper::C2P<C2V4L2DecPictureOrderTuning>& me) {
    return me.F(me.v.enable).validatePossible(me.v.enable);
}

C2R MaxPictureSizeSetter(bool /* mayBlock */,
                         C2InterfaceHelper::C2P<C2StreamMaxPictureSizeTuning::output>& me) {
    C2R res = me.F(me.v.width).validatePossible(me.v.width);
    return res.plus(me.F(me.v.height).validatePossible(me.v.height));
}

// HDR dynamic metadata is opaque per-frame data; any value is fine.
template <typename T>
C2R HdrDynamicInfoSetter(bool /* mayBlock */, C2InterfaceHelper::C2P<T>& /* me */) {
    return C2R::Ok();
}

constexpr size_t k1080pArea = 1920 * 1088;
constexpr size_t k4KArea = 3840 * 2160;
// Input bitstream buffer size for up to 1080p streams.
// Set it to 2MB since it is possible for the encoded bitstream to exceed the size of 1MB
// when using higher bitrates, like 1Mb/s on slower devices. Also, this brings up compability
// with the Chrome browser as it is using 2MB buffer size for a 1080p stream, ref:
// https://source.chromium.org/chromium/chromium/src/+/main:media/gpu/gpu_video_encode_accelerator_helpers.cc;l=25
constexpr size_t kInputBufferSizeFor1080p = 16 * 1024 * 1024;  // 16MB
// Input bitstream buffer size for up to 4k streams.
constexpr size_t kInputBufferSizeFor4K = 4 * kInputBufferSizeFor1080p;

size_t calculateInputBufferSize(size_t area) {
    if (area > k4KArea) {
        ALOGW("Input buffer size for video size (%zu) larger than 4K (%zu) might be too small.",
              area, k4KArea);
    }

    // Enlarge the input buffer for 4k video
    if (area > k1080pArea) return kInputBufferSizeFor4K;
    return kInputBufferSizeFor1080p;
}
}  // namespace

// static
C2R DecodeInterface::ProfileLevelSetter(bool /* mayBlock */,
                                        C2P<C2StreamProfileLevelInfo::input>& info) {
    return info.F(info.v.profile)
            .validatePossible(info.v.profile)
            .plus(info.F(info.v.level).validatePossible(info.v.level));
}

// static
C2R DecodeInterface::HdrStaticInfoSetter(bool /* mayBlock */,
                                         C2P<C2StreamHdrStaticInfo::output>& me) {
    // Same bounds as the fields declared below; values come from the container.
#define CLAMP_HDR_FIELD(field, max)                                  \
    if (me.v.field > (max)) me.set().field = (max);               \
    else if (me.v.field < 0) me.set().field = 0;
    CLAMP_HDR_FIELD(mastering.red.x, 1)
    CLAMP_HDR_FIELD(mastering.red.y, 1)
    CLAMP_HDR_FIELD(mastering.green.x, 1)
    CLAMP_HDR_FIELD(mastering.green.y, 1)
    CLAMP_HDR_FIELD(mastering.blue.x, 1)
    CLAMP_HDR_FIELD(mastering.blue.y, 1)
    CLAMP_HDR_FIELD(mastering.white.x, 1)
    CLAMP_HDR_FIELD(mastering.white.y, 1)
    CLAMP_HDR_FIELD(mastering.maxLuminance, 65535.0)
    CLAMP_HDR_FIELD(mastering.minLuminance, 6.5535)
    CLAMP_HDR_FIELD(maxCll, 65535.0)
    CLAMP_HDR_FIELD(maxFall, 65535.0)
#undef CLAMP_HDR_FIELD
    return C2R::Ok();
}

// static
template <uint32_t kDelay>
C2R DecodeInterface::OutputDelaySetter(bool /* mayBlock */, C2P<C2PortDelayTuning::output>& me,
                                       const C2P<C2GlobalLowLatencyModeTuning>& lowLatency) {
    // In low-latency mode the decoder hands out every frame as soon as it is
    // decoded, so the client need not queue ahead of the output.
    me.set().value = lowLatency.v.value ? 0u : kDelay;
    return C2R::Ok();
}

// static
C2R DecodeInterface::SizeSetter(bool /* mayBlock */,
                                C2P<C2StreamPictureSizeInfo::output>& videoSize) {
    return videoSize.F(videoSize.v.width)
            .validatePossible(videoSize.v.width)
            .plus(videoSize.F(videoSize.v.height).validatePossible(videoSize.v.height));
}

C2R DecodeInterface::InputSizeSetter(bool /* mayBlock */,
                                     C2P<C2StreamMaxBufferSizeInfo::input>& inputSize) {
    return inputSize.F(inputSize.v.value).validatePossible(inputSize.v.value);
}

// static
template <typename T>
C2R DecodeInterface::DefaultColorAspectsSetter(bool /* mayBlock */, C2P<T>& def) {
    if (def.v.range > C2Color::RANGE_OTHER) {
        def.set().range = C2Color::RANGE_OTHER;
    }
    if (def.v.primaries > C2Color::PRIMARIES_OTHER) {
        def.set().primaries = C2Color::PRIMARIES_OTHER;
    }
    if (def.v.transfer > C2Color::TRANSFER_OTHER) {
        def.set().transfer = C2Color::TRANSFER_OTHER;
    }
    if (def.v.matrix > C2Color::MATRIX_OTHER) {
        def.set().matrix = C2Color::MATRIX_OTHER;
    }
    return C2R::Ok();
}

// static
C2R DecodeInterface::MergedColorAspectsSetter(bool /* mayBlock */,
                                              C2P<C2StreamColorAspectsInfo::output>& merged,
                                              const C2P<C2StreamColorAspectsTuning::output>& def,
                                              const C2P<C2StreamColorAspectsInfo::input>& coded) {
    // Take coded values for all specified fields, and default values for unspecified ones.
    merged.set().range = coded.v.range == RANGE_UNSPECIFIED ? def.v.range : coded.v.range;
    merged.set().primaries =
            coded.v.primaries == PRIMARIES_UNSPECIFIED ? def.v.primaries : coded.v.primaries;
    merged.set().transfer =
            coded.v.transfer == TRANSFER_UNSPECIFIED ? def.v.transfer : coded.v.transfer;
    merged.set().matrix = coded.v.matrix == MATRIX_UNSPECIFIED ? def.v.matrix : coded.v.matrix;
    return C2R::Ok();
}

// static
C2R DecodeInterface::MergedColorAspectsPreferDefaultSetter(
        bool /* mayBlock */, C2P<C2StreamColorAspectsInfo::output>& merged,
        const C2P<C2StreamColorAspectsTuning::output>& def,
        const C2P<C2StreamColorAspectsInfo::input>& coded) {
    merged.set().range = def.v.range == RANGE_UNSPECIFIED ? coded.v.range : def.v.range;
    merged.set().primaries =
            def.v.primaries == PRIMARIES_UNSPECIFIED ? coded.v.primaries : def.v.primaries;
    merged.set().transfer =
            def.v.transfer == TRANSFER_UNSPECIFIED ? coded.v.transfer : def.v.transfer;
    merged.set().matrix = def.v.matrix == MATRIX_UNSPECIFIED ? coded.v.matrix : def.v.matrix;
    return C2R::Ok();
}

// static
C2R DecodeInterface::MaxInputBufferSizeCalculator(
        bool /* mayBlock */, C2P<C2StreamMaxBufferSizeInfo::input>& me,
        const C2P<C2StreamPictureSizeInfo::output>& size,
        const C2P<C2StreamMaxPictureSizeTuning::output>& maxSize) {
    // Adaptive playback: room for the largest picture the client announced.
    const uint32_t area = std::max(size.v.width * size.v.height,
                                   maxSize.v.width * maxSize.v.height);
    size_t calculatedSize = calculateInputBufferSize(area);

    if (me.v.value < calculatedSize) me.set().value = calculatedSize;

    return C2R::Ok();
}

DecodeInterface::DecodeInterface(const std::string& name,
                                 const std::shared_ptr<C2ReflectorHelper>& helper,
                                 const SupportedCapabilities& caps)
      : C2InterfaceHelper(helper), mInitStatus(C2_OK), mVideoCodec(caps.codec) {
    ALOGV("%s(%s)", __func__, name.c_str());

    setDerivedInstance(this);

    addParameter(DefineParam(mKind, C2_PARAMKEY_COMPONENT_KIND)
                         .withConstValue(new C2ComponentKindSetting(C2Component::KIND_DECODER))
                         .build());

    std::string inputMime;

    ui::Size maxSize(1, 1);

    std::vector<uint32_t> profiles;
    for (const auto& supportedProfile : caps.supportedProfiles) {
        if (isValidProfileForCodec(mVideoCodec.value(), supportedProfile.profile)) {
            profiles.push_back(static_cast<uint32_t>(supportedProfile.profile));
            maxSize.setWidth(std::max(maxSize.width, supportedProfile.max_resolution.width));
            maxSize.setHeight(std::max(maxSize.height, supportedProfile.max_resolution.height));
        }
    }

    // In case of no supported profile or uninitialized device maxSize is set to default
    if (maxSize == ui::Size(1, 1)) maxSize = ui::Size(4096, 4096);

    if (profiles.empty()) {
        ALOGW("No supported profiles for H264 codec");
        switch (*mVideoCodec) {  //default values used when querry is not supported
        case VideoCodec::H264:
            profiles = {
                    C2Config::PROFILE_AVC_BASELINE,
                    C2Config::PROFILE_AVC_CONSTRAINED_BASELINE,
                    C2Config::PROFILE_AVC_MAIN,
                    C2Config::PROFILE_AVC_HIGH,
            };
            break;
        case VideoCodec::VP8:
            profiles = {C2Config::PROFILE_VP8_0};
            break;
        case VideoCodec::VP9:
            profiles = {C2Config::PROFILE_VP9_0};
            break;
        case VideoCodec::HEVC:
            profiles = {C2Config::PROFILE_HEVC_MAIN};
            break;
        case VideoCodec::AV1:
            profiles = {C2Config::PROFILE_AV1_0};
            break;
        case VideoCodec::MPEG2:
            profiles = {C2Config::PROFILE_MP2V_SIMPLE, C2Config::PROFILE_MP2V_MAIN};
            break;
        }
    }

    uint32_t defaultProfile = caps.defaultProfile;
    if (defaultProfile == C2Config::PROFILE_UNUSED)
        defaultProfile = *std::min_element(profiles.begin(), profiles.end());

    std::vector<unsigned int> levels;
    std::vector<C2Config::level_t> supportedLevels = caps.supportedLevels;
    for (const auto& supportedLevel : supportedLevels) {
        levels.push_back(static_cast<unsigned int>(supportedLevel));
    }

    if (levels.empty()) {
        ALOGE("No supported levels for H264 codec");
        switch (*mVideoCodec) {  //default values used when querry is not supported
        case VideoCodec::H264:
            levels = {C2Config::LEVEL_AVC_1,   C2Config::LEVEL_AVC_1B,  C2Config::LEVEL_AVC_1_1,
                      C2Config::LEVEL_AVC_1_2, C2Config::LEVEL_AVC_1_3, C2Config::LEVEL_AVC_2,
                      C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2, C2Config::LEVEL_AVC_3,
                      C2Config::LEVEL_AVC_3_1, C2Config::LEVEL_AVC_3_2, C2Config::LEVEL_AVC_4,
                      C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2, C2Config::LEVEL_AVC_5,
                      C2Config::LEVEL_AVC_5_1, C2Config::LEVEL_AVC_5_2};
            break;
        case VideoCodec::VP8:
            levels = {C2Config::LEVEL_UNUSED};
            break;
        case VideoCodec::VP9:
            levels = {C2Config::LEVEL_VP9_1,   C2Config::LEVEL_VP9_1_1, C2Config::LEVEL_VP9_2,
                      C2Config::LEVEL_VP9_2_1, C2Config::LEVEL_VP9_3,   C2Config::LEVEL_VP9_3_1,
                      C2Config::LEVEL_VP9_4,   C2Config::LEVEL_VP9_4_1, C2Config::LEVEL_VP9_5,
                      C2Config::LEVEL_VP9_5_1, C2Config::LEVEL_VP9_5_2};
            break;
        case VideoCodec::HEVC:
            levels = {C2Config::LEVEL_HEVC_MAIN_1,   C2Config::LEVEL_HEVC_MAIN_2,
                      C2Config::LEVEL_HEVC_MAIN_2_1, C2Config::LEVEL_HEVC_MAIN_3,
                      C2Config::LEVEL_HEVC_MAIN_3_1, C2Config::LEVEL_HEVC_MAIN_4,
                      C2Config::LEVEL_HEVC_MAIN_4_1, C2Config::LEVEL_HEVC_MAIN_5,
                      C2Config::LEVEL_HEVC_MAIN_5_1, C2Config::LEVEL_HEVC_MAIN_5_2,
                      C2Config::LEVEL_HEVC_MAIN_6,   C2Config::LEVEL_HEVC_MAIN_6_1,
                      C2Config::LEVEL_HEVC_MAIN_6_2};
            break;
        case VideoCodec::AV1:
            levels = {C2Config::LEVEL_AV1_2,   C2Config::LEVEL_AV1_2_1, C2Config::LEVEL_AV1_2_2,
                      C2Config::LEVEL_AV1_2_3, C2Config::LEVEL_AV1_3,   C2Config::LEVEL_AV1_3_1,
                      C2Config::LEVEL_AV1_3_2, C2Config::LEVEL_AV1_3_3, C2Config::LEVEL_AV1_4,
                      C2Config::LEVEL_AV1_4_1, C2Config::LEVEL_AV1_4_2, C2Config::LEVEL_AV1_4_3,
                      C2Config::LEVEL_AV1_5,   C2Config::LEVEL_AV1_5_1, C2Config::LEVEL_AV1_5_2,
                      C2Config::LEVEL_AV1_5_3, C2Config::LEVEL_AV1_6,   C2Config::LEVEL_AV1_6_1,
                      C2Config::LEVEL_AV1_6_2, C2Config::LEVEL_AV1_6_3, C2Config::LEVEL_AV1_7,
                      C2Config::LEVEL_AV1_7_1, C2Config::LEVEL_AV1_7_2, C2Config::LEVEL_AV1_7_3};
            break;
        case VideoCodec::MPEG2:
            levels = {C2Config::LEVEL_MP2V_LOW, C2Config::LEVEL_MP2V_MAIN,
                      C2Config::LEVEL_MP2V_HIGH};
            break;
        }
    }

    uint32_t defaultLevel = caps.defaultLevel;
    if (defaultLevel == C2Config::LEVEL_UNUSED)
        defaultLevel = *std::min_element(levels.begin(), levels.end());

    switch (*mVideoCodec) {
    case VideoCodec::H264:
        inputMime = MEDIA_MIMETYPE_VIDEO_AVC;
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::input(
                                     0u, static_cast<C2Config::profile_t>(defaultProfile),
                                     static_cast<C2Config::level_t>(defaultLevel)))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(ProfileLevelSetter)
                             .build());
        break;

    case VideoCodec::VP8:
        inputMime = MEDIA_MIMETYPE_VIDEO_VP8;
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withConstValue(new C2StreamProfileLevelInfo::input(
                                     0u, C2Config::PROFILE_UNUSED, C2Config::LEVEL_UNUSED))
                             .build());
        break;

    case VideoCodec::VP9:
        inputMime = MEDIA_MIMETYPE_VIDEO_VP9;
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::input(
                                     0u, static_cast<C2Config::profile_t>(defaultProfile),
                                     static_cast<C2Config::level_t>(defaultLevel)))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(ProfileLevelSetter)
                             .build());
        break;

    case VideoCodec::HEVC:
        inputMime = MEDIA_MIMETYPE_VIDEO_HEVC;
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::input(
                                     0u, static_cast<C2Config::profile_t>(defaultProfile),
                                     static_cast<C2Config::level_t>(defaultLevel)))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(ProfileLevelSetter)
                             .build());
        break;

    case VideoCodec::AV1:
        inputMime = MEDIA_MIMETYPE_VIDEO_AV1;
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::input(
                                     0u, static_cast<C2Config::profile_t>(defaultProfile),
                                     static_cast<C2Config::level_t>(defaultLevel)))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(ProfileLevelSetter)
                             .build());
        break;

    case VideoCodec::MPEG2:
        inputMime = MEDIA_MIMETYPE_VIDEO_MPEG2;
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::input(
                                     0u, static_cast<C2Config::profile_t>(defaultProfile),
                                     static_cast<C2Config::level_t>(defaultLevel)))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(ProfileLevelSetter)
                             .build());
        break;
    }

    addParameter(
            DefineParam(mInputFormat, C2_PARAMKEY_INPUT_STREAM_BUFFER_TYPE)
                    .withConstValue(new C2StreamBufferTypeSetting::input(0u, C2BufferData::LINEAR))
                    .build());
    addParameter(
            DefineParam(mInputMemoryUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
                    .withConstValue(new C2StreamUsageTuning::input(
                            0u, static_cast<uint64_t>(android::hardware::graphics::common::V1_0::
                                                              BufferUsage::VIDEO_DECODER)))
                    .build());

    addParameter(DefineParam(mOutputFormat, C2_PARAMKEY_OUTPUT_STREAM_BUFFER_TYPE)
                         .withConstValue(
                                 new C2StreamBufferTypeSetting::output(0u, C2BufferData::GRAPHIC))
                         .build());
    addParameter(DefineParam(mLowLatency, C2_PARAMKEY_LOW_LATENCY_MODE)
                         .withDefault(new C2GlobalLowLatencyModeTuning(false))
                         .withFields({C2F(mLowLatency, value).oneOf({false, true})})
                         .withSetter(Setter<decltype(*mLowLatency)>::NonStrictValueWithNoDeps)
                         .build());

    // QCOM decoder vendor parameters ("vendor.qti-ext-dec-*").
    addParameter(DefineParam(mThumbnailMode, "qti-ext-dec-thumbnail-mode")
                         .withDefault(new C2V4L2DecThumbnailModeTuning(0))
                         .withFields({C2F(mThumbnailMode, value).inRange(0, 1)})
                         .withSetter(Setter<decltype(*mThumbnailMode)>::StrictValueWithNoDeps)
                         .build());
    addParameter(DefineParam(mPictureOrder, "qti-ext-dec-picture-order")
                         .withDefault(new C2V4L2DecPictureOrderTuning(0))
                         .withFields({C2F(mPictureOrder, enable).inRange(0, 1)})
                         .withSetter(PictureOrderSetter)
                         .build());
    addParameter(DefineParam(mForceNonUbwc, "qti-ext-dec-forceNonUBWC")
                         .withDefault(new C2V4L2DecForceNonUbwcTuning(0))
                         .withFields({C2F(mForceNonUbwc, value).inRange(0, 1)})
                         .withSetter(Setter<decltype(*mForceNonUbwc)>::StrictValueWithNoDeps)
                         .build());
    addParameter(DefineParam(mInterlace, "qti-ext-dec-interlace")
                         .withDefault(new C2V4L2DecInterlaceInfo(0))
                         .withFields({C2F(mInterlace, value).inRange(0, 1)})
                         .withSetter(Setter<decltype(*mInterlace)>::NonStrictValueWithNoDeps)
                         .build());
    addParameter(DefineParam(mDeinterlace, "qti-ext-dec-deinterlace")
                         .withDefault(new C2V4L2DecDeinterlaceTuning(0))
                         .withFields({C2F(mDeinterlace, value).inRange(0, 1)})
                         .withSetter(Setter<decltype(*mDeinterlace)>::NonStrictValueWithNoDeps)
                         .build());
    addParameter(DefineParam(mHeifMode, "qti-ext-dec-heif-mode")
                         .withDefault(new C2V4L2DecHeifModeTuning(0))
                         .withFields({C2F(mHeifMode, value).inRange(0, 1)})
                         .withSetter(Setter<decltype(*mHeifMode)>::StrictValueWithNoDeps)
                         .build());
    addParameter(DefineParam(mTimestampReorder, "qti-ext-dec-timestamp-reorder")
                         .withDefault(new C2V4L2DecTimestampReorderTuning(1))
                         .withFields({C2F(mTimestampReorder, value).inRange(0, 1)})
                         .withSetter(Setter<decltype(*mTimestampReorder)>::StrictValueWithNoDeps)
                         .build());
    if (*mVideoCodec == VideoCodec::H264 || *mVideoCodec == VideoCodec::HEVC) {
        addParameter(DefineParam(mNalLength, "qti-ext-dec-nal-length")
                             .withDefault(new C2V4L2DecNalLengthTuning(0))
                             .withFields({C2F(mNalLength, value).oneOf({0, 4})})
                             .withSetter(Setter<decltype(*mNalLength)>::StrictValueWithNoDeps)
                             .build());
    }
    // Adaptive playback: the largest picture the client will send.
    addParameter(DefineParam(mMaxPictureSize, C2_PARAMKEY_MAX_PICTURE_SIZE)
                         .withDefault(new C2StreamMaxPictureSizeTuning::output(0u, 0, 0))
                         .withFields({
                                 C2F(mMaxPictureSize, width).inRange(0, 8192, 2),
                                 C2F(mMaxPictureSize, height).inRange(0, 8192, 2),
                         })
                         .withSetter(MaxPictureSizeSetter)
                         .build());

    const uint32_t outputDelay = getOutputDelay(*mVideoCodec);
    C2R (*outputDelaySetter)(bool, C2P<C2PortDelayTuning::output>&,
                             const C2P<C2GlobalLowLatencyModeTuning>&) = nullptr;
    switch (outputDelay) {
    case 16:
        outputDelaySetter = OutputDelaySetter<16>;
        break;
    case 8:
        outputDelaySetter = OutputDelaySetter<8>;
        break;
    default:
        ALOG_ASSERT(outputDelay == 3);
        outputDelaySetter = OutputDelaySetter<3>;
        break;
    }
    addParameter(DefineParam(mOutputDelay, C2_PARAMKEY_OUTPUT_DELAY)
                         .withDefault(new C2PortDelayTuning::output(outputDelay))
                         .withFields({C2F(mOutputDelay, value).inRange(0, outputDelay)})
                         .withSetter(outputDelaySetter, mLowLatency)
                         .build());

    // This value is set according to the relation between kNumInputBuffers = 16 and the current
    // codec2 framework implementation. Specifically, this generally limits the framework to using
    // <= 16 input buffers, although certain timing of events can result in a few more input buffers
    // being allocated but rarely used. This lets us avoid remapping v4l2 input buffers and DMA
    // buffers in the common case. We could go up to 4 here, to limit the framework to
    // simultaneously enqueuing 16 input buffers, but there doesn't seem to be much of an a
    // performance improvement from that.
    addParameter(DefineParam(mPipelineDelay, C2_PARAMKEY_PIPELINE_DELAY)
                         .withConstValue(new C2PipelineDelayTuning(3))
                         .build());

    // Clock scaling hints. 0 means the client gave no operating rate; the
    // decoder then clocks for the frame rate it measures from the timestamps.
    addParameter(DefineParam(mOperatingRate, C2_PARAMKEY_OPERATING_RATE)
                         .withDefault(new C2OperatingRateTuning(0.0f))
                         .withFields({C2F(mOperatingRate, value).any()})
                         .withSetter(Setter<decltype(*mOperatingRate)>::NonStrictValueWithNoDeps)
                         .build());
    addParameter(DefineParam(mPriority, C2_PARAMKEY_PRIORITY)
                         .withDefault(new C2RealTimePriorityTuning(0))
                         .withFields({C2F(mPriority, value).any()})
                         .withSetter(Setter<decltype(*mPriority)>::NonStrictValueWithNoDeps)
                         .build());

    addParameter(DefineParam(mInputMediaType, C2_PARAMKEY_INPUT_MEDIA_TYPE)
                         .withConstValue(AllocSharedString<C2PortMediaTypeSetting::input>(
                                 inputMime.c_str()))
                         .build());

    addParameter(DefineParam(mOutputMediaType, C2_PARAMKEY_OUTPUT_MEDIA_TYPE)
                         .withConstValue(AllocSharedString<C2PortMediaTypeSetting::output>(
                                 MEDIA_MIMETYPE_VIDEO_RAW))
                         .build());

    // Note(b/165826281): The check is not used at Android framework currently.
    // In order to fasten the bootup time, we use the maximum supported size instead of querying the
    // capability from the V4L2 device.
    addParameter(DefineParam(mSize, C2_PARAMKEY_PICTURE_SIZE)
                         .withDefault(new C2StreamPictureSizeInfo::output(
                                 0u, std::min(320, maxSize.width), std::min(240, maxSize.height)))
                         .withFields({
                                 C2F(mSize, width).inRange(16, maxSize.width, 16),
                                 C2F(mSize, height).inRange(16, maxSize.height, 16),
                         })
                         .withSetter(SizeSetter)
                         .build());

    addParameter(
            DefineParam(mMaxInputSize, C2_PARAMKEY_INPUT_MAX_BUFFER_SIZE)
                    .withDefault(new C2StreamMaxBufferSizeInfo::input(0u, kInputBufferSizeFor1080p))
                    .withFields({
                            C2F(mMaxInputSize, value).any(),
                    })
                    .withSetter(InputSizeSetter)
                    .calculatedAs(MaxInputBufferSizeCalculator, mSize, mMaxPictureSize)
                    .build());

    bool secureMode = name.find(".secure") != std::string::npos;
    // Secure decoders use the platform allocators too: the framework cannot resolve
    // V4L2AllocatorId::SECURE_* (they only exist in the vendor plugin store) and falls back to
    // these anyway. Protection comes from the READ_PROTECTED usage: the client's ION allocator
    // maps it to the secure heap through this store's ion-usage parameter, and gralloc gives
    // PROTECTED output buffers from the content-protection pixel heap.
    const C2Allocator::id_t inputAllocators[] = {secureMode ? C2PlatformAllocatorStore::ION
                                                            : C2AllocatorStore::DEFAULT_LINEAR};

    const C2Allocator::id_t outputAllocators[] = {C2PlatformAllocatorStore::GRALLOC};
    const C2Allocator::id_t surfaceAllocator = C2PlatformAllocatorStore::BUFFERQUEUE;
    const C2BlockPool::local_id_t outputBlockPools[] = {C2BlockPool::BASIC_GRAPHIC};

    addParameter(
            DefineParam(mInputAllocatorIds, C2_PARAMKEY_INPUT_ALLOCATORS)
                    .withConstValue(C2PortAllocatorsTuning::input::AllocShared(inputAllocators))
                    .build());

    addParameter(
            DefineParam(mOutputAllocatorIds, C2_PARAMKEY_OUTPUT_ALLOCATORS)
                    .withConstValue(C2PortAllocatorsTuning::output::AllocShared(outputAllocators))
                    .build());

    addParameter(DefineParam(mOutputSurfaceAllocatorId, C2_PARAMKEY_OUTPUT_SURFACE_ALLOCATOR)
                         .withConstValue(new C2PortSurfaceAllocatorTuning::output(surfaceAllocator))
                         .build());

    addParameter(
            DefineParam(mOutputBlockPoolIds, C2_PARAMKEY_OUTPUT_BLOCK_POOLS)
                    .withDefault(C2PortBlockPoolsTuning::output::AllocShared(outputBlockPools))
                    .withFields({C2F(mOutputBlockPoolIds, m.values[0]).any(),
                                 C2F(mOutputBlockPoolIds, m.values).inRange(0, 1)})
                    .withSetter(Setter<C2PortBlockPoolsTuning::output>::NonStrictValuesWithNoDeps)
                    .build());

    // HDR10: 10-bit HEVC, VP9 and AV1 can carry PQ content. The framework only lists the HDR
    // profiles (HEVCProfileMain10HDR10, ...) of a decoder that declares HDR static info on its
    // output, so without this a secure HEVC decoder reports no HDR support to apps (Netflix).
    if (*mVideoCodec == VideoCodec::HEVC || *mVideoCodec == VideoCodec::VP9 ||
        *mVideoCodec == VideoCodec::AV1) {
        helper->addStructDescriptors<C2MasteringDisplayColorVolumeStruct, C2ColorXyStruct>();
        C2HdrStaticMetadataStruct defaultStaticInfo{};
        addParameter(
                DefineParam(mHdrStaticInfo, C2_PARAMKEY_HDR_STATIC_INFO)
                        .withDefault(new C2StreamHdrStaticInfo::output(0u, defaultStaticInfo))
                        .withFields({
                                C2F(mHdrStaticInfo, mastering.red.x).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.red.y).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.green.x).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.green.y).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.blue.x).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.blue.y).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.white.x).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.white.y).inRange(0, 1),
                                C2F(mHdrStaticInfo, mastering.maxLuminance).inRange(0, 65535),
                                C2F(mHdrStaticInfo, mastering.minLuminance).inRange(0, 6.5535),
                                C2F(mHdrStaticInfo, maxCll).inRange(0, 65535),
                                C2F(mHdrStaticInfo, maxFall).inRange(0, 65535),
                        })
                        .withSetter(HdrStaticInfoSetter)
                        .build());
    }

    // HDR10+: HEVC carries it in SEI, VP9 in the container (the client passes
    // it with each frame). Main10 HDR10+ and VP9 profile 2 HDR10+ are listed
    // for decoders that declare it on the output.
    if (*mVideoCodec == VideoCodec::HEVC || *mVideoCodec == VideoCodec::VP9) {
        helper->addStructDescriptors<C2HdrDynamicMetadataStruct>();
        mHdrDynamicInput = C2StreamHdrDynamicMetadataInfo::input::AllocShared(
                0, 0u, C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40);
        addParameter(DefineParam(mHdrDynamicInput, C2_PARAMKEY_INPUT_HDR_DYNAMIC_INFO)
                             .withDefault(mHdrDynamicInput)
                             .withFields({
                                     C2F(mHdrDynamicInput, m.type_)
                                             .oneOf({C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40}),
                                     C2F(mHdrDynamicInput, m.data).any(),
                             })
                             .withSetter(HdrDynamicInfoSetter<C2StreamHdrDynamicMetadataInfo::input>)
                             .build());
        mHdrDynamicOutput = C2StreamHdrDynamicMetadataInfo::output::AllocShared(
                0, 0u, C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40);
        addParameter(DefineParam(mHdrDynamicOutput, C2_PARAMKEY_OUTPUT_HDR_DYNAMIC_INFO)
                             .withDefault(mHdrDynamicOutput)
                             .withFields({
                                     C2F(mHdrDynamicOutput, m.type_)
                                             .oneOf({C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40}),
                                     C2F(mHdrDynamicOutput, m.data).any(),
                             })
                             .withSetter(HdrDynamicInfoSetter<C2StreamHdrDynamicMetadataInfo::output>)
                             .build());
    }

    addParameter(
            DefineParam(mDefaultColorAspects, C2_PARAMKEY_DEFAULT_COLOR_ASPECTS)
                    .withDefault(new C2StreamColorAspectsTuning::output(
                            0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                            C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                    .withFields(
                            {C2F(mDefaultColorAspects, range)
                                     .inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                             C2F(mDefaultColorAspects, primaries)
                                     .inRange(C2Color::PRIMARIES_UNSPECIFIED,
                                              C2Color::PRIMARIES_OTHER),
                             C2F(mDefaultColorAspects, transfer)
                                     .inRange(C2Color::TRANSFER_UNSPECIFIED,
                                              C2Color::TRANSFER_OTHER),
                             C2F(mDefaultColorAspects, matrix)
                                     .inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)})
                    .withSetter(DefaultColorAspectsSetter)
                    .build());

    addParameter(
            DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
                    .withDefault(new C2StreamColorAspectsInfo::input(
                            0u, C2Color::RANGE_LIMITED, C2Color::PRIMARIES_UNSPECIFIED,
                            C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                    .withFields(
                            {C2F(mCodedColorAspects, range)
                                     .inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                             C2F(mCodedColorAspects, primaries)
                                     .inRange(C2Color::PRIMARIES_UNSPECIFIED,
                                              C2Color::PRIMARIES_OTHER),
                             C2F(mCodedColorAspects, transfer)
                                     .inRange(C2Color::TRANSFER_UNSPECIFIED,
                                              C2Color::TRANSFER_OTHER),
                             C2F(mCodedColorAspects, matrix)
                                     .inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)})
                    .withSetter(DefaultColorAspectsSetter)
                    .build());

    // 10-bit streams come out as P010. A ByteBuffer client that keeps the
    // default flexible 8-bit format gets them converted (DecodeComponent);
    // IMPLEMENTATION_DEFINED is listed so a Surface is told apart and keeps P010.
    addParameter(DefineParam(mPixelFormat, C2_PARAMKEY_PIXEL_FORMAT)
                         .withDefault(new C2StreamPixelFormatInfo::output(
                                 0u, HAL_PIXEL_FORMAT_YCBCR_420_888))
                         .withFields({C2F(mPixelFormat, value)
                                              .oneOf({HAL_PIXEL_FORMAT_YCBCR_420_888,
                                                      HAL_PIXEL_FORMAT_YCBCR_P010,
                                                      HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED})})
                         .withSetter(Setter<decltype(*mPixelFormat)>::StrictValueWithNoDeps)
                         .build());

    // At this moment v4l2_codec2 support decoding this information only for
    // unprotected H264 and VP9 and both protected and unprotected HEVC. VP9
    // signals only the matrix and the range, in its key frame headers.
    if (mVideoCodec == VideoCodec::VP9 && !secureMode) {
        addParameter(DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                             .withDefault(new C2StreamColorAspectsInfo::output(
                                     0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                                     C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                             .withFields({C2F(mColorAspects, range)
                                                  .inRange(C2Color::RANGE_UNSPECIFIED,
                                                           C2Color::RANGE_OTHER),
                                          C2F(mColorAspects, primaries)
                                                  .inRange(C2Color::PRIMARIES_UNSPECIFIED,
                                                           C2Color::PRIMARIES_OTHER),
                                          C2F(mColorAspects, transfer)
                                                  .inRange(C2Color::TRANSFER_UNSPECIFIED,
                                                           C2Color::TRANSFER_OTHER),
                                          C2F(mColorAspects, matrix)
                                                  .inRange(C2Color::MATRIX_UNSPECIFIED,
                                                           C2Color::MATRIX_OTHER)})
                             .withSetter(MergedColorAspectsPreferDefaultSetter,
                                         mDefaultColorAspects, mCodedColorAspects)
                             .build());
    }
    if (((mVideoCodec == VideoCodec::H264 || mVideoCodec == VideoCodec::MPEG2) && !secureMode) ||
        mVideoCodec == VideoCodec::HEVC) {
        addParameter(DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                             .withDefault(new C2StreamColorAspectsInfo::output(
                                     0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                                     C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                             .withFields({C2F(mColorAspects, range)
                                                  .inRange(C2Color::RANGE_UNSPECIFIED,
                                                           C2Color::RANGE_OTHER),
                                          C2F(mColorAspects, primaries)
                                                  .inRange(C2Color::PRIMARIES_UNSPECIFIED,
                                                           C2Color::PRIMARIES_OTHER),
                                          C2F(mColorAspects, transfer)
                                                  .inRange(C2Color::TRANSFER_UNSPECIFIED,
                                                           C2Color::TRANSFER_OTHER),
                                          C2F(mColorAspects, matrix)
                                                  .inRange(C2Color::MATRIX_UNSPECIFIED,
                                                           C2Color::MATRIX_OTHER)})
                             .withSetter(MergedColorAspectsSetter, mDefaultColorAspects,
                                         mCodedColorAspects)
                             .build());
    }
}

DecoderControls DecodeInterface::getDecoderControls() const {
    std::lock_guard<std::mutex> lock(mMutex);
    DecoderControls controls;
    // Codec2 priority: 0 and above is realtime, below 0 best effort.
    controls.realtime = mPriority->value >= 0;
    controls.lowLatency = mLowLatency->value;
    controls.timestampReorder = mTimestampReorder->value != 0;
    controls.decodeOrder = mPictureOrder->enable != 0;
    controls.thumbnail = mThumbnailMode->value != 0;
    controls.heif = mHeifMode->value != 0;
    controls.nalLength4 = mNalLength && mNalLength->value == 4;
    // A negative rate asks for the fastest clock (turbo); NaN counts as unset.
    const float rate = mOperatingRate->value;
    controls.operatingRate = (rate > 0.0f || rate < 0.0f) ? rate : 0.0f;
    return controls;
}

bool DecodeInterface::forceLinearOutput() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mForceNonUbwc->value != 0;
}

bool DecodeInterface::deinterlace() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mDeinterlace->value != 0;
}

void DecodeInterface::setInterlaced(bool interlaced) {
    std::lock_guard<std::mutex> lock(mMutex);
    mInterlace->value = interlaced ? 1 : 0;
}

ui::Size DecodeInterface::getMaxPictureSize() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return ui::Size(mMaxPictureSize->width, mMaxPictureSize->height);
}

c2_status_t DecodeInterface::config(const std::vector<C2Param*>& params, c2_blocking_t mayBlock,
                                    std::vector<std::unique_ptr<C2SettingResult>>* const failures,
                                    bool updateParams,
                                    std::vector<std::shared_ptr<C2Param>>* changes) {
    const c2_status_t err =
            C2InterfaceHelper::config(params, mayBlock, failures, updateParams, changes);
    if (!mHdrDynamicInput) return err;
    // setParameters() on a vendor codec configures the interface right away,
    // before the frame it belongs to is queued: keep it for that frame.
    for (C2Param* param : params) {
        if (param == nullptr || !*param ||
            param->type() != C2StreamHdrDynamicMetadataInfo::input::PARAM_TYPE) {
            continue;
        }
        const auto* info = static_cast<const C2StreamHdrDynamicMetadataInfo::input*>(param);
        if (info->flexCount() == 0 ||
            info->m.type_ != C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40) {
            continue;
        }
        ALOGV("Client HDR10+ info, %zu bytes", info->flexCount());
        std::lock_guard<std::mutex> lock(mClientHdrDynamicLock);
        mClientHdrDynamic.push_back(C2Param::Copy(*param));
    }
    return err;
}

std::vector<std::unique_ptr<C2Param>> DecodeInterface::takeClientHdrDynamicInfo() {
    std::vector<std::unique_ptr<C2Param>> infos;
    std::lock_guard<std::mutex> lock(mClientHdrDynamicLock);
    infos.swap(mClientHdrDynamic);
    return infos;
}

bool DecodeInterface::getHdrStaticInfo(C2HdrStaticMetadataStruct* info) const {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mHdrStaticInfo) return false;
    info->mastering = mHdrStaticInfo->mastering;
    info->maxCll = mHdrStaticInfo->maxCll;
    info->maxFall = mHdrStaticInfo->maxFall;
    return true;
}

size_t DecodeInterface::getInputBufferSize() const {
    return mMaxInputSize->value;
}

c2_status_t DecodeInterface::queryColorAspects(
        std::shared_ptr<C2StreamColorAspectsInfo::output>* targetColorAspects) {
    std::unique_ptr<C2StreamColorAspectsInfo::output> colorAspects =
            std::make_unique<C2StreamColorAspectsInfo::output>(
                    0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED);
    c2_status_t status = query({colorAspects.get()}, {}, C2_DONT_BLOCK, nullptr);
    if (status == C2_OK) {
        *targetColorAspects = std::move(colorAspects);
    }
    return status;
}

uint32_t DecodeInterface::getOutputDelay(VideoCodec codec) {
    switch (codec) {
    case VideoCodec::H264:
        // Due to frame reordering an H264 decoder might need multiple additional input frames to be
        // queued before being able to output the associated decoded buffers. We need to tell the
        // codec2 framework that it should not stop queuing new work items until the maximum number
        // of frame reordering is reached, to avoid stalling the decoder.
        return 16;
    case VideoCodec::HEVC:
        return 16;
    case VideoCodec::VP8:
        // The decoder might held a few frames as a reference for decoding. Since Android T
        // the Codec2 is more prone to timeout the component if one is not producing frames. This
        // might especially occur when those frames are held for reference and playback/decoding
        // is paused. With increased output delay we inform Codec2 not to timeout the component,
        // if number of frames in components is less then the number of maximum reference frames
        // that could be held by decoder.
        // Reference: RFC 6386 Section 3. Compressed Frame Types
        return 3;
    case VideoCodec::VP9:
        // Reference: https://www.webmproject.org/vp9/levels/
        return 8;
    case VideoCodec::AV1:
        // Reference: TOTAL_REFS_PER_FRAME at
        // https://aomediacodec.github.io/av1-spec/#symbols-and-abbreviated-terms
        return 8;
    case VideoCodec::MPEG2:
        // Two reference pictures, and a B picture comes out before the
        // reference decoded ahead of it.
        return 4;
    }
}

}  // namespace android
