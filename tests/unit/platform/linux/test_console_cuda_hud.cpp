/**
 * @file tests/unit/platform/linux/test_console_cuda_hud.cpp
 * @brief Confirm the GPU overlay changes only its label rectangle on the encoder surface.
 */
#ifdef SUNSHINE_ENABLE_CONSOLE
  #include "src/console/cuda_hud.h"
  #include "src/video.h"

  #include <cstdlib>
  #include <gtest/gtest.h>
extern "C" {
  #include <libavutil/hwcontext.h>
}

TEST(ConsoleCudaHud, RejectsNonHardwareFrames) {
  console::cuda_hud_t hud;
  AVFrame frame {};
  frame.format = AV_PIX_FMT_NV12;
  EXPECT_FALSE(hud.render(frame, false));
}

TEST(ConsoleCudaHud, BlendsLumaAndChromaOnTheEncoderSurface) {
  if (!std::getenv("SUNSHINE_TEST_CUDA_NV12_FILE")) {
    GTEST_SKIP() << "Requires a CUDA device";
  }
  AVBufferRef *context {};
  ASSERT_EQ(av_hwdevice_ctx_create(&context, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0), 0);
  video::avcodec_buffer_t device {context};
  video::avcodec_buffer_t pool {av_hwframe_ctx_alloc(device.get())};
  ASSERT_TRUE(pool);
  auto *frames = reinterpret_cast<AVHWFramesContext *>(pool->data);
  frames->format = AV_PIX_FMT_CUDA;
  frames->sw_format = AV_PIX_FMT_NV12;
  frames->width = 128;
  frames->height = 64;
  ASSERT_EQ(av_hwframe_ctx_init(pool.get()), 0);
  video::avcodec_frame_t surface {av_frame_alloc()}, input {av_frame_alloc()};
  ASSERT_TRUE(surface && input);
  ASSERT_EQ(av_hwframe_get_buffer(pool.get(), surface.get(), 0), 0);
  input->width = frames->width;
  input->height = frames->height;
  input->format = AV_PIX_FMT_NV12;
  ASSERT_EQ(av_frame_get_buffer(input.get(), 32), 0);
  std::fill_n(input->data[0], input->linesize[0] * input->height, 100);
  std::fill_n(input->data[1], input->linesize[1] * (input->height / 2), 80);
  console::cuda_hud_t hud;
  for (const bool remote : {false, true}) {
    ASSERT_EQ(av_hwframe_transfer_data(surface.get(), input.get(), 0), 0);
    ASSERT_TRUE(hud.render(*surface, remote));
    video::avcodec_frame_t readback {av_frame_alloc()};
    ASSERT_EQ(av_hwframe_transfer_data(readback.get(), surface.get(), 0), 0);
    const int stride = readback->linesize[0];
    EXPECT_EQ(readback->data[0][0], 100);
    EXPECT_EQ(readback->data[0][8 * stride + 8], 58);
    EXPECT_EQ(readback->data[0][14 * stride + 16], 235);
    EXPECT_EQ(readback->data[0][14 * stride + 20], remote ? 235 : 58);
    EXPECT_EQ(readback->data[1][4 * readback->linesize[1] + 8], 104);
    EXPECT_EQ(readback->data[1][0], 80);
  }
}
#endif
