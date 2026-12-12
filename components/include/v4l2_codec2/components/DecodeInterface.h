// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_DECODE_INTERFACE_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_DECODE_INTERFACE_H

#include <memory>
#include <string>

#include <C2Config.h>
#include <ui/Size.h>
#include <util/C2InterfaceHelper.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/VideoDecoder.h>

namespace android {

// Decoder vendor parameters, with the names and fields of the QCOM Codec2
// decoders so that apps tuned for them work unchanged.
enum V4L2DecVendorParamIndex : uint32_t {
    kParamIndexV4L2DecThumbnailMode = C2Param::TYPE_INDEX_VENDOR_START + 0x1100,
    kParamIndexV4L2DecPictureOrder = C2Param::TYPE_INDEX_VENDOR_START + 0x1101,
    kParamIndexV4L2DecForceNonUbwc = C2Param::TYPE_INDEX_VENDOR_START + 0x1107,
    kParamIndexV4L2DecHeifMode = C2Param::TYPE_INDEX_VENDOR_START + 0x1108,
    kParamIndexV4L2DecTimestampReorder = C2Param::TYPE_INDEX_VENDOR_START + 0x110A,
    kParamIndexV4L2DecInterlace = C2Param::TYPE_INDEX_VENDOR_START + 0x1127,
    kParamIndexV4L2DecNalLength = C2Param::TYPE_INDEX_VENDOR_START + 0x1129,
    kParamIndexV4L2DecDeinterlace = C2Param::TYPE_INDEX_VENDOR_START + 0x112A,
};

struct C2V4L2DecPictureOrderStruct {
    int32_t enable;
    C2V4L2DecPictureOrderStruct(int32_t enable_ = 0) : enable(enable_) {}
    DEFINE_AND_DESCRIBE_C2STRUCT(V4L2DecPictureOrder)
    C2FIELD(enable, "enable")
};

typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2DecThumbnailMode>
        C2V4L2DecThumbnailModeTuning;
typedef C2GlobalParam<C2Tuning, C2V4L2DecPictureOrderStruct, kParamIndexV4L2DecPictureOrder>
        C2V4L2DecPictureOrderTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2DecForceNonUbwc>
        C2V4L2DecForceNonUbwcTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2DecHeifMode>
        C2V4L2DecHeifModeTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2DecTimestampReorder>
        C2V4L2DecTimestampReorderTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2DecNalLength>
        C2V4L2DecNalLengthTuning;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexV4L2DecInterlace> C2V4L2DecInterlaceInfo;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2DecDeinterlace>
        C2V4L2DecDeinterlaceTuning;

class DecodeInterface : public C2InterfaceHelper {
public:
    DecodeInterface(const std::string& name, const std::shared_ptr<C2ReflectorHelper>& helper,
                    const SupportedCapabilities& caps);
    DecodeInterface(const DecodeInterface&) = delete;
    DecodeInterface& operator=(const DecodeInterface&) = delete;
    ~DecodeInterface() = default;

    // interfaces for the client component.
    c2_status_t status() const { return mInitStatus; }
    C2BlockPool::local_id_t getBlockPoolId() const { return mOutputBlockPoolIds->m.values[0]; }
    // Output pixel format the client asked for (flexible 8-bit, P010 or a Surface).
    uint32_t getPixelFormat() const { return mPixelFormat->value; }
    std::optional<VideoCodec> getVideoCodec() const { return mVideoCodec; }
    // Session controls currently configured by the client.
    DecoderControls getDecoderControls() const;
    // qti-ext-dec-forceNonUBWC: the client wants linear frames.
    bool forceLinearOutput() const;
    // qti-ext-dec-interlace: whether the last frame out was interlaced.
    void setInterlaced(bool interlaced);
    // qti-ext-dec-deinterlace: the client wants progressive frames.
    bool deinterlace() const;
    // Largest picture the client will feed (adaptive playback), or empty.
    ui::Size getMaxPictureSize() const;

    static uint32_t getOutputDelay(VideoCodec codec);

    size_t getInputBufferSize() const;
    c2_status_t queryColorAspects(
            std::shared_ptr<C2StreamColorAspectsInfo::output>* targetColorAspects);
    // HDR dynamic metadata (HDR10+) the client set for the next input frame
    // with setParameters(), oldest first. Taking them clears them.
    std::vector<std::unique_ptr<C2Param>> takeClientHdrDynamicInfo();

    // C2InterfaceHelper: also keeps the HDR dynamic metadata the client sets,
    // so it can travel with the frame queued after it.
    c2_status_t config(const std::vector<C2Param*>& params, c2_blocking_t mayBlock,
                       std::vector<std::unique_ptr<C2SettingResult>>* const failures,
                       bool updateParams = true,
                       std::vector<std::shared_ptr<C2Param>>* changes = nullptr) override;

    // HDR static info configured by the client (from the container); false
    // when the codec has none.
    bool getHdrStaticInfo(C2HdrStaticMetadataStruct* info) const;

private:
    // Configurable parameter setters.
    static C2R ProfileLevelSetter(bool mayBlock, C2P<C2StreamProfileLevelInfo::input>& info);
    static C2R SizeSetter(bool mayBlock, C2P<C2StreamPictureSizeInfo::output>& videoSize);
    static C2R InputSizeSetter(bool mayBlock, C2P<C2StreamMaxBufferSizeInfo::input>& inputSize);
    static C2R MaxInputBufferSizeCalculator(bool mayBlock,
                                            C2P<C2StreamMaxBufferSizeInfo::input>& me,
                                            const C2P<C2StreamPictureSizeInfo::output>& size,
                                            const C2P<C2StreamMaxPictureSizeTuning::output>& maxSize);

    template <typename T>
    static C2R DefaultColorAspectsSetter(bool mayBlock, C2P<T>& def);

    template <uint32_t kDelay>
    static C2R OutputDelaySetter(bool mayBlock, C2P<C2PortDelayTuning::output>& me,
                                 const C2P<C2GlobalLowLatencyModeTuning>& lowLatency);

    static C2R HdrStaticInfoSetter(bool mayBlock, C2P<C2StreamHdrStaticInfo::output>& me);

    // VP9: the container's aspects win, the bitstream fills the gaps.
    static C2R MergedColorAspectsPreferDefaultSetter(
            bool mayBlock, C2P<C2StreamColorAspectsInfo::output>& merged,
            const C2P<C2StreamColorAspectsTuning::output>& def,
            const C2P<C2StreamColorAspectsInfo::input>& coded);
    static C2R MergedColorAspectsSetter(bool mayBlock,
                                        C2P<C2StreamColorAspectsInfo::output>& merged,
                                        const C2P<C2StreamColorAspectsTuning::output>& def,
                                        const C2P<C2StreamColorAspectsInfo::input>& coded);

    // The kind of the component; should be C2Component::KIND_DECODER.
    std::shared_ptr<C2ComponentKindSetting> mKind;
    // The input format kind; should be C2FormatCompressed.
    std::shared_ptr<C2StreamBufferTypeSetting::input> mInputFormat;
    // The memory usage flag of input buffer; should be BufferUsage::VIDEO_DECODER.
    std::shared_ptr<C2StreamUsageTuning::input> mInputMemoryUsage;
    // The output format kind; should be C2FormatVideo.
    std::shared_ptr<C2StreamBufferTypeSetting::output> mOutputFormat;
    // The MIME type of input port.
    std::shared_ptr<C2PortMediaTypeSetting::input> mInputMediaType;
    // The MIME type of output port; should be MEDIA_MIMETYPE_VIDEO_RAW.
    std::shared_ptr<C2PortMediaTypeSetting::output> mOutputMediaType;
    // The number of additional output frames that might need to be generated before an output
    // buffer can be released by the component; only used for H264 because H264 may reorder the
    // output frames.
    std::shared_ptr<C2PortDelayTuning::output> mOutputDelay;
    // The number of extra frames processed at one time by the component. Allows more input
    // buffers to be simultaneously enqueued.
    std::shared_ptr<C2PipelineDelayTuning> mPipelineDelay;
    // The input codec profile and level. For now configuring this parameter is useless since
    // the component always uses fixed codec profile to initialize accelerator. It is only used
    // for the client to query supported profile and level values.
    // TODO: use configured profile/level to initialize accelerator.
    std::shared_ptr<C2StreamProfileLevelInfo::input> mProfileLevel;
    // Decoded video size for output.
    std::shared_ptr<C2StreamPictureSizeInfo::output> mSize;
    // Maximum size of one input buffer.
    std::shared_ptr<C2StreamMaxBufferSizeInfo::input> mMaxInputSize;
    // The suggested usage of input buffer allocator ID.
    std::shared_ptr<C2PortAllocatorsTuning::input> mInputAllocatorIds;
    // The suggested usage of output buffer allocator ID.
    std::shared_ptr<C2PortAllocatorsTuning::output> mOutputAllocatorIds;
    // The suggested usage of output buffer allocator ID with surface.
    std::shared_ptr<C2PortSurfaceAllocatorTuning::output> mOutputSurfaceAllocatorId;
    // Component uses this ID to fetch corresponding output block pool from platform.
    std::shared_ptr<C2PortBlockPoolsTuning::output> mOutputBlockPoolIds;
    std::shared_ptr<C2StreamPixelFormatInfo::output> mPixelFormat;
    // The color aspects parsed from input bitstream. This parameter should be configured by
    // component while decoding.
    std::shared_ptr<C2StreamColorAspectsInfo::input> mCodedColorAspects;
    // The default color aspects specified by requested output format. This parameter should be
    // configured by client.
    std::shared_ptr<C2StreamColorAspectsTuning::output> mDefaultColorAspects;
    // The combined color aspects by |mCodedColorAspects| and |mDefaultColorAspects|, and the
    // former has higher priority. This parameter is used for component to provide color aspects
    // as C2Info in decoded output buffers.
    std::shared_ptr<C2StreamColorAspectsInfo::output> mColorAspects;
    // HDR static metadata (SMPTE ST 2086 mastering display, CTA-861.3 light levels) of the
    // stream, configured by the client from the container. CCodec copies it onto every output
    // buffer, and declaring it is what makes the framework list the HDR10 profiles.
    std::shared_ptr<C2StreamHdrStaticInfo::output> mHdrStaticInfo;

    // Client operating rate (KEY_OPERATING_RATE) and realtime priority (KEY_PRIORITY).
    std::shared_ptr<C2OperatingRateTuning> mOperatingRate;
    std::shared_ptr<C2RealTimePriorityTuning> mPriority;
    // Low-latency mode (KEY_LOW_LATENCY); also drops the output delay to 0.
    std::shared_ptr<C2GlobalLowLatencyModeTuning> mLowLatency;
    std::shared_ptr<C2StreamMaxPictureSizeTuning::output> mMaxPictureSize;
    std::shared_ptr<C2V4L2DecThumbnailModeTuning> mThumbnailMode;
    std::shared_ptr<C2V4L2DecPictureOrderTuning> mPictureOrder;
    std::shared_ptr<C2V4L2DecForceNonUbwcTuning> mForceNonUbwc;
    std::shared_ptr<C2V4L2DecInterlaceInfo> mInterlace;
    std::shared_ptr<C2V4L2DecDeinterlaceTuning> mDeinterlace;
    std::shared_ptr<C2V4L2DecHeifModeTuning> mHeifMode;
    std::shared_ptr<C2V4L2DecTimestampReorderTuning> mTimestampReorder;
    std::shared_ptr<C2V4L2DecNalLengthTuning> mNalLength;

    // HDR10+ (SMPTE ST 2094-40) metadata: per frame, from the client on input
    // (VP9 in WebM carries it in the container) and on output. Declaring the
    // output is what makes the framework list the HDR10+ profiles.
    std::shared_ptr<C2StreamHdrDynamicMetadataInfo::input> mHdrDynamicInput;
    std::shared_ptr<C2StreamHdrDynamicMetadataInfo::output> mHdrDynamicOutput;
    std::mutex mClientHdrDynamicLock;
    std::vector<std::unique_ptr<C2Param>> mClientHdrDynamic;

    c2_status_t mInitStatus;
    std::optional<VideoCodec> mVideoCodec;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_DECODE_INTERFACE_H
