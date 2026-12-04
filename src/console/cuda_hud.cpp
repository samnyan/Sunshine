/**
 * @file src/console/cuda_hud.cpp
 * @brief Composite a translucent source label directly on an uploaded CUDA NV12 frame.
 */
#include "cuda_hud.h"

#include "src/logging.h"

#include <ffnvcodec/dynlink_loader.h>
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
}

namespace console {
  namespace {
    // The driver JITs this small integer kernel. The headless build needs no CUDA compiler.
    // Each thread owns one luma sample; even x/y threads also blend the corresponding UV pair.
    constexpr char kernel[] = R"ptx(.version 6.0
.target sm_50
.address_size 64
.const .align 4 .u32 glyphs[14] = {
    // HDMI, then PS5. Each value packs a complete row of 5x7 glyphs.
    0x7d13d1, 0x11b451, 0x115451, 0x11545f, 0x111451, 0x111451, 0x7d13d1,
    0x1f78f, 0x1051, 0x1051, 0xf38f, 0x10401, 0x10401, 0xf3c1
};
.visible .entry source_label(.param .u64 luma, .param .u64 chroma, .param .u32 pitch_y, .param .u32 pitch_uv, .param .u32 label, .param .u32 white_level, .param .u32 black_level) {
    .reg .u32 %r<24>;
    .reg .u64 %d<6>;
    .reg .pred %p<4>;
    mov.u32 %r0, %ctaid.x;
    mov.u32 %r1, %tid.x;
    mad.lo.u32 %r0, %r0, 16, %r1;
    mov.u32 %r1, %ctaid.y;
    mov.u32 %r2, %tid.y;
    mad.lo.u32 %r1, %r1, 8, %r2;
    // Map the interior of the 112x40 label to its 24x7 bitmap, at four pixels per dot.
    sub.u32 %r3, %r0, 8;
    shr.u32 %r3, %r3, 2;
    sub.u32 %r4, %r1, 6;
    shr.u32 %r4, %r4, 2;
    mov.u32 %r5, 0;
    setp.ge.u32 %p0, %r3, 24;
    setp.ge.u32 %p1, %r4, 7;
    or.pred %p0, %p0, %p1;
    @%p0 bra blend;
    ld.param.u32 %r6, [label];
    mad.lo.u32 %r6, %r6, 7, %r4;
    mov.u64 %d0, glyphs;
    mad.wide.u32 %d0, %r6, 4, %d0;
    ld.const.u32 %r5, [%d0];
    shr.u32 %r5, %r5, %r3;
    and.b32 %r5, %r5, 1;
blend:
    add.u32 %r0, %r0, 8;
    add.u32 %r1, %r1, 8;
    ld.param.u64 %d1, [luma];
    ld.param.u32 %r7, [pitch_y];
    mad.lo.u32 %r8, %r1, %r7, %r0;
    mad.wide.u32 %d1, %r8, 1, %d1;
    ld.global.u8 %r9, [%d1];
    ld.param.u32 %r10, [black_level];
    ld.param.u32 %r11, [white_level];
    add.u32 %r9, %r9, %r10;
    shr.u32 %r9, %r9, 1;
    setp.ne.u32 %p0, %r5, 0;
    selp.u32 %r9, %r11, %r9, %p0;
    st.global.u8 [%d1], %r9;
    or.b32 %r12, %r0, %r1;
    and.b32 %r12, %r12, 1;
    setp.ne.u32 %p2, %r12, 0;
    @%p2 ret;
    ld.param.u64 %d2, [chroma];
    ld.param.u32 %r13, [pitch_uv];
    shr.u32 %r14, %r1, 1;
    mad.lo.u32 %r14, %r14, %r13, %r0;
    mad.wide.u32 %d2, %r14, 1, %d2;
    ld.global.u8 %r15, [%d2];
    ld.global.u8 %r16, [%d2+1];
    add.u32 %r15, %r15, 128;
    add.u32 %r16, %r16, 128;
    shr.u32 %r15, %r15, 1;
    shr.u32 %r16, %r16, 1;
    st.global.u8 [%d2], %r15;
    st.global.u8 [%d2+1], %r16;
    ret;
})ptx";

  }  // namespace

  struct cuda_hud_t::impl_t {
    CudaFunctions *driver {};  ///< Dynamically loaded CUDA Driver API.
    AVBufferRef *frames {};  ///< Retain the device until the module is unloaded.
    CUcontext context {};  ///< FFmpeg's owning CUDA context.
    CUmodule module {};  ///< Driver-compiled PTX module.
    CUfunction draw {};  ///< In-place NV12 blend kernel.
    bool failed {};  ///< Suppress retries for an unsupported encoder session.

    ~impl_t() {
      if (module && driver->cuCtxPushCurrent(context) == CUDA_SUCCESS) {
        driver->cuModuleUnload(module);
        CUcontext popped;
        driver->cuCtxPopCurrent(&popped);
      }
      if (driver) {
        cuda_free_functions(&driver);
      }
      av_buffer_unref(&frames);
    }
  };

  cuda_hud_t::cuda_hud_t() = default;
  cuda_hud_t::~cuda_hud_t() = default;

  bool cuda_hud_t::render(AVFrame &frame, bool remote) {
    if (frame.format != AV_PIX_FMT_CUDA || !frame.hw_frames_ctx || frame.width < 120 || frame.height < 48) {
      return false;
    }
    const auto *pool = reinterpret_cast<AVHWFramesContext *>(frame.hw_frames_ctx->data);
    if (pool->sw_format != AV_PIX_FMT_NV12) {
      return false;
    }
    auto *cuda = static_cast<AVCUDADeviceContext *>(pool->device_ctx->hwctx);
    if (!impl || impl->context != cuda->cuda_ctx) {
      impl = std::make_unique<impl_t>();
      impl->frames = av_buffer_ref(frame.hw_frames_ctx);
      impl->context = cuda->cuda_ctx;
      impl->failed = !impl->frames || cuda_load_functions(&impl->driver, nullptr) < 0;
    }
    if (impl->failed) {
      return false;
    }
    auto *driver = impl->driver;
    if (driver->cuCtxPushCurrent(impl->context) != CUDA_SUCCESS) {
      return false;
    }
    auto checked = [driver](CUresult result, const char *operation) {
      if (result == CUDA_SUCCESS) {
        return true;
      }
      const char *reason = nullptr;
      driver->cuGetErrorName(result, &reason);
      BOOST_LOG(warning) << "Console CUDA label: " << operation << " failed: " << (reason ? reason : "unknown error") << " (" << result << ')';
      return false;
    };
    bool ready = true;
    if (!impl->module) {
      ready = checked(driver->cuModuleLoadData(&impl->module, kernel), "load PTX") &&
              checked(driver->cuModuleGetFunction(&impl->draw, impl->module, "source_label"), "find kernel");
    }
    if (ready) {
      unsigned label = remote ? 1 : 0;
      unsigned white = frame.color_range == AVCOL_RANGE_JPEG ? 255 : 235;
      unsigned black = frame.color_range == AVCOL_RANGE_JPEG ? 0 : 16;
      void *args[] = {&frame.data[0], &frame.data[1], &frame.linesize[0], &frame.linesize[1], &label, &white, &black};
      ready = checked(driver->cuLaunchKernel(impl->draw, 7, 5, 1, 16, 8, 1, 0, cuda->stream, args, nullptr), "launch kernel") &&
              checked(driver->cuStreamSynchronize(cuda->stream), "finish kernel");
    }
    CUcontext popped;
    driver->cuCtxPopCurrent(&popped);
    if (!ready) {
      impl->failed = true;
    }
    return ready;
  }
}  // namespace console
