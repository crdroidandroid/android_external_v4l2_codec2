// Copyright 2021 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_V4L2_V4L2_ENCODER_H
#define ANDROID_V4L2_CODEC2_V4L2_V4L2_ENCODER_H

#include <stdint.h>
#include <memory>
#include <optional>
#include <queue>
#include <vector>

#include <base/memory/weak_ptr.h>
#include <base/sequenced_task_runner.h>
#include <ui/Size.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/components/VideoEncoder.h>

namespace android {

struct BitstreamBuffer;
struct VideoFramePlane;
class V4L2Device;
class V4L2Queue;

class V4L2Encoder : public VideoEncoder {
public:
    // Creates an encoder for |config|. On failure |status| says why: C2_NO_MEMORY when the device
    // has no room for another session, C2_BAD_VALUE for a configuration it cannot encode.
    static std::unique_ptr<VideoEncoder> create(
            const EncoderConfig& config, FetchOutputBufferCB fetchOutputBufferCb,
            InputBufferDoneCB inputBufferDoneCb, OutputBufferDoneCB outputBufferDoneCb,
            DrainDoneCB drainDoneCb, ErrorCB errorCb,
            scoped_refptr<::base::SequencedTaskRunner> taskRunner, c2_status_t* status);
    ~V4L2Encoder() override;

    bool encode(std::unique_ptr<InputFrame> frame) override;
    void drain() override;
    void flush() override;

    bool setBitrate(uint32_t bitrate) override;
    bool setPeakBitrate(uint32_t peakBitrate) override;
    bool setFramerate(uint32_t framerate) override;
    void requestKeyframe() override;
    InputLayout inputLayout() const override { return mDeviceInputLayout; }
    size_t inputBufferCount() const override { return mInputBufferCount; }

    VideoPixelFormat inputFormat() const override;
    const ui::Size& visibleSize() const override { return mVisibleSize; }
    const ui::Size& codedSize() const override { return mInputCodedSize; }

private:
    // Possible encoder states.
    enum class State {
        UNINITIALIZED,            // Not initialized yet or initialization failed.
        WAITING_FOR_INPUT_FRAME,  // Waiting for frames to be queued.
        WAITING_FOR_V4L2_BUFFER,  // Waiting for V4L2 input queue buffers.
        ENCODING,                 // Queuing input buffers.
        DRAINING,                 // Draining encoder.
        ERROR,                    // Encoder encountered an error.
    };

    // Contains a single encode request.
    struct EncodeRequest {
        EncodeRequest(std::unique_ptr<InputFrame> video_frame)
              : video_frame(std::move(video_frame)) {}
        ~EncodeRequest() = default;
        EncodeRequest(EncodeRequest&&) = default;
        EncodeRequest& operator=(EncodeRequest&&) = default;

        std::unique_ptr<InputFrame> video_frame;
        bool end_of_stream = false;
    };

    V4L2Encoder(scoped_refptr<::base::SequencedTaskRunner> taskRunner,
                FetchOutputBufferCB fetchOutputBufferCb, InputBufferDoneCB mInputBufferDoneCb,
                OutputBufferDoneCB mOutputBufferDoneCb, DrainDoneCB drainDoneCb, ErrorCB errorCb);

    // Initialize the V4L2 encoder for |config|.
    bool initialize(const EncoderConfig& config, c2_status_t* status);

    // Handle the next encode request on the queue.
    void handleEncodeRequest();
    // Handle a request to flush the encoder.
    void handleFlushRequest();
    // Handle a request to drain the encoder.
    void handleDrainRequest();
    // Called when draining the encoder has completed.
    void onDrainDone(bool done);

    // Configure input format on the V4L2 device.
    bool configureInputFormat(bool ubwc);
    // Configure output format on the V4L2 device.
    // Sets the frame's own requests (key frame, LTR, fixed QP) just before it is queued.
    bool applyFrameRequests(const InputFrame::Requests& r);
    bool configureOutputFormat(C2Config::profile_t outputProfile);
    // Configure the session controls for |config| on the V4L2 device.
    bool configureDevice(const EncoderConfig& config);
    // Set one control. Required controls fail the session, others are only logged.
    bool setCtrl(uint32_t id, int32_t value, bool required = false);
    // Number of buffers the device asks for on a queue (V4L2_CID_MIN_BUFFERS_FOR_*).
    size_t minBuffers(uint32_t ctrlId, size_t fallback);
    // Set the regions of interest for the next frame queued.
    bool setRoiRects(const std::vector<RoiRect>& rects);

    // Attempt to start the V4L2 device poller.
    bool startDevicePoll();
    // Attempt to stop the V4L2 device poller.
    bool stopDevicePoll();
    // Called by the V4L2 device poller whenever an error occurred.
    void onPollError();
    // Service I/O on the V4L2 device, called by the V4L2 device poller.
    void serviceDeviceTask(bool event);

    // Enqueue an input buffer to be encoded on the device input queue. Returns whether the
    // operation was successful.
    bool enqueueInputBuffer(std::unique_ptr<InputFrame> frame);
    // Enqueue an output buffer to store the encoded bitstream on the device output queue. Returns
    // whether the operation was successful.
    bool enqueueOutputBuffer();
    // Dequeue an input buffer the V4L2 device has finished encoding on the device input queue.
    // Returns whether a buffer could be dequeued.
    bool dequeueInputBuffer();
    // Dequeue an output buffer containing the encoded bitstream from the device output queue.
    // Returns whether the operation was successful.
    bool dequeueOutputBuffer();

    // Create input buffers on the V4L2 device input queue.
    bool createInputBuffers();
    // Create output buffers on the V4L2 device output queue.
    bool createOutputBuffers();
    // Destroy the input buffers on the V4L2 device input queue.
    void destroyInputBuffers();
    // Destroy the output buffers on the V4L2 device output queue.
    void destroyOutputBuffers();

    // Notify the client an error occurred and switch to the error state.
    void onError();

    // Change the state of the encoder.
    void setState(State state);
    // Get the specified encoder |state| as string.
    static const char* stateToString(State state);

    // The list of currently queued encode requests.
    std::queue<EncodeRequest> mEncodeRequests;

    // The video stream's visible size.
    ui::Size mVisibleSize;
    // Clockwise rotation of the input (0, 90, 180, 270).
    int32_t mRotation = 0;
    bool mGrid = false;
    // The video stream's coded size.
    ui::Size mInputCodedSize;
    // The input layout configured on the V4L2 device.
    std::optional<VideoFrameLayout> mInputLayout;
    // Required output buffer byte size.
    uint32_t mOutputBufferSize = 0;

    // The codec being encoded.
    C2Config::profile_t mProfile = C2Config::PROFILE_UNUSED;
    // The input layout the device reads (from G_FMT).
    InputLayout mDeviceInputLayout;
    // Buffer counts of the device queues.
    size_t mInputBufferCount = kInputBufferCount;
    size_t mOutputBufferCount = kOutputBufferCount;
    // A key frame was requested for the next frame.
    bool mKeyFrameRequested = false;
    // The node has the standard rate control controls (see configureDevice()).
    bool mStdRc = false;
    bool mH264 = false;
    bool mVp8 = false;
    // Regions of interest are enabled on the device.
    bool mRoi = false;


    // The V4L2 device and associated queues used to interact with the device.
    scoped_refptr<V4L2Device> mDevice;
    scoped_refptr<V4L2Queue> mInputQueue;
    scoped_refptr<V4L2Queue> mOutputQueue;

    // List of frames associated with each buffer in the V4L2 device input queue.
    std::vector<std::unique_ptr<InputFrame>> mInputBuffers;
    // List of bitstream buffers associated with each buffer in the V4L2 device output queue.
    std::vector<std::unique_ptr<BitstreamBuffer>> mOutputBuffers;

    // Callbacks to be triggered on various events.
    FetchOutputBufferCB mFetchOutputBufferCb;
    InputBufferDoneCB mInputBufferDoneCb;
    OutputBufferDoneCB mOutputBufferDoneCb;
    DrainDoneCB mDrainDoneCb;
    ErrorCB mErrorCb;

    // The current state of the encoder.
    State mState = State::UNINITIALIZED;

    scoped_refptr<::base::SequencedTaskRunner> mTaskRunner;

    ::base::WeakPtr<V4L2Encoder> mWeakThis;
    ::base::WeakPtrFactory<V4L2Encoder> mWeakThisFactory{this};
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_V4L2_V4L2_ENCODER_H
