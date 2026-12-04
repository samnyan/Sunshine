/**
 * @file tests/unit/platform/linux/test_console_remote_media.cpp
 * @brief Exercise the system decoders used for Remote Play video and audio.
 */
#ifdef SUNSHINE_ENABLE_CONSOLE

  #include "src/console/remote_media.h"

  #include <gtest/gtest.h>
  #include <opus/opus.h>
  #include <thread>

namespace {
  // One 64x48 red AVC picture or blue HEVC picture plus its parameter sets.
  // Generated with libx264 Baseline/libx265, keyint=1 and zerolatency, removing encoder SEI.
  // clang-format off
  constexpr std::uint8_t red_avc[] {
    0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x0a, 0xdc, 0x47, 0xb0, 0x11, 0, 0, 3, 0,
    1, 0, 0, 3, 0, 0x3c, 0x8f, 0x12, 0x27, 0x80, 0, 0, 0, 1, 0x68, 0xce, 0x0f, 0x2c, 0x80,
    0, 0, 1, 0x65, 0x88, 0x84, 4, 0xbc, 0x46, 0x28, 0, 0x0a, 0x8b, 0xc7, 0, 1,
    0x28, 0xd8, 0xe0, 0, 0x2f, 0xad, 0x27, 0x27, 0x27, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x80
  };
  constexpr std::uint8_t blue_hevc[] {
    0, 0, 0, 1, 0x40, 1, 0x0c, 1, 0xff, 0xff, 4, 8, 0, 0, 3, 0, 0x9f, 0xa8,
    0, 0, 3, 0, 0, 0x1e, 0xba, 2, 0x40, 0, 0, 0, 1, 0x42, 1, 1, 4, 8,
    0, 0, 3, 0, 0x9f, 0xa8, 0, 0, 3, 0, 0, 0x1e, 0xa0, 0x20, 0x83, 0x16, 0x5b, 0xab,
    0x93, 0x2b, 0xc0, 0x5a, 2, 0, 0, 3, 0, 2, 0, 0, 3, 0, 0x3c, 0x10, 0, 0, 0, 1,
    0x44, 1, 0xc1, 0x73, 0xc0, 0x89, 0, 0, 1, 0x28, 1, 0xaf, 0x78, 0xf7, 4, 3, 0xff, 0xec,
    2, 0x34, 0x1e, 0x93, 0x2c, 0x7e, 0xf5, 0xd4, 0x40, 0x83, 0xc0, 0, 0x78
  };
  // Two pictures from a single zerolatency Baseline GOP, removing encoder SEI.
  constexpr std::uint8_t avc_reference[] {
    0, 0, 0, 1, 0x09, 0x10, 0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x0a, 0xda, 0x11,
    0xec, 4, 0x40, 0, 0, 3, 0, 0x40, 0, 0, 0x0f, 0x23, 0xc4, 0x89, 0xa8, 0,
    0, 0, 1, 0x68, 0xce, 0x0f, 0xc8, 0, 0, 1, 0x65, 0x88, 0x84, 0x3a, 0x11, 0x8a,
    0, 2, 0x18, 0xf1, 0xc0, 0, 0x40, 0xf6, 0x38, 0, 8, 0x79, 0x49, 0xc9, 0xc9, 0xd7,
    0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xe0
  };
  constexpr std::uint8_t avc_delta[] {0, 0, 0, 1, 0x09, 0x30, 0, 0, 1, 0x41, 0x9a, 0x20, 0x3e, 0x86, 0xc0};
  // clang-format on

  /** @brief Wait for a decoded test picture without assuming an exact thread schedule. */
  platf::console::video_frame_t wait_for_picture(std::string_view host, std::uint64_t generation, int width = 64, int height = 48, const platf::console::nv12_frame_t *previous = nullptr) {
    using namespace std::chrono_literals;
    const auto timeout = std::chrono::steady_clock::now() + 1s;
    do {
      if (auto frame = console::read_remote_video(host, generation, width, height); frame && (!previous || frame.nv12.get() != previous)) {
        return frame;
      }
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < timeout);
    return {};
  }

  /** @brief Reset the shared media route after a decoder queue test. */
  class ConsoleRemoteRoute: public testing::Test {
  protected:
    std::shared_ptr<console::remote_media_session_t> session = std::make_shared<console::remote_media_session_t>("fixture-ps5", console::remote_codec_e::h264);

    void TearDown() override {
      console::deactivate_remote_media(session);
      console::set_remote_media_downstream(false);
      console::set_remote_media_route({}, 0, false, false);
    }
  };
}  // namespace

TEST(ConsoleRemoteMedia, DecodesH264WithSeparateParameterSetsAndFitsPicture) {
  console::remote_video_decoder_t decoder {console::remote_codec_e::h264};
  const std::span packet {red_avc};
  const auto setup = decoder.decode(packet.first(35), 1, 96, 48);
  EXPECT_FALSE(setup.failed);
  EXPECT_FALSE(setup.canvas);

  const auto frame = decoder.decode(packet.subspan(35), 20, 96, 48);
  ASSERT_FALSE(frame.failed);
  ASSERT_TRUE(frame.canvas.pixels);
  EXPECT_EQ(frame.timestamp_us, 20);
  EXPECT_EQ(frame.canvas.pixels->size(), 96u * 48u);
  const auto center = (*frame.canvas.pixels)[24 * 96 + 48];
  EXPECT_LT(center[0], 30);
  EXPECT_LT(center[1], 35);
  EXPECT_GT(center[2], 220);
  EXPECT_EQ(((*frame.canvas.pixels)[24 * 96]), platf::console::bgr0_pixel_t {});
}

TEST(ConsoleRemoteMedia, DecodesHevcToNativeNv12AndKeepsTheScalingPath) {
  console::remote_video_decoder_t decoder {console::remote_codec_e::hevc};
  const auto frame = decoder.decode(blue_hevc, 42, 64, 48);
  ASSERT_FALSE(frame.failed);
  ASSERT_TRUE(frame.canvas.nv12);
  EXPECT_EQ(frame.timestamp_us, 42);
  const auto &native = *frame.canvas.nv12;
  EXPECT_EQ(native.width, 64);
  EXPECT_EQ(native.height, 48);
  EXPECT_EQ(native.stride, 64);
  EXPECT_EQ(native.colorspace.colorspace, video::colorspace_e::rec709);
  EXPECT_FALSE(native.colorspace.full_range);
  EXPECT_EQ(native.colorspace.bit_depth, 8u);
  EXPECT_NEAR(native.bytes[24 * 64 + 32], 41, 3);
  EXPECT_NEAR(native.bytes[64 * 48 + 12 * 64 + 32], 240, 3);
  EXPECT_NEAR(native.bytes[64 * 48 + 12 * 64 + 33], 110, 3);

  const auto scaled = decoder.decode(blue_hevc, 43, 96, 48);
  ASSERT_TRUE(scaled.canvas.pixels);
  const auto center = (*scaled.canvas.pixels)[24 * 96 + 48];
  EXPECT_GT(center[0], 200);
  EXPECT_LT(center[1], 35);
  EXPECT_LT(center[2], 40);

  const auto skipped = decoder.decode(blue_hevc, 44, 64, 48, false);
  EXPECT_FALSE(skipped.failed);
  EXPECT_TRUE(skipped.decoded);
  EXPECT_FALSE(skipped.canvas);
  EXPECT_TRUE(decoder.decode({}, 60, 64, 48).failed);
  EXPECT_TRUE(decoder.decode(blue_hevc, 60, 0, 48).failed);
}

TEST(ConsoleRemoteMedia, CanSkipCanvasRenderingAndDecodeTheNextPicture) {
  console::remote_video_decoder_t decoder {console::remote_codec_e::h264};
  const auto skipped = decoder.decode(avc_reference, 10, 64, 48, false);
  EXPECT_FALSE(skipped.failed);
  EXPECT_TRUE(skipped.decoded);
  EXPECT_FALSE(skipped.canvas);

  const auto frame = decoder.decode(avc_delta, 20, 64, 48);
  ASSERT_FALSE(frame.failed);
  ASSERT_TRUE(frame.canvas.nv12);
  EXPECT_EQ(frame.timestamp_us, 20);
  const auto &native = *frame.canvas.nv12;
  EXPECT_NEAR(native.bytes[24 * 64 + 32], 81, 3);
  EXPECT_NEAR(native.bytes[64 * 48 + 12 * 64 + 32], 90, 3);
  EXPECT_NEAR(native.bytes[64 * 48 + 12 * 64 + 33], 240, 3);
}

TEST(ConsoleRemoteMedia, DecodesRealOpusIntoFortyEightKilohertzStereo) {
  constexpr int sample_rate = 24000;
  constexpr int frames = 480;
  std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder {opus_encoder_create(sample_rate, 1, OPUS_APPLICATION_AUDIO, nullptr), opus_encoder_destroy};
  ASSERT_TRUE(encoder);

  std::array<float, frames> source {};
  for (std::size_t frame = 0; frame < source.size(); ++frame) {
    source[frame] = frame % 40 < 20 ? 0.45f : -0.45f;
  }
  std::array<std::uint8_t, 4096> packet {};
  const auto count = opus_encode_float(encoder.get(), source.data(), frames, packet.data(), packet.size());
  ASSERT_GT(count, 0);

  console::remote_audio_decoder_t decoder;
  std::vector<float> stereo;
  EXPECT_FALSE(decoder.configure(sample_rate, 6));
  EXPECT_EQ(decoder.decode(packet, stereo), 0u);
  ASSERT_TRUE(decoder.configure(sample_rate, 1));
  EXPECT_EQ(decoder.decode(std::span {packet}.first(count), stereo), 2u * frames);
  ASSERT_EQ(stereo.size(), 4u * frames);
  bool audible = false;
  for (std::size_t frame = 0; frame < stereo.size(); frame += 2) {
    EXPECT_FLOAT_EQ(stereo[frame], stereo[frame + 1]);
    audible |= std::abs(stereo[frame]) > 0.25f;
  }
  EXPECT_TRUE(audible);
  EXPECT_EQ(decoder.decode({}, stereo), 0u);
  EXPECT_TRUE(stereo.empty());
}

TEST_F(ConsoleRemoteRoute, FlushesStalePicturesAndAdoptsTheNegotiatedCodecOnRecovery) {
  using console::remote_codec_e;
  console::activate_remote_media(session);
  console::set_remote_media_route("fixture-ps5", 9, true, false);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 9, 64, 48));
  console::set_remote_media_downstream(true);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 9, 64, 48));
  EXPECT_TRUE(session->take_idr_request());
  EXPECT_FALSE(session->take_idr_request());

  session->push_video(red_avc, remote_codec_e::h264);
  const auto red = wait_for_picture("fixture-ps5", 9);
  ASSERT_TRUE(red);
  const auto status = console::remote_media_status("fixture-ps5", 9);
  EXPECT_EQ(status.at("width"), 64);
  EXPECT_EQ(status.at("height"), 48);
  EXPECT_EQ(status.at("codec"), "H.264");
  EXPECT_EQ(status.at("format"), "YUV420P");
  EXPECT_TRUE(console::remote_media_status("fixture-ps5", 8).empty());
  ASSERT_TRUE(red.nv12);
  EXPECT_NEAR(red.nv12->bytes[24 * 64 + 32], 81, 3);
  EXPECT_FALSE(console::read_remote_video("other-ps5", 9, 64, 48));

  console::set_remote_media_route("fixture-ps5", 10, true, false);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 9, 64, 48));
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 10, 64, 48));
  session->push_video(blue_hevc, remote_codec_e::hevc);
  const auto blue = wait_for_picture("fixture-ps5", 10);
  ASSERT_TRUE(blue.nv12);
  EXPECT_NEAR(blue.nv12->bytes[24 * 64 + 32], 41, 3);

  session->set_restricted(true);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 10, 64, 48));
  session->set_restricted(false);
  session->push_video(blue_hevc, remote_codec_e::hevc);
  ASSERT_TRUE(wait_for_picture("fixture-ps5", 10));
  console::set_remote_media_downstream(false);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 10, 64, 48));
}

TEST_F(ConsoleRemoteRoute, ShowsLastGoodPictureWhileRecoveringFromDecoderFailure) {
  using namespace std::chrono_literals;
  using console::remote_codec_e;
  console::activate_remote_media(session);
  console::set_remote_media_downstream(true);
  console::set_remote_media_route("fixture-ps5", 1, true, false);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 1, 64, 48));

  session->push_video(avc_reference, remote_codec_e::h264);
  const auto first = wait_for_picture("fixture-ps5", 1);
  ASSERT_TRUE(first.nv12);
  const std::uint8_t broken_avc[] {0, 0, 0, 1, 0x41, 0xff};
  console::remote_video_decoder_t decoder {remote_codec_e::h264};
  ASSERT_TRUE(decoder.decode(broken_avc, 0, 64, 48).failed);
  session->push_video(broken_avc, remote_codec_e::h264);
  const auto timeout = std::chrono::steady_clock::now() + 500ms;
  while (!session->take_idr_request()) {
    ASSERT_LT(std::chrono::steady_clock::now(), timeout);
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_EQ(console::read_remote_video("fixture-ps5", 1, 64, 48).nv12, first.nv12);

  session->push_video(avc_reference, remote_codec_e::h264);
  ASSERT_TRUE(wait_for_picture("fixture-ps5", 1, 64, 48, first.nv12.get()).nv12);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 1, 96, 48));
  session->push_video(avc_reference, remote_codec_e::h264);
  ASSERT_TRUE(wait_for_picture("fixture-ps5", 1, 96, 48).pixels);
  console::deactivate_remote_media(session);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 1, 96, 48));
}

TEST_F(ConsoleRemoteRoute, RequestsRecoveryBeforeAnExtendedStallHidesThePicture) {
  using namespace std::chrono_literals;
  console::activate_remote_media(session);
  console::set_remote_media_downstream(true);
  console::set_remote_media_route("fixture-ps5", 1, true, false);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 1, 64, 48));

  session->push_video(red_avc, console::remote_codec_e::h264);
  const auto first = wait_for_picture("fixture-ps5", 1);
  ASSERT_TRUE(first.nv12);
  std::this_thread::sleep_for(1100ms);
  EXPECT_TRUE(session->take_idr_request());
  EXPECT_EQ(console::read_remote_video("fixture-ps5", 1, 64, 48).nv12, first.nv12);
  EXPECT_TRUE(console::remote_media_status("fixture-ps5", 1).empty());

  std::this_thread::sleep_for(2s);
  EXPECT_FALSE(console::read_remote_video("fixture-ps5", 1, 64, 48));
  EXPECT_TRUE(session->take_idr_request());
}

#endif
