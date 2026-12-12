// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "V4L2EncodeComponent"

#include <v4l2_codec2/v4l2/V4L2EncodeComponent.h>

#include <algorithm>

#include <base/bind_helpers.h>

#include <cutils/properties.h>

#include <v4l2_codec2/common/H264.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/components/EncodeInterface.h>
#include <v4l2_codec2/v4l2/V4L2Encoder.h>

namespace android {

// static
std::atomic<int32_t> V4L2EncodeComponent::sConcurrentInstances = 0;

// static
std::shared_ptr<C2Component> V4L2EncodeComponent::create(
        C2String name, c2_node_id_t id, std::shared_ptr<EncodeInterface> intfImpl,
        C2ComponentFactory::ComponentDeleter deleter) {
    ALOGV("%s(%s)", __func__, name.c_str());

    static const int32_t kMaxConcurrentInstances =
            property_get_int32("ro.vendor.v4l2_codec2.encode_concurrent_instances", -1);

    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    if (kMaxConcurrentInstances >= 0 && sConcurrentInstances.load() >= kMaxConcurrentInstances) {
        ALOGW("Cannot create additional encoder, maximum number of instances reached: %d",
              kMaxConcurrentInstances);
        return nullptr;
    }

    return std::shared_ptr<C2Component>(new V4L2EncodeComponent(name, id, std::move(intfImpl)),
                                        deleter);
}

V4L2EncodeComponent::V4L2EncodeComponent(C2String name, c2_node_id_t id,
                                         std::shared_ptr<EncodeInterface> interface)
      : EncodeComponent(name, id, interface) {
    ALOGV("%s():", __func__);
    sConcurrentInstances.fetch_add(1, std::memory_order_relaxed);
}

V4L2EncodeComponent::~V4L2EncodeComponent() {
    ALOGV("%s():", __func__);
    sConcurrentInstances.fetch_sub(1, std::memory_order_relaxed);
}

bool V4L2EncodeComponent::initializeEncoder() {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mEncoder);

    mLastFrameTime = std::nullopt;

    EncoderConfig config = mInterface->getEncoderConfig();
    config.ubwcInput = mUbwcInput;

    // The parameter sets go to the framework as codec config.
    mExtractCSD = isH264Profile(config.profile) ||
                  (config.profile >= C2Config::PROFILE_HEVC_MAIN &&
                   config.profile <= C2Config::PROFILE_HEVC_3D_MAIN);

    if (property_get_bool("persist.vendor.v4l2_codec2.disable_vbr", false) &&
        config.bitrateMode == C2Config::BITRATE_VARIABLE) {
        ALOGW("VBR is disabled on this device");
        config.bitrateMode = C2Config::BITRATE_CONST;
    }
    mBitrateMode = config.bitrateMode;
    mBitrate = config.bitrate;
    mFramerate = static_cast<uint32_t>(config.frameRate + 0.5f);
    mReorder = config.bFrames > 0;
    mTilesPerFrame = std::max(1u, config.tiles);
    mTilesDone.clear();

    mEncoder = V4L2Encoder::create(
            config, ::base::BindRepeating(&V4L2EncodeComponent::fetchOutputBlock, mWeakThis),
            ::base::BindRepeating(&V4L2EncodeComponent::onInputBufferDone, mWeakThis),
            ::base::BindRepeating(&V4L2EncodeComponent::onOutputBufferDone, mWeakThis),
            ::base::BindRepeating(&V4L2EncodeComponent::onDrainDone, mWeakThis),
            ::base::BindRepeating(&V4L2EncodeComponent::reportError, mWeakThis, C2_CORRUPTED),
            mEncoderTaskRunner, &mStartStatus);
    if (!mEncoder) {
        ALOGE("Failed to create V4L2Encoder (profile: %s, status %d)",
              profileToString(config.profile), mStartStatus);
        return false;
    }

    return true;
}

}  // namespace android
