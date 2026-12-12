// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_DECODER_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_DECODER_H

#include <stdint.h>
#include <memory>

#include <base/callback.h>

#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/components/VideoFrame.h>
#include <v4l2_codec2/components/VideoFramePool.h>

namespace android {

// Test knob: take the HDR10 static metadata of clear HEVC streams from the
// decoder's metadata, as secure streams do, instead of parsing the SEI.
constexpr char kDecoderHdrMetadataProp[] = "vendor.v4l2_codec2.decoder.hdr_metadata";

// Session controls the client can set through the component interface. The
// decoder applies them when it opens the session and again when they change.
struct DecoderControls {
    // Codec2 priority 0 (and positive) is realtime; negative is best effort.
    bool realtime = true;
    // Client operating rate in frames per second; 0 when the client set none,
    // negative for "as fast as possible".
    float operatingRate = 0.0f;
    // Low-latency decoding (KEY_LOW_LATENCY): output each frame as soon as it
    // is decoded.
    bool lowLatency = false;
    // Keep the presentation timestamps in the order the frames come out
    // (qti-ext-dec-timestamp-reorder); false sends them in decode order.
    bool timestampReorder = true;

    // Set once at the start of a session:
    // Output frames in decode order (qti-ext-dec-picture-order).
    bool decodeOrder = false;
    // Decode sync frames only, for thumbnails (qti-ext-dec-thumbnail-mode).
    bool thumbnail = false;
    // HEIF image tiles (qti-ext-dec-heif-mode).
    bool heif = false;
    // AVC/HEVC input with 4-byte NAL lengths instead of start codes
    // (qti-ext-dec-nal-length = 4).
    bool nalLength4 = false;

    bool operator==(const DecoderControls& o) const {
        return realtime == o.realtime && operatingRate == o.operatingRate &&
               lowLatency == o.lowLatency && timestampReorder == o.timestampReorder &&
               decodeOrder == o.decodeOrder && thumbnail == o.thumbnail && heif == o.heif &&
               nalLength4 == o.nalLength4;
    }
    bool operator!=(const DecoderControls& o) const { return !(*this == o); }
};

class VideoDecoder {
public:
    enum class DecodeStatus {
        kOk = 0,   // Everything went as planned.
        kAborted,  // Read aborted due to Flush() during pending read.
        kError,    // Decoder returned decode error.
    };
    static const char* DecodeStatusToString(DecodeStatus status);

    using GetPoolCB = ::base::RepeatingCallback<std::unique_ptr<VideoFramePool>(
            const ui::Size& size, HalPixelFormat pixelFormat, size_t numOutputBuffers)>;
    using DecodeCB = ::base::OnceCallback<void(DecodeStatus)>;
    using OutputCB = ::base::RepeatingCallback<void(std::unique_ptr<VideoFrame>)>;
    using ErrorCB = ::base::RepeatingCallback<void()>;
    // Whether the output may use a compressed (UBWC) layout: true only when
    // the frames go to a Surface nobody reads with the CPU. |tenBit| asks for
    // 10-bit frames, which also depend on what consumes the Surface.
    using CompressedOutputCB = ::base::RepeatingCallback<bool(bool tenBit)>;

    virtual ~VideoDecoder();

    virtual void decode(std::unique_ptr<ConstBitstreamBuffer> buffer, DecodeCB decodeCb) = 0;
    virtual void drain(DecodeCB drainCb) = 0;
    virtual void flush() = 0;
    // Tells the decoder the stream's frame rate, so it can clock for it.
    virtual void setFrameRate(uint32_t /*fps*/) {}
    // Applies changed session controls (priority, operating rate, ...).
    virtual void setControls(const DecoderControls& /*controls*/) {}
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_DECODER_H
