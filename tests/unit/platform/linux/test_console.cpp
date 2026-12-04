/**
 * @file tests/unit/platform/linux/test_console.cpp
 * @brief Test the Canvas source, Dashboard navigation, and software encoding.
 */

#ifdef SUNSHINE_ENABLE_CONSOLE

  // standard includes
  #include <algorithm>
  #include <array>
  #include <chrono>
  #include <cstdint>
  #include <cstdlib>
  #include <fstream>
  #include <functional>
  #include <limits>
  #include <memory>
  #include <span>
  #include <string>
  #include <thread>
  #include <vector>

  // platform includes
  #include <linux/videodev2.h>

  // lib includes
  #include <gtest/gtest.h>
  #include <nlohmann/json.hpp>

extern "C" {
  #include <libavutil/hwcontext.h>
}

  // local includes
  #include "src/config.h"
  #include "src/console/profiles.h"
  #include "src/globals.h"
  #include "src/platform/linux/console.h"
  #include "src/platform/linux/console_media.h"
  #include "src/platform/linux/console_v4l2.h"
  #include "src/video.h"

using namespace std::chrono_literals;

namespace {
  using platf::console::dashboard_action;
  using platf::console::dashboard_action_e;
  using platf::console::media_selection;
  using platf::console::set_media_selection;
  using platf::console::video_capture_t;
  using platf::console::video_frame_t;
  using platf::console::video_pixels_t;
  using platf::console::video_read_e;
  using platf::mem_type_e;

  /**
   * @brief Supply scripted reads to the real video feed and Canvas loop.
   */
  class fake_video_capture_t final: public video_capture_t {
  public:
    /**
     * @brief Set a nonblocking read callback for a capture device.
     *
     * @param read Called once per frame interval.
     */
    explicit fake_video_capture_t(std::function<video_frame_t()> read):
        read_ {std::move(read)} {
    }

    /**
     * @brief Return the next result provided by the test.
     *
     * @return Scripted read result.
     */
    video_frame_t read() override {
      return read_();
    }

  private:
    std::function<video_frame_t()> read_;  ///< Current device behavior provided by the test.
  };

  /**
   * @brief Exercise the Console source through the existing platform entry points.
   */
  class ConsoleCanvasTest: public testing::Test {
  protected:
    /**
     * @brief Select Console capture and set the Dashboard to its main screen.
     */
    void SetUp() override {
      config::video.capture = "console";
      set_media_selection({}, {});
      dashboard_action(dashboard_action_e::back);
      dashboard_action(dashboard_action_e::up);
    }

    /**
     * @brief Restore global configuration and Dashboard focus after the test.
     */
    void TearDown() override {
      config::video = original_video_;
      set_media_selection(original_selection_->video, original_selection_->audio);
      dashboard_action(dashboard_action_e::back);
      dashboard_action(dashboard_action_e::up);
    }

    const video::config_t stream_config_ {
      .width = 640,
      .height = 360,
      .framerate = 60,
      .framerateX100 = 5994,
      .bitrate = 3000,
      .slicesPerFrame = 1,
      .numRefFrames = 1,
    };  ///< H.264 SDR stream requested by the test client.

  private:
    const config::video_t original_video_ = config::video;  ///< Saved configuration before switching to Console mode.
    const decltype(media_selection()) original_selection_ = media_selection();  ///< Device selections before the test.
  };
}  // namespace

TEST_F(ConsoleCanvasTest, InitializesPlatformAndEnumeratesCanvas) {
  const auto platform = platf::init();
  ASSERT_TRUE(platform);
  EXPECT_EQ(platf::display_names(mem_type_e::system), std::vector<std::string> {platf::console::display_name});
  EXPECT_TRUE(platf::display_names(mem_type_e::unknown).empty());
  EXPECT_FALSE(platf::display(mem_type_e::unknown, platf::console::display_name, stream_config_));

  auto invalid_framerate = stream_config_;
  invalid_framerate.framerate = 0;
  EXPECT_FALSE(platf::display(mem_type_e::system, {}, invalid_framerate));
  invalid_framerate.framerate = 1'500'000'000;
  invalid_framerate.framerateX100 = 0;
  EXPECT_FALSE(platf::display(mem_type_e::system, {}, invalid_framerate));

  config::video.adapter_name.clear();
  const auto detected = platf::console::find_render_node("/dev/dri", "/sys/class/drm");
  EXPECT_EQ(platf::resolve_render_device(), detected.empty() ? "/dev/dri/renderD128" : detected.string());
  config::video.adapter_name = "/dev/dri/renderD129";
  EXPECT_EQ(platf::resolve_render_device(), config::video.adapter_name);
}

TEST_F(ConsoleCanvasTest, FindsHeadlessRenderNodesWithoutAttachedDisplays) {
  namespace fs = std::filesystem;
  auto directory = (fs::temp_directory_path() / "sunshine-render-XXXXXX").string();
  ASSERT_NE(mkdtemp(directory.data()), nullptr);
  const auto cleanup = util::fail_guard([&directory]() {
    fs::remove_all(directory);
  });
  const auto devices = fs::path(directory) / "dri";
  const auto sysfs = fs::path(directory) / "sys";
  const auto detect = [&]() {
    return platf::console::find_render_node(devices, sysfs);
  };

  EXPECT_TRUE(detect().empty());
  fs::create_directory(devices);
  fs::create_symlink("/dev/null", devices / "card0");
  fs::create_symlink("/dev/null", devices / "renderD128junk");
  std::ofstream(devices / "renderD127") << "not a device";
  EXPECT_TRUE(detect().empty());

  for (const auto *name : {"renderD131", "renderD130", "renderD129"}) {
    fs::create_symlink("/dev/null", devices / name);
  }
  EXPECT_EQ(detect(), devices / "renderD129");
  for (const auto *name : {"renderD131", "renderD130"}) {
    fs::create_directories(sysfs / name / "device");
    std::ofstream(sysfs / name / "device/vendor") << "0x8086\n";
  }
  EXPECT_EQ(detect(), devices / "renderD130");
  fs::remove(devices / "renderD130");
  EXPECT_EQ(detect(), devices / "renderD131");
}

TEST_F(ConsoleCanvasTest, ExposesSystemMemoryDeviceForCompilableEncoders) {
  const std::vector<mem_type_e> types {
    mem_type_e::system,
    mem_type_e::cuda,
  #ifdef SUNSHINE_BUILD_VAAPI
    mem_type_e::vaapi,
  #endif
  };
  for (const auto type : types) {
    EXPECT_EQ(platf::display_names(type), std::vector<std::string> {platf::console::display_name});
    const auto display = platf::display(type, "configured-desktop-output", stream_config_);
    ASSERT_TRUE(display);
    auto device = display->make_avcodec_encode_device(platf::pix_fmt_e::nv12);
    ASSERT_TRUE(device);
    EXPECT_EQ(device->data, nullptr);
  }

  const auto display = platf::display(mem_type_e::system, {}, stream_config_);
  ASSERT_TRUE(display);
  EXPECT_FALSE(display->is_hdr());
  EXPECT_TRUE(display->is_codec_supported("libx264", stream_config_));
  auto hdr_config = stream_config_;
  hdr_config.dynamicRange = 1;
  EXPECT_FALSE(display->is_codec_supported("libx264", hdr_config));
}

TEST_F(ConsoleCanvasTest, EnforcesCanvasMemoryAndDimensionLimits) {
  auto large = stream_config_;
  large.width = 4096;
  large.height = 2048;
  const auto display = platf::display(mem_type_e::system, {}, large);
  ASSERT_TRUE(display);
  EXPECT_EQ(display->width, large.width);
  EXPECT_EQ(display->height, large.height);

  ++large.height;
  EXPECT_FALSE(platf::display(mem_type_e::system, {}, large));
  large.width = std::numeric_limits<int>::max();
  large.height = 1;
  EXPECT_FALSE(platf::display(mem_type_e::system, {}, large));
  large.width = 0;
  EXPECT_FALSE(platf::display(mem_type_e::system, {}, large));
}

/** @brief Forward exact NV12 samples to software encoders and restore BGR0 for the Dashboard. */
TEST_F(ConsoleCanvasTest, ForwardsNv12OnlyToCompatibleEncoderAndShowsDashboard) {
  set_media_selection("/dev/test-native-nv12", {});
  auto config = stream_config_;
  config.encoderCscMode = 2;
  auto native = std::make_shared<platf::console::nv12_frame_t>();
  native->width = native->stride = config.width;
  native->height = config.height;
  native->colorspace = {video::colorspace_e::rec709, false, 8};
  const auto luma_size = static_cast<std::size_t>(native->width) * native->height;
  native->bytes.resize(luma_size + luma_size / 2 + 64, 128);
  std::fill_n(native->bytes.begin(), luma_size, 16);
  native->bytes[luma_size] = 44;
  native->bytes[luma_size + 1] = 166;
  const auto display = platf::console::testing::make_display_with_video(config, [&](const auto &, int, int, int, const auto &) {
    return platf::console::video_open_result_t {std::make_unique<fake_video_capture_t>([&] {
      return video_frame_t {.status = video_read_e::frame, .nv12 = native};
    })};
  });
  ASSERT_TRUE(display);
  std::vector<std::shared_ptr<platf::img_t>> frames;
  EXPECT_EQ(display->capture([&](auto &&image, bool captured) {
    EXPECT_TRUE(captured);
    frames.push_back(std::move(image));
    if (frames.size() == 1) {
      platf::console::open_dashboard();
    }
    return frames.size() == 1;
  },
                             [&](auto &image) {
                               image = display->alloc_img();
                               return true;
                             },
                             nullptr),
            platf::capture_e::ok);
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(platf::console::native_nv12(*frames[0]), native.get());
  EXPECT_EQ(frames[0]->pixel_pitch, 1);
  EXPECT_EQ(platf::console::native_nv12(*frames[1]), nullptr);
  EXPECT_EQ(frames[1]->pixel_pitch, 4);

  for (const auto format : {AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P}) {
    video::avcodec_software_encode_device_t encoder;
    video::avcodec_frame_t out {av_frame_alloc()};
    ASSERT_TRUE(out);
    out->format = format;
    out->width = config.width;
    out->height = config.height;
    ASSERT_EQ(encoder.init(config.width, config.height, out.get(), format, false), 0);
    auto *surface = out.get();
    ASSERT_EQ(encoder.set_frame(out.release(), nullptr), 0);
    encoder.colorspace = native->colorspace;
    encoder.apply_colorspace();
    ASSERT_EQ(encoder.convert(*frames[0]), 0);
    EXPECT_EQ(surface->data[0][0], 16);
    EXPECT_EQ(surface->data[1][0], 44);
    EXPECT_EQ(format == AV_PIX_FMT_NV12 ? surface->data[1][1] : surface->data[2][0], 166);

    encoder.colorspace = {video::colorspace_e::rec601, true, 8};
    encoder.apply_colorspace();
    ASSERT_EQ(encoder.convert(*frames[0]), 0);
    EXPECT_LT(surface->data[0][4 * surface->linesize[0] + 4], 16);
  }

  ASSERT_EQ(display->dummy_img(frames[0].get()), 0);
  EXPECT_EQ(platf::console::native_nv12(*frames[0]), nullptr);
  EXPECT_EQ(frames[0]->row_pitch, config.width * 4);
}

/** @brief Use the normal Canvas converter to upload an OBS sample to CUDA and encode it with NVENC. */
TEST_F(ConsoleCanvasTest, UsesCudaNativeNv12WhenRequested) {
  const auto *source_file = std::getenv("SUNSHINE_TEST_CUDA_NV12_FILE");
  if (!source_file) {
    GTEST_SKIP() << "Set SUNSHINE_TEST_CUDA_NV12_FILE to a raw 1920x1080 limited-range Rec.709 NV12 frame";
  }
  auto config = stream_config_;
  config.width = 1920;
  config.height = 1080;
  config.encoderCscMode = 2;
  auto native = std::make_shared<platf::console::nv12_frame_t>();
  native->width = native->stride = config.width;
  native->height = config.height;
  native->colorspace = {video::colorspace_e::rec709, false, 8};
  const auto luma_size = static_cast<std::size_t>(native->width) * native->height;
  const auto payload_size = luma_size + luma_size / 2;
  native->bytes.resize(payload_size + 64);
  std::ifstream input {source_file, std::ios::binary};
  ASSERT_TRUE(input.read(reinterpret_cast<char *>(native->bytes.data()), payload_size));
  ASSERT_EQ(input.peek(), std::char_traits<char>::eof());

  set_media_selection("/dev/test-native-cuda", {});
  const auto display = platf::console::testing::make_display_with_video(config, [&](const auto &, int, int, int, const auto &) {
    return platf::console::video_open_result_t {std::make_unique<fake_video_capture_t>([&] {
      return video_frame_t {.status = video_read_e::frame, .nv12 = native};
    })};
  });
  ASSERT_TRUE(display);
  std::shared_ptr<platf::img_t> image;
  const auto capture_result = display->capture(
    [&](auto &&frame, bool captured) {
      EXPECT_TRUE(captured);
      image = std::move(frame);
      return false;
    },
    [&](auto &frame) {
      frame = display->alloc_img();
      return true;
    },
    nullptr
  );
  ASSERT_EQ(capture_result, platf::capture_e::ok);
  ASSERT_TRUE(image);
  ASSERT_EQ(platf::console::native_nv12(*image), native.get());

  AVBufferRef *cuda_device {};
  ASSERT_EQ(av_hwdevice_ctx_create(&cuda_device, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0), 0);
  video::avcodec_buffer_t device {cuda_device};
  video::avcodec_buffer_t surfaces {av_hwframe_ctx_alloc(device.get())};
  ASSERT_TRUE(surfaces);
  auto *hardware = reinterpret_cast<AVHWFramesContext *>(surfaces->data);
  hardware->format = AV_PIX_FMT_CUDA;
  hardware->sw_format = AV_PIX_FMT_NV12;
  hardware->width = config.width;
  hardware->height = config.height;
  ASSERT_EQ(av_hwframe_ctx_init(surfaces.get()), 0);

  video::avcodec_software_encode_device_t converter;
  video::avcodec_frame_t destination {av_frame_alloc()};
  ASSERT_TRUE(destination);
  destination->format = AV_PIX_FMT_CUDA;
  destination->width = config.width;
  destination->height = config.height;
  ASSERT_EQ(converter.init(config.width, config.height, destination.get(), AV_PIX_FMT_NV12, true), 0);
  auto *surface = destination.get();
  ASSERT_EQ(converter.set_frame(destination.release(), surfaces.get()), 0);
  converter.colorspace = native->colorspace;
  converter.apply_colorspace();
  ASSERT_EQ(converter.convert(*image), 0);

  video::avcodec_frame_t readback {av_frame_alloc()};
  ASSERT_TRUE(readback);
  ASSERT_EQ(av_hwframe_transfer_data(readback.get(), surface, 0), 0);
  ASSERT_EQ(readback->format, AV_PIX_FMT_NV12);
  for (int plane = 0; plane < 2; ++plane) {
    const auto *original = native->bytes.data() + (plane ? luma_size : 0);
    for (int row = 0; row < config.height >> plane; ++row) {
      const auto *downloaded = readback->data[plane] + static_cast<std::ptrdiff_t>(row) * readback->linesize[plane];
      ASSERT_TRUE(std::equal(downloaded, downloaded + config.width, original + static_cast<std::ptrdiff_t>(row) * native->stride)) << "plane " << plane << " row " << row;
    }
  }

  const auto *codec = avcodec_find_encoder_by_name("h264_nvenc");
  ASSERT_NE(codec, nullptr);
  video::avcodec_ctx_t encoder {avcodec_alloc_context3(codec)};
  ASSERT_TRUE(encoder);
  encoder->width = config.width;
  encoder->height = config.height;
  encoder->time_base = {1, 60};
  encoder->framerate = {60, 1};
  encoder->pix_fmt = AV_PIX_FMT_CUDA;
  encoder->hw_frames_ctx = av_buffer_ref(surfaces.get());
  ASSERT_NE(encoder->hw_frames_ctx, nullptr);
  encoder->gop_size = 60;
  encoder->max_b_frames = 0;
  encoder->bit_rate = 15'000'000;
  encoder->color_primaries = AVCOL_PRI_BT709;
  encoder->color_trc = AVCOL_TRC_BT709;
  encoder->colorspace = AVCOL_SPC_BT709;
  encoder->color_range = AVCOL_RANGE_MPEG;
  ASSERT_EQ(avcodec_open2(encoder.get(), codec, nullptr), 0);
  surface->pts = 0;
  ASSERT_EQ(avcodec_send_frame(encoder.get(), surface), 0);
  ASSERT_EQ(avcodec_send_frame(encoder.get(), nullptr), 0);
  const auto free_packet = [](AVPacket *packet) {
    av_packet_free(&packet);
  };
  std::unique_ptr<AVPacket, decltype(free_packet)> packet {av_packet_alloc(), free_packet};
  ASSERT_TRUE(packet);
  ASSERT_EQ(avcodec_receive_packet(encoder.get(), packet.get()), 0);
  EXPECT_GT(packet->size, 0);
  EXPECT_TRUE(packet->flags & AV_PKT_FLAG_KEY);
  if (const auto *path = std::getenv("SUNSHINE_TEST_CUDA_NV12_BITSTREAM")) {
    std::ofstream bitstream {path, std::ios::binary};
    ASSERT_TRUE(bitstream.write(reinterpret_cast<const char *>(packet->data), packet->size));
  }
}

TEST_F(ConsoleCanvasTest, FitsDashboardIntoNegotiatedFourByThreeCanvas) {
  auto small = stream_config_;
  small.width = 320;
  small.height = 240;
  const auto display = platf::display(mem_type_e::system, {}, small);
  ASSERT_TRUE(display);
  const auto frame = display->alloc_img();
  ASSERT_EQ(display->dummy_img(frame.get()), 0);
  ASSERT_NE(frame->data, nullptr);
  EXPECT_EQ(frame->width, 320);
  EXPECT_EQ(frame->height, 240);
  EXPECT_EQ(frame->row_pitch, 320 * 4);

  EXPECT_EQ(frame->data[29 * frame->row_pitch], 0);
  EXPECT_GT(frame->data[30 * frame->row_pitch], 0);
  EXPECT_GT(frame->data[209 * frame->row_pitch], 0);
  EXPECT_EQ(frame->data[210 * frame->row_pitch], 0);
}

TEST_F(ConsoleCanvasTest, RendersNavigationInProbeFrames) {
  const auto display = platf::display(mem_type_e::system, {}, stream_config_);
  ASSERT_TRUE(display);
  EXPECT_EQ(display->dummy_img(nullptr), -1);
  auto image = display->alloc_img();
  ASSERT_TRUE(image);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  ASSERT_NE(image->data, nullptr);
  EXPECT_EQ(image->width, display->width);
  EXPECT_EQ(image->height, display->height);
  EXPECT_EQ(image->pixel_pitch, 4);
  EXPECT_EQ(image->row_pitch, image->width * image->pixel_pitch);
  const auto frame_bytes = image->row_pitch * image->height;
  const std::vector<std::uint8_t> display_selected {image->data, image->data + frame_bytes};

  dashboard_action(dashboard_action_e::down);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  const std::vector<std::uint8_t> controls_selected {image->data, image->data + frame_bytes};
  EXPECT_NE(controls_selected, display_selected);

  dashboard_action(dashboard_action_e::confirm);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  const std::vector<std::uint8_t> controls_detail {image->data, image->data + frame_bytes};
  EXPECT_NE(controls_detail, controls_selected);

  dashboard_action(dashboard_action_e::left);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  EXPECT_TRUE(std::ranges::equal(controls_detail, std::span {image->data, image->data + frame_bytes}));
  dashboard_action(dashboard_action_e::back);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  EXPECT_TRUE(std::ranges::equal(controls_selected, std::span {image->data, image->data + frame_bytes}));

  dashboard_action(dashboard_action_e::left);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  EXPECT_TRUE(std::ranges::equal(display_selected, std::span {image->data, image->data + frame_bytes}));
  dashboard_action(dashboard_action_e::confirm);
  ASSERT_EQ(display->dummy_img(image.get()), 0);
  EXPECT_FALSE(std::ranges::equal(display_selected, std::span {image->data, image->data + frame_bytes}));
}

TEST_F(ConsoleCanvasTest, CapturesPacedFramesAndSharesUnchangedPixels) {
  const auto display = platf::display(mem_type_e::system, {}, stream_config_);
  ASSERT_TRUE(display);
  std::vector<std::shared_ptr<platf::img_t>> frames;
  auto push = [&](std::shared_ptr<platf::img_t> &&image, bool captured) {
    EXPECT_TRUE(captured);
    frames.push_back(std::move(image));
    if (frames.size() == 2) {
      dashboard_action(dashboard_action_e::right);
    }
    return frames.size() < 3;
  };
  auto pull = [&](std::shared_ptr<platf::img_t> &image) {
    image = display->alloc_img();
    return true;
  };

  EXPECT_EQ(display->capture(push, pull, nullptr), platf::capture_e::ok);
  ASSERT_EQ(frames.size(), 3);
  for (const auto &frame : frames) {
    ASSERT_TRUE(frame->frame_timestamp);
    ASSERT_NE(frame->data, nullptr);
  }
  EXPECT_LT(*frames[0]->frame_timestamp, *frames[1]->frame_timestamp);
  EXPECT_LT(*frames[1]->frame_timestamp, *frames[2]->frame_timestamp);
  EXPECT_EQ(frames[0]->data, frames[1]->data);
  EXPECT_NE(frames[1]->data, frames[2]->data);
}

/** @brief Surface a PS5 failure on its own row and show its detail only while that row has focus. */
TEST(ConsoleDashboardTest, AssociatesHostFailuresWithTheirOwnProfile) {
  using console::host_session_state_e;
  using platf::console::testing::dashboard_observation_t;
  using platf::console::testing::render_dashboard_sequence;
  console::profile_menu_t menu;
  menu.rows = {{.id = "a", .name = "PlayStation A", .host_id = "ps5-a"}, {.id = "b", .name = "PlayStation B", .host_id = "ps5-b"}};
  const dashboard_observation_t connected {.host = {.state = host_session_state_e::connected, .host_id = "ps5-a"}};
  const dashboard_observation_t failed {.host = {.state = host_session_state_e::failed, .host_id = "ps5-a", .error = "REMOTE PLAY TIMED OUT"}};
  const dashboard_observation_t failed_without_detail {.host = {.state = host_session_state_e::failed, .host_id = "ps5-a"}};
  constexpr int width = 1280;
  const auto second_row = render_dashboard_sequence(menu, 1, std::array {connected, failed, failed_without_detail});
  ASSERT_EQ(second_row.size(), 3);
  EXPECT_FALSE(std::ranges::equal(std::span {*second_row[0]}.subspan(210 * width, 55 * width), std::span {*second_row[1]}.subspan(210 * width, 55 * width)));
  EXPECT_TRUE(std::ranges::equal(std::span {*second_row[0]}.subspan(275 * width, 55 * width), std::span {*second_row[1]}.subspan(275 * width, 55 * width)));
  EXPECT_EQ(*second_row[1], *second_row[2]);

  const auto first_row = render_dashboard_sequence(menu, 0, std::array {failed, failed_without_detail});
  ASSERT_EQ(first_row.size(), 2);
  EXPECT_FALSE(std::ranges::equal(std::span {*first_row[0]}.subspan(677 * width), std::span {*first_row[1]}.subspan(677 * width)));
}

/** @brief Redraw on a terminal host command result even when the profile menu and focus did not change. */
TEST(ConsoleDashboardTest, RedrawsWhenTheHostCommandFinishes) {
  using console::host_operation_state_e;
  using platf::console::testing::dashboard_observation_t;
  using platf::console::testing::render_dashboard_sequence;
  console::profile_menu_t menu;
  menu.rows = {{.id = "a", .name = "PlayStation A", .host_id = "ps5-a"}};
  menu.dashboard_operation = 19;
  menu.status = "DISCONNECT PS5";
  const dashboard_observation_t running {.command = console::host_operation_status_t {.id = 19, .state = host_operation_state_e::running}};
  const dashboard_observation_t complete {.command = console::host_operation_status_t {.id = 19, .state = host_operation_state_e::succeeded}};
  const dashboard_observation_t failed {.command = console::host_operation_status_t {.id = 19, .state = host_operation_state_e::failed, .error = "HOST TIMEOUT"}};
  const dashboard_observation_t stale {.command = console::host_operation_status_t {.id = 18, .state = host_operation_state_e::failed, .error = "HOST TIMEOUT"}};
  const auto frames = render_dashboard_sequence(menu, 0, std::array {running, running, complete, complete, failed, stale, dashboard_observation_t {}});
  ASSERT_EQ(frames.size(), 7);
  EXPECT_EQ(frames[0], frames[1]);
  EXPECT_NE(frames[1], frames[2]);
  EXPECT_EQ(frames[2], frames[3]);
  EXPECT_NE(frames[3], frames[4]);
  EXPECT_EQ(frames[5], frames[6]);
  constexpr int width = 1280;
  EXPECT_FALSE(std::ranges::equal(std::span {*frames[1]}.subspan(617 * width, 21 * width), std::span {*frames[2]}.subspan(617 * width, 21 * width)));
  EXPECT_FALSE(std::ranges::equal(std::span {*frames[3]}.subspan(617 * width, 21 * width), std::span {*frames[4]}.subspan(617 * width, 21 * width)));
}

TEST_F(ConsoleCanvasTest, HandlesCapturePoolStopAndInvalidImage) {
  const auto display = platf::display(mem_type_e::system, {}, stream_config_);
  ASSERT_TRUE(display);
  auto unexpected_push = [](std::shared_ptr<platf::img_t> &&, bool) {
    ADD_FAILURE() << "Canvas delivered an invalid frame";
    return false;
  };
  EXPECT_EQ(display->capture(unexpected_push, [](auto &) {
    return false;
  },
                             nullptr),
            platf::capture_e::ok);
  EXPECT_EQ(display->capture(unexpected_push, [](auto &) {
    return true;
  },
                             nullptr),
            platf::capture_e::error);
}

TEST_F(ConsoleCanvasTest, ProbesAndProducesSoftwareH264Frames) {
  config::video.encoder = "software";
  config::video.hevc_mode = 1;
  config::video.av1_mode = 1;
  ASSERT_EQ(video::probe_encoders(), 0);
  EXPECT_TRUE(console::profile_status().at("output_encoder").is_null());

  const auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
  auto mailbox = std::make_shared<safe::mail_raw_t>();
  auto shutdown = mailbox->event<bool>(mail::shutdown);
  std::jthread capture {[&]() {
    video::capture(mailbox, stream_config_, nullptr);
  }};
  auto stop_capture = util::fail_guard([&]() {
    shutdown->raise(true);
  });

  const auto keyframe = packets->pop(5s);
  ASSERT_TRUE(keyframe);
  EXPECT_TRUE(keyframe->is_idr());
  const auto output = console::profile_status().at("output_encoder");
  EXPECT_EQ(output.at("backend"), "software");
  EXPECT_EQ(output.at("codec"), "libx264");
  EXPECT_GT(keyframe->data_size(), 0);
  const auto next_frame = packets->pop(5s);
  ASSERT_TRUE(next_frame);
  EXPECT_LT(keyframe->frame_index(), next_frame->frame_index());
  EXPECT_GT(next_frame->data_size(), 0);
  shutdown->raise(true);
  capture.join();
  stop_capture.disable();
  EXPECT_TRUE(console::profile_status().at("output_encoder").is_null());
}

TEST(ConsoleVideoConversionTest, ScalesPaddedYuyvWithLetterbox) {
  constexpr int stride = 24;
  constexpr int width = 8;
  constexpr int height = 4;
  constexpr int minimum_bytes = (height - 1) * stride + width * 2;
  std::vector<std::uint8_t> bytes(minimum_bytes, 255);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width * 2; x += 2) {
      bytes[y * stride + x] = y < 2 ? 235 : 16;
      bytes[y * stride + x + 1] = 128;
    }
  }

  const auto pixels = platf::console::testing::convert_frame(V4L2_PIX_FMT_YUYV, width, height, stride, bytes, bytes.size(), 16, 16);
  ASSERT_TRUE(pixels);
  ASSERT_EQ(pixels->size(), 16U * 16);
  EXPECT_EQ((*pixels)[0], platf::console::bgr0_pixel_t {});
  EXPECT_GT((*pixels)[16 * 5 + 8][0], 230);
  EXPECT_LT((*pixels)[16 * 10 + 8][0], 10);
  EXPECT_EQ(pixels->back(), platf::console::bgr0_pixel_t {});
}

TEST(ConsoleVideoConversionTest, PreservesOnePixelDetailAtNative1080pWithPaddedInput) {
  constexpr int width = 1920;
  constexpr int height = 1080;
  constexpr int stride = width * 2 + 128;
  constexpr int bright_x = 641;
  constexpr int bright_y = 541;
  std::vector<std::uint8_t> bytes(stride * height, 0xA5);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      bytes[y * stride + x * 2] = 16;
      bytes[y * stride + x * 2 + 1] = 128;
    }
  }
  bytes[bright_y * stride + bright_x * 2] = 235;
  const auto bytes_used = (height - 1) * stride + width * 2;

  const auto pixels = platf::console::testing::convert_frame(V4L2_PIX_FMT_YUYV, width, height, stride, bytes, bytes_used, width, height);
  ASSERT_TRUE(pixels);
  ASSERT_EQ(pixels->size(), 1920U * 1080);
  const auto bright_pixel = bright_y * width + bright_x;
  EXPECT_GT((*pixels)[bright_pixel][0], 230);
  EXPECT_LT((*pixels)[bright_pixel - 1][0], 10);
  EXPECT_LT((*pixels)[bright_pixel + 1][0], 10);
  EXPECT_LT((*pixels)[bright_pixel - width][0], 10);
  EXPECT_LT((*pixels)[bright_pixel + width][0], 10);
}

TEST(ConsoleVideoConversionTest, UsesNv12ChromaStrideAndRejectsIncompleteFrames) {
  constexpr int stride = 12;
  constexpr int width = 8;
  constexpr int height = 4;
  constexpr int chroma_offset = stride * height;
  constexpr int minimum_bytes = chroma_offset + stride + width;
  std::vector<std::uint8_t> bytes(minimum_bytes, 128);
  for (int y = 0; y < height / 2; ++y) {
    for (int x = 0; x < width; x += 2) {
      bytes[chroma_offset + y * stride + x] = 90;
      bytes[chroma_offset + y * stride + x + 1] = 240;
    }
  }

  const auto pixels = platf::console::testing::convert_frame(V4L2_PIX_FMT_NV12, width, height, stride, bytes, bytes.size(), 8, 8);
  ASSERT_TRUE(pixels);
  EXPECT_EQ((*pixels)[0], platf::console::bgr0_pixel_t {});
  EXPECT_GT((*pixels)[8 * 4 + 4][2], (*pixels)[8 * 4 + 4][0]);
  EXPECT_FALSE(platf::console::testing::convert_frame(V4L2_PIX_FMT_NV12, width, height, stride, bytes, bytes.size() - 1, 8, 8));
  EXPECT_FALSE(platf::console::testing::convert_frame(V4L2_PIX_FMT_NV12, width, height, stride, bytes, bytes.size() + 1, 8, 8));
  EXPECT_FALSE(platf::console::testing::convert_frame(V4L2_PIX_FMT_NV12, width, height, stride, bytes, 0, 8, 8));
  EXPECT_FALSE(platf::console::testing::convert_frame(V4L2_PIX_FMT_NV12, width, height, width - 1, bytes, bytes.size(), 8, 8));
  EXPECT_FALSE(platf::console::testing::convert_frame(V4L2_PIX_FMT_MJPEG, width, height, stride, bytes, bytes.size(), 8, 8));
  EXPECT_FALSE(platf::console::open_v4l2_capture("/dev/null", width, height, 60));
  EXPECT_FALSE(platf::console::open_v4l2_capture("/etc/passwd", width, height, 60));
}

TEST(ConsoleVideoFeedTest, TimesOutAndReopensTheDeviceAtBoundedIntervals) {
  int opens = 0;
  const auto signal = std::make_shared<video_pixels_t>(4);
  video_read_e status = video_read_e::frame;
  platf::console::video_feed_t feed {"/dev/test-video", 2, 2, 60, [&](const std::string &, int, int, int, const platf::console::video_mode_t &) -> platf::console::video_open_result_t {
                                       if (++opens == 1) {
                                         return {};
                                       }
                                       return {std::make_unique<fake_video_capture_t>([&]() {
                                         return video_frame_t {status, status == video_read_e::frame ? signal : nullptr};
                                       })};
                                     }};
  const auto start = std::chrono::steady_clock::time_point {};
  EXPECT_FALSE(feed.update(start));
  EXPECT_FALSE(feed.update(start + 1s));
  EXPECT_EQ(opens, 1);
  EXPECT_EQ(feed.update(start + 2s), signal);
  EXPECT_EQ(opens, 2);
  status = video_read_e::pending;
  EXPECT_EQ(feed.update(start + 2500ms), signal);
  EXPECT_FALSE(feed.update(start + 3s));
  EXPECT_FALSE(feed.update(start + 4999ms));
  EXPECT_EQ(opens, 2);

  status = video_read_e::frame;
  EXPECT_EQ(feed.update(start + 5s), signal);
  EXPECT_EQ(opens, 3);
  status = video_read_e::disconnected;
  EXPECT_FALSE(feed.update(start + 5100ms));
  EXPECT_FALSE(feed.update(start + 7s));
  EXPECT_EQ(opens, 3);

  feed.set_device({});
  EXPECT_FALSE(feed.update(start + 10s));
  EXPECT_EQ(opens, 3);
}

TEST(ConsoleVideoFeedTest, MeasuresFreshFramesWithoutCountingRepeatedCanvasFrames) {
  using namespace platf::console;
  const auto pixels = std::make_shared<video_pixels_t>(4);
  bool fresh = true;
  const auto open = [&](const std::string &, int, int, int, const video_mode_t &) -> video_open_result_t {
    return {std::make_unique<fake_video_capture_t>([&]() {
              return video_frame_t {fresh ? video_read_e::frame : video_read_e::pending, fresh ? pixels : nullptr};
            }),
            {},
            {},
            false};
  };
  video_feed_t feed {"/dev/test-video", 2, 2, 60, open};
  const auto start = std::chrono::steady_clock::now();
  for (int frame = 0; frame <= 100; ++frame) {
    fresh = frame % 2 == 0;
    EXPECT_EQ(feed.update(start + frame * 10ms), pixels);
  }
  EXPECT_EQ(video_status().at("delivered_fps"), 50.0);
  feed.set_device("/dev/test-video", {}, 22);
  EXPECT_EQ(video_status().at("route_generation"), 22);
  EXPECT_EQ(video_status().at("state"), "streaming");
  feed.set_device({});
  EXPECT_TRUE(video_status().at("delivered_fps").is_null());
}

TEST(ConsoleVideoFeedTest, RenegotiatesAfterTimingChangeWithoutReusingOldPixels) {
  using namespace platf::console;
  int opens = 0;
  video_read_e result = video_read_e::frame;
  const auto open = [&](const std::string &, int, int, int, const video_mode_t &requested) -> video_open_result_t {
    ++opens;
    EXPECT_EQ(requested.format, "NV12");
    auto pixels = std::make_shared<video_pixels_t>(4);
    return {std::make_unique<fake_video_capture_t>([&, pixels]() {
              return video_frame_t {result, pixels};
            }),
            requested};
  };
  video_feed_t feed {{}, 2, 2, 60, open};
  feed.set_device("/dev/test-video", {3, "NV12", 2, 2, 60, 1});
  const auto start = std::chrono::steady_clock::now();
  const auto first = feed.update(start);
  ASSERT_TRUE(first);
  result = video_read_e::source_changed;
  EXPECT_FALSE(feed.update(start + 10ms));
  EXPECT_TRUE(video_status().at("actual").is_null());
  EXPECT_FALSE(feed.update(start + 100ms));
  EXPECT_EQ(opens, 1);
  result = video_read_e::frame;
  const auto next = feed.update(start + 300ms);
  ASSERT_TRUE(next);
  EXPECT_NE(first, next);
  EXPECT_EQ(opens, 2);
}

TEST(ConsoleVideoFeedTest, RecognizesSignalLossFromSelectedInputStatus) {
  using platf::console::testing::reports_signal_loss;
  EXPECT_TRUE(reports_signal_loss(V4L2_IN_ST_NO_POWER));
  EXPECT_TRUE(reports_signal_loss(V4L2_IN_ST_NO_SIGNAL));
  EXPECT_TRUE(reports_signal_loss(V4L2_IN_ST_NO_H_LOCK));
  EXPECT_TRUE(reports_signal_loss(V4L2_IN_ST_NO_V_LOCK));
  EXPECT_TRUE(reports_signal_loss(V4L2_IN_ST_NO_SYNC));
  EXPECT_FALSE(reports_signal_loss(V4L2_IN_ST_NO_COLOR));
  EXPECT_FALSE(reports_signal_loss(0));
}

TEST(ConsoleVideoFeedTest, AcceptsFirstFrameAfterDeviceAcquiresSignal) {
  int opens = 0;
  const auto signal = std::make_shared<video_pixels_t>(4);
  bool ready = false;
  platf::console::video_feed_t feed {"/dev/test-video", 2, 2, 60, [&](const std::string &, int, int, int, const platf::console::video_mode_t &) -> platf::console::video_open_result_t {
                                       ++opens;
                                       return {std::make_unique<fake_video_capture_t>([&]() {
                                         return ready ? video_frame_t {video_read_e::frame, signal} : video_frame_t {video_read_e::no_signal, {}};
                                       })};
                                     }};
  const auto start = std::chrono::steady_clock::time_point {};
  EXPECT_FALSE(feed.update(start));
  EXPECT_FALSE(feed.update(start + 1500ms));
  ready = true;
  EXPECT_EQ(feed.update(start + 2500ms), signal);
  EXPECT_EQ(opens, 1);
}

TEST_F(ConsoleCanvasTest, KeepsNative1080p60AcrossHdmiLossAndDeviceSelection) {
  set_media_selection("/dev/test-a", {});
  auto full_hd = stream_config_;
  full_hd.width = 1920;
  full_hd.height = 1080;
  full_hd.framerateX100 = 6000;
  std::vector<std::string> opened;
  std::shared_ptr<video_pixels_t> signal;
  video_read_e status = video_read_e::frame;
  const auto display = platf::console::testing::make_display_with_video(full_hd, [&](const std::string &path, int width, int height, int fps, const platf::console::video_mode_t &) -> platf::console::video_open_result_t {
    opened.push_back(path);
    EXPECT_EQ(width, 1920);
    EXPECT_EQ(height, 1080);
    EXPECT_EQ(fps, 60);
    signal = std::make_shared<video_pixels_t>(width * height, platf::console::bgr0_pixel_t {26, 32, 48, 0});
    return {std::make_unique<fake_video_capture_t>([&, reads = 0]() mutable {
      if (status != video_read_e::frame) {
        return video_frame_t {status, {}};
      }
      // Deliver one new capture frame every two Canvas intervals (30 fps into 60 fps).
      return reads++ % 2 == 0 ? video_frame_t {video_read_e::frame, signal} : video_frame_t {video_read_e::pending, {}};
    })};
  });

  const std::vector<bool> should_show_video {true, true, false, false, false, true, false, true};
  std::vector<std::shared_ptr<platf::img_t>> frames;
  auto push = [&](std::shared_ptr<platf::img_t> &&image, bool captured) {
    EXPECT_TRUE(captured);
    const auto index = frames.size();
    EXPECT_EQ(signal && image->data == signal->front().data(), should_show_video[index]);
    EXPECT_EQ(image->width, 1920);
    EXPECT_EQ(image->height, 1080);
    EXPECT_EQ(image->row_pitch, 1920 * 4);
    frames.push_back(std::move(image));
    switch (index) {
      case 0:
        set_media_selection("/dev/test-a", "test-audio");
        dashboard_action(dashboard_action_e::confirm);
        break;
      case 1:
      case 3:
      case 4:
        dashboard_action(dashboard_action_e::back);
        break;
      case 2:
        dashboard_action(dashboard_action_e::confirm);
        break;
      case 5:
        status = video_read_e::disconnected;
        break;
      case 6:
        status = video_read_e::frame;
        set_media_selection("/dev/test-b", "test-audio");
        break;
      default:
        break;
    }
    return frames.size() < should_show_video.size();
  };
  auto pull = [&](std::shared_ptr<platf::img_t> &image) {
    image = display->alloc_img();
    return true;
  };

  EXPECT_EQ(display->capture(push, pull, nullptr), platf::capture_e::ok);
  ASSERT_EQ(frames.size(), should_show_video.size());
  EXPECT_EQ(opened, (std::vector<std::string> {"/dev/test-a", "/dev/test-b"}));
  EXPECT_EQ(frames[0]->data, frames[1]->data);
  EXPECT_LT(*frames[0]->frame_timestamp, *frames[1]->frame_timestamp);
  EXPECT_EQ(frames[0]->data, frames[5]->data);
  EXPECT_NE(frames[0]->data, frames[7]->data);
  EXPECT_EQ(frames[2]->data[0], frames[6]->data[0]);
  EXPECT_EQ(frames[0]->width, frames.back()->width);
  EXPECT_EQ(frames[0]->height, frames.back()->height);
  EXPECT_LT(*frames[0]->frame_timestamp, *frames.back()->frame_timestamp);
}

#endif  // SUNSHINE_ENABLE_CONSOLE
