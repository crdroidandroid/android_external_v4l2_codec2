// Copyright 2021 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_ENCODER_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_ENCODER_H

#include <stdint.h>
#include <memory>
#include <optional>
#include <vector>

#include <C2Config.h>
#include <base/callback.h>
#include <ui/Size.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/VideoPixelFormat.h>
#include <v4l2_codec2/common/VideoTypes.h>

namespace android {

struct BitstreamBuffer;

// Everything an encoder session is configured with when it starts. Fields left at their defaults
// are not sent to the device, so the driver keeps its own default for them.
struct EncoderConfig {
    C2Config::profile_t profile = C2Config::PROFILE_UNUSED;
    C2Config::level_t level = C2Config::LEVEL_UNUSED;
    ui::Size visibleSize;
    float frameRate = 30.0f;
    // Frames per key frame period: 0 = only the first frame, 1 = all intra.
    uint32_t keyFramePeriod = 0;
    C2Config::bitrate_mode_t bitrateMode = C2Config::BITRATE_VARIABLE;
    uint32_t bitrate = 0;
    std::optional<uint32_t> peakBitrate;
    // Constant quality (0-100), used with BITRATE_IGNORE.
    uint32_t quality = 80;
    // Parameter sets in front of every sync frame, not only the first.
    bool prependHeaders = false;
    // Cyclic intra refresh: a full refresh every |intraRefreshPeriod| frames (0 = off).
    uint32_t intraRefreshPeriod = 0;
    // QP bounds: -1 = not set.
    int32_t minQpI = -1, maxQpI = -1, minQpP = -1, maxQpP = -1, minQpB = -1, maxQpB = -1;
    // Initial QPs: -1 = not set.
    int32_t initQpI = -1, initQpP = -1, initQpB = -1;
    // B frames between reference frames (0 = none).
    uint32_t bFrames = 0;
    // Temporal layers (hierarchical P), 0 or 1 = off.
    uint32_t temporalLayers = 0;
    // C2 layering ratios: the share of the bitrate used by layers 0..i, for all but the top layer.
    std::vector<float> layerBitrateRatios;
    // Long-term reference frames, 0 = off.
    uint32_t ltrCount = 0;
    // VUI colour description, C2Color values; UNSPECIFIED fields are left out.
    uint32_t colorRange = 0, colorPrimaries = 0, colorTransfer = 0, colorMatrix = 0;
    // Clockwise rotation of the input in degrees (0, 90, 180, 270) and mirroring.
    int32_t rotation = 0;
    bool hFlip = false, vFlip = false;
    bool lowLatency = false;
    // Slices: 0 = one slice per picture; mode 1 = |sliceSize| macroblocks, 2 = |sliceSize| bytes.
    uint32_t sliceMode = 0, sliceSize = 0;
    // H.264 entropy coding: -1 = driver default, 0 = CAVLC, 1 = CABAC.
    int32_t entropyMode = -1;
    // VBV/HRD buffer in milliseconds, 0 = driver default.
    uint32_t vbvDelayMs = 0;
    // Image grid (HEIC tiles), 0 = off, and the tiles (outputs) each input frame gives.
    uint32_t gridSize = 0;
    uint32_t tiles = 1;
    // Input frames are UBWC NV12 (a Venus decoder rendering to the input Surface): the device
    // reads them compressed, as they are.
    bool ubwcInput = false;
    // Operating rate in frames per second, 0 = follow the frame rate.
    float operatingRate = 0.0f;
    // Real-time priority (0) or best effort (1); -1 = driver default.
    int32_t priority = -1;
    // Regions of interest may be set per frame (H.264/HEVC).
    bool roi = false;
};

class VideoEncoder {
public:
    // Number of buffers on component delays.
    static constexpr size_t kInputBufferCount = 2;
    static constexpr size_t kOutputBufferCount = 2;
    // The device's input buffer layout: a single plane of |sizeImage| bytes, luma |stride| bytes
    // wide and |scanlines| rows high, followed by interleaved chroma at |stride| * |scanlines|.
    struct InputLayout {
        uint32_t stride = 0;
        uint32_t scanlines = 0;
        uint32_t sizeImage = 0;
        bool ubwc = false;  // UBWC NV12: frames go to the device as they are
    };
    static constexpr VideoPixelFormat kInputPixelFormat = VideoPixelFormat::NV12;
    // A region of interest in visible-frame pixels and its QP offset (negative: better quality).
    struct RoiRect {
        int32_t left, top, width, height, qpOffset;
    };

    // The peak bitrate in function of the target bitrate, used when the bitrate mode is VBR.
    static constexpr uint32_t kPeakBitrateMultiplier = 2u;

    // The InputFrame class can be used to store raw video frames.
    // Note: The InputFrame does not take ownership of the data. The file descriptor is not
    //       duplicated and the caller is responsible for keeping the data alive until the buffer
    //       is returned by an InputBufferDoneCB() call.
    class InputFrame {
    public:
        InputFrame(std::vector<int>&& fds, const std::vector<VideoFramePlane>& planes,
                   VideoPixelFormat pixelFormat, uint64_t index, int64_t timestamp);
        ~InputFrame() = default;

        const std::vector<int>& fds() const { return mFds; }
        const std::vector<VideoFramePlane>& planes() const { return mPlanes; }
        VideoPixelFormat pixelFormat() const { return mPixelFormat; }
        uint64_t index() const { return mIndex; }
        int64_t timestamp() const { return mTimestamp; }
        // Regions of interest for this frame.
        const std::vector<RoiRect>& roi() const { return mRoi; }
        void setRoi(std::vector<RoiRect> roi) { mRoi = std::move(roi); }
        // Requests that apply to this frame only, set on the device when it is queued: a key
        // frame, the long-term reference to mark it as (-1 = none), the long-term references it
        // may use (bitmask, -1 = no change) and a fixed QP (0 = rate control).
        struct Requests {
            bool keyFrame = false;
            int32_t ltrMark = -1;
            int32_t ltrUse = -1;
            int32_t frameQp = 0;
        };
        const Requests& requests() const { return mRequests; }
        void setRequests(const Requests& r) { mRequests = r; }

    private:
        const std::vector<int> mFds;
        std::vector<VideoFramePlane> mPlanes;
        VideoPixelFormat mPixelFormat;
        uint64_t mIndex = 0;
        int64_t mTimestamp = 0;
        std::vector<RoiRect> mRoi;
        Requests mRequests;
    };

    using FetchOutputBufferCB =
            ::base::RepeatingCallback<void(uint32_t, std::unique_ptr<BitstreamBuffer>* buffer)>;
    // TODO(dstaessens): Change callbacks to OnceCallback provided when requesting encode/drain.
    using InputBufferDoneCB = ::base::RepeatingCallback<void(uint64_t)>;
    // (data size, timestamp, key frame, buffer). A zero data size returns a buffer that holds no
    // frame (a frame the rate control dropped).
    using OutputBufferDoneCB = ::base::RepeatingCallback<void(
            size_t, int64_t, bool, std::unique_ptr<BitstreamBuffer> buffer)>;
    using DrainDoneCB = ::base::RepeatingCallback<void(bool)>;
    using ErrorCB = ::base::RepeatingCallback<void()>;

    virtual ~VideoEncoder() = default;

    // Encode the frame, |InputBufferDoneCB| and |OutputBufferDoneCB| will be called when done.
    virtual bool encode(std::unique_ptr<InputFrame> buffer) = 0;
    // Drain the encoder, |mDrainDoneCb| will be called when done.
    virtual void drain() = 0;
    // Flush the encoder, pending drain operations will be aborted.
    virtual void flush() = 0;

    // Set the target bitrate to the specified value, will affect all non-processed frames.
    virtual bool setBitrate(uint32_t bitrate) = 0;
    // Set the peak bitrate to the specified value. The peak bitrate must be larger or equal to the
    // target bitrate and is ignored if the bitrate mode is constant.
    virtual bool setPeakBitrate(uint32_t peakBitrate) = 0;

    // Set the framerate to the specified value, will affect all non-processed frames.
    virtual bool setFramerate(uint32_t framerate) = 0;
    // Request the next frame encoded to be a key frame, will affect the next non-processed frame.
    virtual void requestKeyframe() = 0;
    // The layout input frames must have to be encoded without a copy.
    virtual InputLayout inputLayout() const { return {}; }
    // Number of buffers the device input queue holds.
    virtual size_t inputBufferCount() const { return kInputBufferCount; }

    virtual VideoPixelFormat inputFormat() const = 0;
    virtual const ui::Size& visibleSize() const = 0;
    virtual const ui::Size& codedSize() const = 0;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_ENCODER_H
