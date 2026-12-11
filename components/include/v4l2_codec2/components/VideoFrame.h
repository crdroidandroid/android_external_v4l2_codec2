// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_FRAME_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_FRAME_H

#include <memory>
#include <optional>
#include <vector>

#include <C2Buffer.h>

#include <ui/Rect.h>
#include <v4l2_codec2/common/HEVCNalParser.h>

namespace android {

// Wrap C2GraphicBlock and provide essential information from C2GraphicBlock.
class VideoFrame {
public:
    // Create the instance from C2GraphicBlock. return nullptr if any error occurs.
    static std::unique_ptr<VideoFrame> Create(std::shared_ptr<C2GraphicBlock> block);
    ~VideoFrame();

    // Return the file descriptors of the corresponding buffer.
    const std::vector<int>& getFDs() const;

    // Getter and setter of the visible rectangle.
    void setVisibleRect(const Rect& visibleRect);
    const Rect& getVisibleRect() const;
    // The size of the wrapped graphic block.
    uint32_t blockWidth() const { return mGraphicBlock->width(); }
    uint32_t blockHeight() const { return mGraphicBlock->height(); }

    // Getter and setter of the bitstream ID of the corresponding input bitstream.
    void setBitstreamId(int32_t bitstreamId);
    int32_t getBitstreamId() const;

    // Whether the decoder reported the frame as interlaced (two fields woven
    // into one frame).
    void setInterlaced(bool interlaced) { mInterlaced = interlaced; }
    bool isInterlaced() const { return mInterlaced; }

    // HDR10 static metadata the decoder read from the stream for this frame,
    // in SEI units (used where the component cannot parse the bitstream).
    void setHdrSei(const HEVCNalParser::HdrSei& sei) { mHdrSei = sei; }
    const std::optional<HEVCNalParser::HdrSei>& getHdrSei() const { return mHdrSei; }

    // Get the read-only C2GraphicBlock, should be called after calling setVisibleRect().
    C2ConstGraphicBlock getGraphicBlock();

private:
    VideoFrame(std::shared_ptr<C2GraphicBlock> block, std::vector<int> fds);

    std::shared_ptr<C2GraphicBlock> mGraphicBlock;
    std::vector<int> mFds;
    Rect mVisibleRect;
    int32_t mBitstreamId = -1;
    bool mInterlaced = false;
    std::optional<HEVCNalParser::HdrSei> mHdrSei;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_VIDEO_FRAME_H
