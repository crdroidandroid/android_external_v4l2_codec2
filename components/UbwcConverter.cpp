// Copyright 2026 ergdevops
// SPDX-License-Identifier: BSD-3-Clause

//#define LOG_NDEBUG 0
#define LOG_TAG "UbwcConverter"

#include <v4l2_codec2/components/UbwcConverter.h>

#include <dlfcn.h>
#include <sys/mman.h>

#include <future>
#include <mutex>

#include <C2AllocatorGralloc.h>
#include <C2BlockInternal.h>
#include <C2PlatformSupport.h>
#include <c2d2.h>
#include <gr_priv_handle.h>
#include <log/log.h>
#include <system/graphics.h>
#include <media/msm_media_info.h>

namespace android {

struct UbwcConverter::Api {
    void* lib = nullptr;
    C2D_STATUS (*createSurface)(uint32*, uint32, C2D_SURFACE_TYPE, void*) = nullptr;
    C2D_STATUS (*destroySurface)(uint32) = nullptr;
    C2D_STATUS (*draw)(uint32, uint32, C2D_RECT*, uint32, uint32, C2D_OBJECT*, uint32) = nullptr;
    C2D_STATUS (*finish)(uint32) = nullptr;
    C2D_STATUS (*mapAddr)(int, void*, size_t, size_t, uint32, void**) = nullptr;
    C2D_STATUS (*unmapAddr)(void*) = nullptr;

    ~Api() {
        if (lib) dlclose(lib);
    }
};

namespace {

// A gralloc buffer mapped for the blit: C2D needs host and GPU addresses of
// every plane.
class MappedBuffer {
public:
    MappedBuffer(const C2Handle* c2Handle, int prot) {
        mHandle = UnwrapNativeCodec2GrallocHandle(c2Handle);
        if (mHandle == nullptr || private_handle_t::validate(mHandle) != 0) return;
        const auto* priv = reinterpret_cast<const private_handle_t*>(mHandle);
        if (priv->offset != 0) {
            ALOGE("Buffer data at offset %u", priv->offset);
            return;
        }
        mFd = priv->fd;
        mSize = priv->size;
        void* base = mmap(nullptr, mSize, prot, MAP_SHARED, mFd, 0);
        if (base != MAP_FAILED) mBase = static_cast<uint8_t*>(base);
    }
    ~MappedBuffer() {
        if (mBase) munmap(mBase, mSize);
        if (mHandle) native_handle_delete(mHandle);
    }
    bool valid() const { return mBase != nullptr; }
    int fd() const { return mFd; }
    size_t size() const { return mSize; }
    uint8_t* base() const { return mBase; }

private:
    native_handle_t* mHandle = nullptr;
    int mFd = -1;
    size_t mSize = 0;
    uint8_t* mBase = nullptr;
};

}  // namespace

// static
std::unique_ptr<UbwcConverter> UbwcConverter::Create() {
    auto api = std::make_unique<Api>();
    api->lib = dlopen("libC2D2.so", RTLD_NOW);
    if (!api->lib) {
        ALOGE("Cannot load libC2D2.so: %s", dlerror());
        return nullptr;
    }
    api->createSurface = reinterpret_cast<decltype(api->createSurface)>(
            dlsym(api->lib, "c2dCreateSurface"));
    api->destroySurface = reinterpret_cast<decltype(api->destroySurface)>(
            dlsym(api->lib, "c2dDestroySurface"));
    api->draw = reinterpret_cast<decltype(api->draw)>(dlsym(api->lib, "c2dDraw"));
    api->finish = reinterpret_cast<decltype(api->finish)>(dlsym(api->lib, "c2dFinish"));
    api->mapAddr = reinterpret_cast<decltype(api->mapAddr)>(dlsym(api->lib, "c2dMapAddr"));
    api->unmapAddr = reinterpret_cast<decltype(api->unmapAddr)>(dlsym(api->lib, "c2dUnMapAddr"));
    if (!api->createSurface || !api->destroySurface || !api->draw || !api->finish ||
        !api->mapAddr || !api->unmapAddr) {
        ALOGE("libC2D2.so lacks the blit API");
        return nullptr;
    }
    return std::unique_ptr<UbwcConverter>(new UbwcConverter(std::move(api)));
}

// static
std::shared_ptr<UbwcConverter> UbwcConverter::Get() {
    static const std::shared_ptr<UbwcConverter> sConverter(Create().release());
    return sConverter;
}

// static
void UbwcConverter::Warm(bool wait) {
    static std::once_flag sOnce;
    static std::shared_future<void> sDone;
    std::call_once(sOnce, [] { sDone = std::async(std::launch::async, WarmUp).share(); });
    if (wait) sDone.wait();
}

// static
void UbwcConverter::WarmUp() {
    std::shared_ptr<UbwcConverter> converter = Get();
    std::shared_ptr<C2Allocator> allocator;
    if (!converter || GetCodec2PlatformAllocatorStore()->fetchAllocator(
                              C2PlatformAllocatorStore::GRALLOC, &allocator) != C2_OK) {
        return;
    }
    constexpr uint32_t kSize = 64;
    constexpr uint32_t kNv12Ubwc = 0x7FA30C06;  // HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS_UBWC
    std::shared_ptr<C2GraphicAllocation> srcAlloc, dstAlloc;
    if (allocator->newGraphicAllocation(
                kSize, kSize, kNv12Ubwc,
                C2MemoryUsage(C2AndroidMemoryUsage::HW_CODEC_WRITE |
                              C2AndroidMemoryUsage::HW_TEXTURE_READ),
                &srcAlloc) != C2_OK ||
        allocator->newGraphicAllocation(
                kSize, kSize, HAL_PIXEL_FORMAT_YCBCR_420_888,
                C2MemoryUsage(C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE),
                &dstAlloc) != C2_OK) {
        ALOGW("No buffers to set up the GPU path");
        return;
    }
    std::shared_ptr<C2GraphicBlock> src = _C2BlockFactory::CreateGraphicBlock(srcAlloc);
    std::shared_ptr<C2GraphicBlock> dst = _C2BlockFactory::CreateGraphicBlock(dstAlloc);
    if (!src || !dst) return;
    const bool ok = converter->convert(src->share(C2Rect(kSize, kSize), C2Fence()),
                                       /*tenBit=*/false, /*interlaced=*/false, /*bob=*/false, *dst);
    ALOGI("GPU path set up%s", ok ? "" : " (the blit failed)");
}

UbwcConverter::UbwcConverter(std::unique_ptr<Api> api) : mApi(std::move(api)) {}

UbwcConverter::~UbwcConverter() = default;

bool UbwcConverter::convert(const C2ConstGraphicBlock& src, bool tenBit, bool interlaced,
                            bool bob, C2GraphicBlock& dst) {
    // libC2D2 has one GPU queue for the process.
    static std::mutex sLock;
    std::lock_guard<std::mutex> lock(sLock);
    const uint32_t width = src.width();
    const uint32_t height = src.height();
    if (dst.width() < width || dst.height() < height) {
        ALOGE("Target %ux%u is smaller than the frame %ux%u", dst.width(), dst.height(), width,
              height);
        return false;
    }
    // Venus 10-bit UBWC has no field layout.
    if (tenBit && interlaced) {
        ALOGE("Interlaced 10-bit UBWC frames are not supported");
        return false;
    }

    // The target's layout, from its CPU mapping.
    uint32_t yuvFormat;
    size_t offset[3];
    int32_t stride[3];
    int planes;
    {
        C2GraphicView view = dst.map().get();
        if (view.error() != C2_OK) {
            ALOGE("Cannot map the target (%d)", view.error());
            return false;
        }
        const C2PlanarLayout& layout = view.layout();
        if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3 ||
            layout.planes[C2PlanarLayout::PLANE_Y].allocatedDepth != 8) {
            ALOGE("The target is not 8-bit YUV");
            return false;
        }
        const uint8_t* y = view.data()[C2PlanarLayout::PLANE_Y];
        const uint8_t* u = view.data()[C2PlanarLayout::PLANE_U];
        const uint8_t* v = view.data()[C2PlanarLayout::PLANE_V];
        const C2PlaneInfo& yInfo = layout.planes[C2PlanarLayout::PLANE_Y];
        const C2PlaneInfo& uInfo = layout.planes[C2PlanarLayout::PLANE_U];
        const C2PlaneInfo& vInfo = layout.planes[C2PlanarLayout::PLANE_V];
        if (yInfo.colInc != 1 || uInfo.colInc != vInfo.colInc || uInfo.rowInc != vInfo.rowInc) {
            ALOGE("Unsupported target layout");
            return false;
        }
        offset[0] = 0;
        stride[0] = yInfo.rowInc;
        if (uInfo.colInc == 2 && v == u + 1) {
            yuvFormat = C2D_COLOR_FORMAT_420_NV12;
            offset[1] = u - y;
            stride[1] = uInfo.rowInc;
            planes = 2;
        } else if (uInfo.colInc == 2 && u == v + 1) {
            yuvFormat = C2D_COLOR_FORMAT_420_NV21;
            offset[1] = v - y;
            stride[1] = vInfo.rowInc;
            planes = 2;
        } else if (uInfo.colInc == 1) {
            yuvFormat = C2D_COLOR_FORMAT_420_I420;
            offset[1] = u - y;
            offset[2] = v - y;
            stride[1] = stride[2] = uInfo.rowInc;
            planes = 3;
        } else {
            ALOGE("Unsupported target chroma layout");
            return false;
        }
        if (u < y || v < y) {
            ALOGE("Unsupported target plane order");
            return false;
        }
    }

    MappedBuffer srcBuf(src.handle(), PROT_READ);
    MappedBuffer dstBuf(dst.handle(), PROT_READ | PROT_WRITE);
    if (!srcBuf.valid() || !dstBuf.valid()) {
        ALOGE("Cannot map the buffers");
        return false;
    }
    void* srcGpu = nullptr;
    void* dstGpu = nullptr;
    if (mApi->mapAddr(srcBuf.fd(), srcBuf.base(), srcBuf.size(), 0, 0, &srcGpu) !=
                C2D_STATUS_OK ||
        mApi->mapAddr(dstBuf.fd(), dstBuf.base(), dstBuf.size(), 0, 0, &dstGpu) !=
                C2D_STATUS_OK) {
        ALOGE("c2dMapAddr failed");
        if (srcGpu) mApi->unmapAddr(srcGpu);
        return false;
    }
    auto srcPhys = [&](size_t off) {
        return static_cast<void*>(static_cast<uint8_t*>(srcGpu) + off);
    };
    auto dstPhys = [&](size_t off) {
        return static_cast<void*>(static_cast<uint8_t*>(dstGpu) + off);
    };

    // An interlaced frame holds a top and a bottom field image, each laid out
    // as a UBWC frame of half the height: Y metadata, Y, UV metadata, UV.
    const unsigned int colorFmt = tenBit ? COLOR_FMT_NV12_BPP10_UBWC : COLOR_FMT_NV12_UBWC;
    const uint32_t fields = interlaced ? 2 : 1;
    // Fields drawn: a bob deinterlace draws the top one only.
    const uint32_t drawn = interlaced && !bob ? 2 : 1;
    const uint32_t fieldHeight = interlaced ? (height + 1) >> 1 : height;
    const size_t yMeta = MSM_MEDIA_ALIGN(VENUS_Y_META_STRIDE(colorFmt, width) *
                                                 VENUS_Y_META_SCANLINES(colorFmt, fieldHeight),
                                         4096);
    const size_t yData = MSM_MEDIA_ALIGN(
            VENUS_Y_STRIDE(colorFmt, width) * VENUS_Y_SCANLINES(colorFmt, fieldHeight), 4096);
    const size_t uvMeta = MSM_MEDIA_ALIGN(VENUS_UV_META_STRIDE(colorFmt, width) *
                                                  VENUS_UV_META_SCANLINES(colorFmt, fieldHeight),
                                          4096);
    const size_t uvData = MSM_MEDIA_ALIGN(
            VENUS_UV_STRIDE(colorFmt, width) * VENUS_UV_SCANLINES(colorFmt, fieldHeight), 4096);
    const size_t fieldSize = yMeta + yData + uvMeta + uvData;
    if (fieldSize * fields > srcBuf.size()) {
        ALOGE("UBWC frame (%zu bytes) larger than its buffer (%zu)", fieldSize * fields,
              srcBuf.size());
        mApi->unmapAddr(dstGpu);
        mApi->unmapAddr(srcGpu);
        return false;
    }

    bool ok = true;
    for (uint32_t field = 0; field < drawn && ok; field++) {
        C2D_YUV_SURFACE_DEF srcDef = {};
        srcDef.format = (tenBit ? C2D_COLOR_FORMAT_420_TP10 : C2D_COLOR_FORMAT_420_NV12) |
                        C2D_FORMAT_UBWC_COMPRESSED;
        srcDef.width = width;
        srcDef.height = fieldHeight;
        const size_t srcY = field * fieldSize;
        const size_t srcUv = srcY + yMeta + yData;
        srcDef.plane0 = srcBuf.base() + srcY;
        srcDef.phys0 = srcPhys(srcY);
        srcDef.stride0 = VENUS_Y_STRIDE(colorFmt, width);
        srcDef.plane1 = srcBuf.base() + srcUv;
        srcDef.phys1 = srcPhys(srcUv);
        srcDef.stride1 = VENUS_UV_STRIDE(colorFmt, width);

        // A woven field goes to every other line of the target, the bottom
        // one starting a line down. A bob field fills the whole target.
        const uint32_t dstHeight = drawn == 2 ? fieldHeight : height;
        C2D_YUV_SURFACE_DEF dstDef = {};
        dstDef.format = yuvFormat;
        dstDef.width = width;
        dstDef.height = dstHeight;
        size_t off[3];
        int32_t st[3];
        for (int p = 0; p < planes; p++) {
            off[p] = offset[p] + field * stride[p];
            st[p] = stride[p] * drawn;
        }
        dstDef.plane0 = dstBuf.base() + off[0];
        dstDef.phys0 = dstPhys(off[0]);
        dstDef.stride0 = st[0];
        dstDef.plane1 = dstBuf.base() + off[1];
        dstDef.phys1 = dstPhys(off[1]);
        dstDef.stride1 = st[1];
        if (planes == 3) {
            dstDef.plane2 = dstBuf.base() + off[2];
            dstDef.phys2 = dstPhys(off[2]);
            dstDef.stride2 = st[2];
        }

        const auto type = static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_YUV_HOST |
                                                        C2D_SURFACE_WITH_PHYS);
        uint32 srcId = 0, dstId = 0;
        if (mApi->createSurface(&srcId, C2D_SOURCE, type, &srcDef) != C2D_STATUS_OK ||
            mApi->createSurface(&dstId, C2D_TARGET, type, &dstDef) != C2D_STATUS_OK) {
            ALOGE("c2dCreateSurface failed");
            ok = false;
        } else {
            C2D_OBJECT object = {};
            object.surface_id = srcId;
            // A bob field is stretched bilinearly; everything else is a 1:1 copy.
            object.config_mask = C2D_SOURCE_RECT_BIT | C2D_TARGET_RECT_BIT |
                                 (dstHeight == fieldHeight ? C2D_NO_BILINEAR_BIT : 0) |
                                 C2D_NO_ANTIALIASING_BIT | C2D_ALPHA_BLEND_NONE;
            object.source_rect.width = width << 16;
            object.source_rect.height = fieldHeight << 16;
            object.target_rect.width = width << 16;
            object.target_rect.height = dstHeight << 16;
            if (mApi->draw(dstId, C2D_TARGET_ROTATE_0, nullptr, 0, 0, &object, 1) !=
                C2D_STATUS_OK) {
                ALOGE("c2dDraw failed (%ux%u %s field %u)", width, fieldHeight,
                      tenBit ? "TP10" : "NV12", field);
                ok = false;
            } else {
                mApi->finish(dstId);
            }
        }
        if (dstId) mApi->destroySurface(dstId);
        if (srcId) mApi->destroySurface(srcId);
    }

    mApi->unmapAddr(dstGpu);
    mApi->unmapAddr(srcGpu);
    return ok;
}

}  // namespace android
