// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "VideoFrame"

#include <v4l2_codec2/components/VideoFrame.h>

#include <C2AllocatorGralloc.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <log/log.h>

namespace android {

// static
std::unique_ptr<VideoFrame> VideoFrame::Create(std::shared_ptr<C2GraphicBlock> block) {
    if (!block) return nullptr;

    std::vector<int> fds;
    const C2Handle* const handle = block->handle();
    for (int i = 0; i < handle->numFds; i++) {
        fds.emplace_back(handle->data[i]);
    }

    return std::unique_ptr<VideoFrame>(new VideoFrame(std::move(block), std::move(fds)));
}

VideoFrame::VideoFrame(std::shared_ptr<C2GraphicBlock> block, std::vector<int> fds)
      : mGraphicBlock(std::move(block)), mFds(fds) {}

VideoFrame::~VideoFrame() = default;

const std::vector<int>& VideoFrame::getFDs() const {
    return mFds;
}

void VideoFrame::setVisibleRect(const Rect& visibleRect) {
    mVisibleRect = visibleRect;
}

const Rect& VideoFrame::getVisibleRect() const {
    return mVisibleRect;
}

void VideoFrame::setBitstreamId(int32_t bitstreamId) {
    mBitstreamId = bitstreamId;
}

int32_t VideoFrame::getBitstreamId() const {
    return mBitstreamId;
}

namespace {

// Moves the visible rectangle of a mapped YUV 4:2:0 picture to (0, 0).
bool moveToOrigin(C2GraphicView& view, const Rect& rect) {
    const C2PlanarLayout& layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3) return false;
    if ((rect.left | rect.top | rect.width() | rect.height()) & 1) return false;

    uint8_t* const* data = view.data();
    const C2PlaneInfo& y = layout.planes[C2PlanarLayout::PLANE_Y];
    const C2PlaneInfo& u = layout.planes[C2PlanarLayout::PLANE_U];
    const C2PlaneInfo& v = layout.planes[C2PlanarLayout::PLANE_V];
    if (y.colInc != 1 || y.allocatedDepth != 8 || u.colSampling != 2 || u.rowSampling != 2) {
        return false;
    }
    // Rows move up and left, so copying top to bottom never overwrites a
    // source row before it is read; memmove covers the overlap within a row.
    auto move = [](uint8_t* base, int32_t rowInc, int32_t colInc, int32_t left, int32_t top,
                   size_t rowBytes, int32_t rows) {
        const uint8_t* src = base + (ptrdiff_t)top * rowInc + (ptrdiff_t)left * colInc;
        for (int32_t r = 0; r < rows; r++) {
            memmove(base + (ptrdiff_t)r * rowInc, src + (ptrdiff_t)r * rowInc, rowBytes);
        }
    };
    const int32_t w = rect.width(), h = rect.height();
    move(data[C2PlanarLayout::PLANE_Y], y.rowInc, 1, rect.left, rect.top, w, h);
    if (u.colInc == 2 && v.colInc == 2 &&
        std::abs(data[C2PlanarLayout::PLANE_V] - data[C2PlanarLayout::PLANE_U]) == 1) {
        // Interleaved chroma (NV12/NV21): move both planes as one.
        uint8_t* uv = std::min(data[C2PlanarLayout::PLANE_U], data[C2PlanarLayout::PLANE_V]);
        move(uv, u.rowInc, 2, rect.left / 2, rect.top / 2, w, h / 2);
    } else if (u.colInc == 1 && v.colInc == 1) {
        move(data[C2PlanarLayout::PLANE_U], u.rowInc, 1, rect.left / 2, rect.top / 2, w / 2, h / 2);
        move(data[C2PlanarLayout::PLANE_V], v.rowInc, 1, rect.left / 2, rect.top / 2, w / 2, h / 2);
    } else {
        return false;
    }
    return true;
}

}  // namespace

C2ConstGraphicBlock VideoFrame::getGraphicBlock() {
    // Codec2 clients copy a ByteBuffer output from the top-left corner of the
    // block and ignore the crop offset, so a picture placed away from (0, 0)
    // is moved there. If the block can't be mapped, the offset crop is kept
    // (a Surface honours it).
    if (mVisibleRect.left != 0 || mVisibleRect.top != 0) {
        C2GraphicView view = mGraphicBlock->map().get();
        if (view.error() == C2_OK && moveToOrigin(view, mVisibleRect)) {
            mVisibleRect = Rect(mVisibleRect.width(), mVisibleRect.height());
        } else {
            ALOGW("visible rect %d,%d %dx%d not moved to the origin", mVisibleRect.left,
                  mVisibleRect.top, mVisibleRect.width(), mVisibleRect.height());
        }
    }
    return mGraphicBlock->share(C2Rect(mVisibleRect.width(), mVisibleRect.height())
                                        .at(mVisibleRect.left, mVisibleRect.top),
                                C2Fence());
}

}  // namespace android
