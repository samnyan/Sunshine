/**
 * @file tests/unit/platform/linux/test_console_formats.cpp
 * @brief Exercise the Linux Console's raw V4L2 layouts and MJPEG decoder.
 */

#ifdef SUNSHINE_ENABLE_CONSOLE

  // standard includes
  #include <algorithm>
  #include <array>
  #include <cstdio>
  #include <cstdlib>
  #include <vector>

  // platform includes
  #include <linux/videodev2.h>

  // lib includes
  #include <gtest/gtest.h>
  #include <jpeglib.h>

  // local includes
  #include "src/platform/linux/console_v4l2.h"

namespace {
  using platf::console::bgr0_pixel_t;
  using platf::console::testing::convert_frame;
  using platf::console::testing::copy_native_nv12;

  constexpr int jpeg_width = 16;  ///< Width encoded by the JPEG fixture.
  constexpr int jpeg_height = 8;  ///< Height encoded by the JPEG fixture.

  /** @brief Format of a padded, progressive Rec.709 NV12 test image. */
  v4l2_pix_format native_format() {
    v4l2_pix_format format {};
    format.width = 8;
    format.height = 4;
    format.pixelformat = V4L2_PIX_FMT_NV12;
    format.field = V4L2_FIELD_NONE;
    format.bytesperline = 16;
    format.sizeimage = 96;
    format.colorspace = V4L2_COLORSPACE_REC709;
    return format;
  }

  /** @brief Preserve active bytes after the source is reused, with one shared BGR0 fallback. */
  TEST(ConsoleV4L2NativeNv12, CopiesTransparentActiveRowsIntoIndependentStorage) {
    const auto format = native_format();
    std::vector<std::uint8_t> input(format.sizeimage, 251);
    std::vector<std::uint8_t> expected;
    for (unsigned row = 0; row < 6; ++row) {
      const std::uint8_t value = row < 4 ? 16 + row * 15 : 128;
      std::fill_n(input.begin() + row * format.bytesperline, format.width, value);
      expected.insert(expected.end(), format.width, value);
    }
    const auto native = copy_native_nv12(format, input, input.size(), 8, 4, {video::colorspace_e::rec709, false, 8});
    ASSERT_TRUE(native);
    std::ranges::fill(input, 0);
    EXPECT_EQ(native->stride, 8);
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), native->bytes.begin()));
    const auto fallback = native->bgr0();
    ASSERT_TRUE(fallback);
    EXPECT_EQ(fallback->size(), 32U);
    EXPECT_EQ(fallback, native->bgr0());
  }

  /** @brief Force conversion for geometry, color, format and payload disagreements. */
  TEST(ConsoleV4L2NativeNv12, RequiresExactGeometryAndColorimetry) {
    auto format = native_format();
    const std::vector<std::uint8_t> input(format.sizeimage, 128);
    const video::sunshine_colorspace_t rec709 {video::colorspace_e::rec709, false, 8};
    EXPECT_FALSE(copy_native_nv12(format, input, input.size(), 16, 8, rec709));
    EXPECT_FALSE(copy_native_nv12(format, input, input.size(), 8, 4, {video::colorspace_e::rec601, false, 8}));
    EXPECT_FALSE(copy_native_nv12(format, input, input.size(), 8, 4, {video::colorspace_e::rec709, true, 8}));
    EXPECT_FALSE(copy_native_nv12(format, input, input.size(), 8, 4, {video::colorspace_e::rec709, false, 10}));
    const auto active_bytes = format.bytesperline * (format.height + format.height / 2 - 1) + format.width;
    EXPECT_TRUE(copy_native_nv12(format, input, active_bytes, 8, 4, rec709));
    EXPECT_FALSE(copy_native_nv12(format, input, active_bytes - 1, 8, 4, rec709));
    format.ycbcr_enc = V4L2_YCBCR_ENC_601;
    EXPECT_FALSE(copy_native_nv12(format, input, input.size(), 8, 4, rec709));
    format.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
    format.xfer_func = V4L2_XFER_FUNC_SRGB;
    EXPECT_FALSE(copy_native_nv12(format, input, input.size(), 8, 4, rec709));
  }

  /**
   * @brief Encode a solid RGB fixture with standard quantization and Huffman tables.
   *
   * @param include_huffman_tables Emit DHT markers, which some UVC devices omit.
   * @param progressive Encode multiple scans to exercise rejection before decompression.
   * @return Complete JPEG frame.
   */
  std::vector<std::uint8_t> make_jpeg(bool include_huffman_tables, bool progressive = false) {
    jpeg_error_mgr error {};
    jpeg_compress_struct compressor {};
    compressor.err = jpeg_std_error(&error);
    jpeg_create_compress(&compressor);
    unsigned char *out = nullptr;
    unsigned long size = 0;
    jpeg_mem_dest(&compressor, &out, &size);
    compressor.image_width = jpeg_width;
    compressor.image_height = jpeg_height;
    compressor.input_components = 3;
    compressor.in_color_space = JCS_RGB;
    jpeg_set_defaults(&compressor);
    if (progressive) {
      jpeg_simple_progression(&compressor);
    }
    if (!include_huffman_tables) {
      for (auto *table : compressor.dc_huff_tbl_ptrs) {
        if (table) {
          table->sent_table = TRUE;
        }
      }
      for (auto *table : compressor.ac_huff_tbl_ptrs) {
        if (table) {
          table->sent_table = TRUE;
        }
      }
    }
    jpeg_start_compress(&compressor, FALSE);
    std::array<std::uint8_t, jpeg_width * 3> row {};
    for (int i = 0; i < jpeg_width * 3; i += 3) {
      row[i] = 211;
      row[i + 1] = 60;
      row[i + 2] = 17;
    }
    while (compressor.next_scanline < compressor.image_height) {
      auto *line = row.data();
      jpeg_write_scanlines(&compressor, &line, 1);
    }
    jpeg_finish_compress(&compressor);
    const std::vector<std::uint8_t> bytes {out, out + size};
    jpeg_destroy_compress(&compressor);
    std::free(out);
    return bytes;
  }
}  // namespace

TEST(ConsoleVideoFormatsTest, PrefersExistingRawFormatsAndAdvertisesOnlyConvertibleFormats) {
  const auto formats = platf::console::preferred_video_formats();
  ASSERT_GE(formats.size(), 7U);
  EXPECT_EQ(formats[0], V4L2_PIX_FMT_NV12);
  EXPECT_EQ(formats[1], V4L2_PIX_FMT_YUYV);
  EXPECT_EQ(formats.back(), V4L2_PIX_FMT_MJPEG);
  for (const auto fourcc : formats) {
    EXPECT_TRUE(platf::console::supported_video_format(fourcc));
    EXPECT_EQ(std::ranges::count(formats, fourcc), 1);
  }
  EXPECT_FALSE(platf::console::supported_video_format(V4L2_PIX_FMT_H264));
  EXPECT_FALSE(platf::console::supported_video_format(V4L2_PIX_FMT_NV12M));
}

TEST(ConsoleVideoFormatsTest, UsesV4l2RgbMemoryOrderAndIgnoresAlpha) {
  constexpr std::uint8_t red = 210;
  constexpr std::uint8_t green = 67;
  constexpr std::uint8_t blue = 21;
  constexpr std::uint8_t alpha = 73;
  constexpr auto rgb = std::to_array({red, green, blue, alpha});
  constexpr auto bgr = std::to_array({blue, green, red, alpha});
  constexpr auto xrgb = std::to_array({alpha, red, green, blue});
  constexpr auto xbgr = std::to_array({alpha, blue, green, red});
  constexpr int width = 5;
  constexpr int height = 3;
  const auto check_format = [&](std::uint32_t fourcc, const std::array<std::uint8_t, 4> &order, int pixel_bytes) {
    SCOPED_TRACE(fourcc);
    const auto stride = width * pixel_bytes + 5;
    std::vector<std::uint8_t> bytes((height - 1) * stride + width * pixel_bytes, 0xFF);
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        std::copy_n(order.begin(), pixel_bytes, bytes.begin() + y * stride + x * pixel_bytes);
      }
    }
    const auto pixels = convert_frame(fourcc, width, height, stride, bytes, bytes.size(), width, height);
    ASSERT_TRUE(pixels);
    ASSERT_EQ(pixels->size(), width * height);
    for (const auto &pixel : *pixels) {
      EXPECT_EQ(pixel[0], blue);
      EXPECT_EQ(pixel[1], green);
      EXPECT_EQ(pixel[2], red);
    }
  };
  check_format(V4L2_PIX_FMT_RGB24, rgb, 3);
  check_format(V4L2_PIX_FMT_BGR24, bgr, 3);
  check_format(V4L2_PIX_FMT_XBGR32, bgr, 4);
  check_format(V4L2_PIX_FMT_ABGR32, bgr, 4);
  check_format(V4L2_PIX_FMT_BGR32, bgr, 4);
  check_format(V4L2_PIX_FMT_RGBX32, rgb, 4);
  check_format(V4L2_PIX_FMT_RGBA32, rgb, 4);
  check_format(V4L2_PIX_FMT_XRGB32, xrgb, 4);
  check_format(V4L2_PIX_FMT_ARGB32, xrgb, 4);
  check_format(V4L2_PIX_FMT_RGB32, xrgb, 4);
  check_format(V4L2_PIX_FMT_BGRX32, xbgr, 4);
  check_format(V4L2_PIX_FMT_BGRA32, xbgr, 4);
}

TEST(ConsoleVideoFormatsTest, ConvertsLimitedRangeRgbAndKeepsBlackBars) {
  const std::vector<std::uint8_t> bytes {235, 126, 16, 235, 126, 16};
  v4l2_pix_format format {};
  format.width = 2;
  format.height = 1;
  format.pixelformat = V4L2_PIX_FMT_RGB24;
  format.field = V4L2_FIELD_NONE;
  format.bytesperline = bytes.size();
  format.sizeimage = bytes.size();
  format.quantization = V4L2_QUANTIZATION_LIM_RANGE;
  const auto pixels = convert_frame(format, bytes, bytes.size(), 2, 3);
  ASSERT_TRUE(pixels);
  EXPECT_EQ(pixels->front(), bgr0_pixel_t {});
  EXPECT_EQ((*pixels)[2][0], 0);
  EXPECT_EQ((*pixels)[2][1], 128);
  EXPECT_EQ((*pixels)[2][2], 255);
  EXPECT_EQ(pixels->back(), bgr0_pixel_t {});
}

TEST(ConsoleVideoFormatsTest, DistinguishesYuvRangeAndEncodingOnPaddedUyvy) {
  constexpr int width = 8;
  constexpr int height = 2;
  constexpr int stride = width * 2 + 8;
  std::vector<std::uint8_t> bytes(stride + width * 2, 0xFF);
  for (int y = 0; y < height; ++y) {
    for (int i = 0; i < width * 2; i += 4) {
      bytes[y * stride + i] = 90;
      bytes[y * stride + i + 1] = 64;
      bytes[y * stride + i + 2] = 190;
      bytes[y * stride + i + 3] = 64;
    }
  }
  v4l2_pix_format format {};
  format.width = width;
  format.height = height;
  format.pixelformat = V4L2_PIX_FMT_UYVY;
  format.field = V4L2_FIELD_NONE;
  format.bytesperline = stride;
  format.sizeimage = bytes.size();
  format.ycbcr_enc = V4L2_YCBCR_ENC_601;
  format.quantization = V4L2_QUANTIZATION_LIM_RANGE;
  const auto bt601 = convert_frame(format, bytes, bytes.size(), width, height);
  ASSERT_TRUE(bt601);
  format.ycbcr_enc = V4L2_YCBCR_ENC_709;
  const auto bt709 = convert_frame(format, bytes, bytes.size(), width, height);
  ASSERT_TRUE(bt709);
  EXPECT_GT(bt709->back()[2], bt601->back()[2]);
  format.quantization = V4L2_QUANTIZATION_FULL_RANGE;
  const auto full_range_bt709 = convert_frame(format, bytes, bytes.size(), width, height);
  ASSERT_TRUE(full_range_bt709);
  EXPECT_GT(full_range_bt709->back()[1], bt709->back()[1]);
  format.ycbcr_enc = V4L2_YCBCR_ENC_BT2020_CONST_LUM;
  EXPECT_FALSE(convert_frame(format, bytes, bytes.size(), width, height));
}

TEST(ConsoleVideoFormatsTest, UsesHalfStrideCbAndCrWithPaddedI420) {
  constexpr int width = 8;
  constexpr int height = 4;
  constexpr int stride = 12;
  constexpr int chroma_stride = stride / 2;
  constexpr int cb_offset = stride * height;
  constexpr int cr_offset = cb_offset + chroma_stride * (height / 2);
  std::vector<std::uint8_t> bytes(cr_offset + chroma_stride + width / 2, 0xFF);
  for (int row = 0; row < height; ++row) {
    std::fill_n(bytes.begin() + stride * row, width, 130);
  }
  for (int row = 0; row < height / 2; ++row) {
    std::fill_n(bytes.begin() + cb_offset + chroma_stride * row, width / 2, 90);
    std::fill_n(bytes.begin() + cr_offset + chroma_stride * row, width / 2, 240);
  }
  const auto pixels = convert_frame(V4L2_PIX_FMT_YUV420, width, height, stride, bytes, bytes.size(), width, height);
  ASSERT_TRUE(pixels);
  EXPECT_GT(pixels->back()[2], 230);
  EXPECT_LT(pixels->back()[0], 90);
  const auto i420 = convert_frame(v4l2_fourcc('I', '4', '2', '0'), width, height, stride, bytes, bytes.size(), width, height);
  ASSERT_TRUE(i420);
  EXPECT_EQ(*i420, *pixels);

  constexpr int canvas_width = width + 4;
  const auto letterboxed = convert_frame(V4L2_PIX_FMT_YUV420, width, height, stride, bytes, bytes.size(), canvas_width, height);
  ASSERT_TRUE(letterboxed);
  ASSERT_EQ(letterboxed->size(), canvas_width * height);
  for (int y = 0; y < height; ++y) {
    const auto row = letterboxed->begin() + y * canvas_width;
    EXPECT_EQ(row[0], bgr0_pixel_t {});
    EXPECT_EQ(row[1], bgr0_pixel_t {});
    EXPECT_GT(row[2][2], 230);
    EXPECT_GT(row[canvas_width - 3][2], 230);
    EXPECT_EQ(row[canvas_width - 2], bgr0_pixel_t {});
    EXPECT_EQ(row[canvas_width - 1], bgr0_pixel_t {});
  }

  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_YUV420, width, height, stride, bytes, bytes.size() - 1, width, height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_YUV420, width, height, stride - 1, bytes, bytes.size(), width, height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_YUV420, width - 1, height, stride, bytes, bytes.size(), width, height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_YUV420, width, height - 1, stride, bytes, bytes.size(), width, height));
}

TEST(ConsoleVideoFormatsTest, DecodesMjpegWithAndWithoutHuffmanTablesAndFitsTheCanvas) {
  for (const auto include_huffman_tables : {false, true}) {
    SCOPED_TRACE(include_huffman_tables);
    const auto bytes = make_jpeg(include_huffman_tables);
    const auto pixels = convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, bytes, bytes.size(), 32, 24);
    ASSERT_TRUE(pixels);
    EXPECT_EQ(pixels->size(), 32U * 24);
    EXPECT_EQ(pixels->front(), bgr0_pixel_t {});
    EXPECT_EQ(pixels->back(), bgr0_pixel_t {});
    const auto &pixel = (*pixels)[12 * 32 + 16];
    EXPECT_NEAR(pixel[0], 17, 3);
    EXPECT_NEAR(pixel[1], 60, 3);
    EXPECT_NEAR(pixel[2], 211, 3);
  }
}

TEST(ConsoleVideoFormatsTest, RejectsMalformedTruncatedOversizedAndMismatchedMjpeg) {
  const auto valid = make_jpeg(true);
  auto bytes = valid;
  bytes.resize(valid.size() + 128, 0x00);
  EXPECT_TRUE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, bytes, valid.size(), jpeg_width, jpeg_height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, bytes, valid.size() - 2, jpeg_width, jpeg_height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, bytes, 0, jpeg_width, jpeg_height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, bytes, bytes.size() + 1, jpeg_width, jpeg_height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width + 1, jpeg_height, 0, bytes, valid.size(), jpeg_width, jpeg_height));
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, 8192, 8192, 0, bytes, valid.size(), jpeg_width, jpeg_height));
  bytes.front() = 0;
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, bytes, valid.size(), jpeg_width, jpeg_height));
  const auto progressive = make_jpeg(true, true);
  EXPECT_FALSE(convert_frame(V4L2_PIX_FMT_MJPEG, jpeg_width, jpeg_height, 0, progressive, progressive.size(), jpeg_width, jpeg_height));
}

#endif  // SUNSHINE_ENABLE_CONSOLE
