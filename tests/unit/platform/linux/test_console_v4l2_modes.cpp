/**
 * @file tests/unit/platform/linux/test_console_v4l2_modes.cpp
 * @brief Tests for Console capture mode validation and runtime state transitions.
 */

#ifdef SUNSHINE_ENABLE_CONSOLE
  // standard includes
  #include <tuple>

  // lib includes
  #include <gtest/gtest.h>
  #include <linux/videodev2.h>
  #include <nlohmann/json.hpp>

  // local includes
  #include "src/platform/linux/console_v4l2.h"

namespace {
  using namespace platf::console;
  using namespace std::chrono_literals;

  /** @brief Read test frames while allowing the simulated hardware state to change. */
  class mode_capture_t: public video_capture_t {
  public:
    /**
     * @brief Connect the fake device to its simulated read status.
     * @param state Read status controlled by the test case.
     * @param waits Optional record of capture deadlines.
     * @param sample Optional driver measurements supplied with each test frame.
     */
    explicit mode_capture_t(const video_read_e &state, std::vector<std::chrono::steady_clock::time_point> *waits = nullptr, const v4l2::dequeue_sample_t *sample = nullptr):
        state_ {state},
        waits_ {waits},
        sample_ {sample} {
    }

    /** @brief Return a Canvas-sized frame when the simulated device has a signal. */
    video_frame_t read() override {
      video_frame_t frame {state_, state_ == video_read_e::frame ? std::make_shared<video_pixels_t>(4) : nullptr};
      if (frame && sample_) {
        frame.dequeue = *sample_;
      }
      return frame;
    }

    /** @brief Record that the feed requested a timed read before reporting the simulated outcome. */
    video_frame_t read_until(std::chrono::steady_clock::time_point deadline) override {
      if (waits_) {
        waits_->push_back(deadline);
      }
      return read();
    }

  private:
    const video_read_e &state_;  ///< Current simulated device behavior.
    std::vector<std::chrono::steady_clock::time_point> *waits_;  ///< Requested deadlines for this fake capture device.
    const v4l2::dequeue_sample_t *sample_;  ///< Driver measurement associated with the next test frame.
  };
}  // namespace

TEST(ConsoleVideoModesTest, ChecksExplicitConstraintsAndEquivalentFrameRates) {
  EXPECT_TRUE(valid_video_mode({}));
  const video_mode_t large_capture {3, "NV12", 4096, 2160, 60000, 1001};
  EXPECT_TRUE(valid_video_mode(large_capture));
  EXPECT_FALSE(valid_video_mode({-1, "", 0, 0, 0, 0}));
  EXPECT_FALSE(valid_video_mode({{}, "NV\n2", 0, 0, 0, 0}));
  EXPECT_FALSE(valid_video_mode({{}, "", 1920, 0, 0, 0}));
  EXPECT_FALSE(valid_video_mode({{}, "", 0, 0, 60, 0}));
  EXPECT_FALSE(valid_video_mode({{}, "", 8193, 1024, 0, 0}));
  EXPECT_EQ(v4l2::format_name(v4l2::format_id("RGB ")), "RGB ");

  auto actual = large_capture;
  EXPECT_TRUE(v4l2::matches_mode({}, actual));
  actual.fps_num *= 2;
  actual.fps_den *= 2;
  EXPECT_TRUE(v4l2::matches_mode(large_capture, actual));
  actual.fps_den = 2000;
  EXPECT_FALSE(v4l2::matches_mode(large_capture, actual));
  actual = large_capture;
  actual.width = 3840;
  EXPECT_FALSE(v4l2::matches_mode(large_capture, actual));
  actual = large_capture;
  actual.input.reset();
  EXPECT_FALSE(v4l2::matches_mode(large_capture, actual));
  actual = large_capture;
  actual.format = "YUYV";
  EXPECT_FALSE(v4l2::matches_mode(large_capture, actual));
}

/** @brief Align only live captures at the Canvas rate and stop waiting when their signal changes. */
TEST(ConsoleVideoModesTest, AlignsOnlyLiveCaptureAtMatchingFrameRates) {
  const auto now = std::chrono::steady_clock::time_point {};
  constexpr std::tuple<int, int, bool> rates[] {{60, 1, true}, {60000, 1001, true}, {30, 1, false}, {120, 1, false}, {0, 0, false}};
  for (const auto &[num, den, aligns] : rates) {
    SCOPED_TRACE(::testing::Message() << num << '/' << den);
    auto state = video_read_e::pending;
    std::vector<std::chrono::steady_clock::time_point> waits;
    const video_mode_t mode {{}, "NV12", 2, 2, num, den};
    video_feed_t feed {"test-capture", 2, 2, 60, [&](const auto &, int, int, int, const auto &) -> video_open_result_t {
                         return {std::make_unique<mode_capture_t>(state, &waits), mode};
                       }};
    EXPECT_FALSE(feed.aligns_to_source());
    EXPECT_FALSE(feed.update_frame(now, now + 8ms));
    EXPECT_FALSE(feed.aligns_to_source());
    state = video_read_e::frame;
    const auto first = feed.update_frame(now + 16ms, now + 24ms);
    ASSERT_TRUE(first);
    EXPECT_EQ(feed.aligns_to_source(), aligns);
    EXPECT_TRUE(waits.empty());

    state = video_read_e::pending;
    EXPECT_EQ(feed.update_frame(now + 32ms, now + 40ms).pixels, first.pixels);
    EXPECT_EQ(waits, aligns ? std::vector {now + 40ms} : std::vector<std::chrono::steady_clock::time_point> {});
    EXPECT_EQ(feed.update_frame(now + 48ms, now + 47ms).pixels, first.pixels);
    EXPECT_EQ(waits.size(), aligns ? 1u : 0u);

    state = video_read_e::source_changed;
    EXPECT_FALSE(feed.update_frame(now + 60ms, now + 68ms));
    EXPECT_FALSE(feed.aligns_to_source());
    EXPECT_EQ(waits.size(), aligns ? 2u : 0u);
    EXPECT_FALSE(feed.update_frame(now + 76ms, now + 84ms));
  }
}

TEST(ConsoleVideoModesTest, ReturnsAStableShapeForUnavailableNodes) {
  const auto caps = video_modes("/dev/null");
  EXPECT_EQ(caps.at("path"), "/dev/null");
  EXPECT_TRUE(caps.at("current_input").is_null());
  EXPECT_TRUE(caps.at("queried_input").is_null());
  EXPECT_TRUE(caps.at("signal").is_null());
  EXPECT_EQ(caps.at("inputs"), nlohmann::json::array());
  EXPECT_EQ(caps.at("formats"), nlohmann::json::array());
  std::vector<std::string> preferred;
  for (const auto fourcc : preferred_video_formats()) {
    preferred.push_back(v4l2::format_name(fourcc));
  }
  EXPECT_EQ(caps.at("preferred_formats"), preferred);
  EXPECT_EQ(caps.at("intervals"), nlohmann::json::array());
  EXPECT_TRUE(caps.at("error").is_string());
  EXPECT_EQ(caps.at("truncated"), false);
}

/** @brief Keep the last good picture only while reopening the same physical input. */
TEST(ConsoleVideoModesTest, LimitsPictureHoldToTheSameInputAndOneSecond) {
  const auto start = std::chrono::steady_clock::time_point {};
  const video_mode_t first {0, "NV12", 1920, 1080, 60, 1};
  auto next = first;
  next.format = "YUYV";
  auto state = video_read_e::frame;
  video_feed_t feed {{}, 2, 2, 60, [&](const auto &, int, int, int, const auto &mode) -> video_open_result_t {
                       return {std::make_unique<mode_capture_t>(state), mode};
                     }};
  feed.set_device("card", first, 1);
  const auto frame = feed.update_frame(start);
  ASSERT_TRUE(frame);
  state = video_read_e::pending;
  feed.set_device("card", next, 2, true);
  EXPECT_FALSE(feed.update_frame(start + 50ms));
  EXPECT_EQ(feed.transition_picture(start + 100ms).pixels, frame.pixels);
  EXPECT_EQ(video_status().at("state"), "opening");
  EXPECT_EQ(video_status().at("route_generation"), 2);
  EXPECT_FALSE(feed.transition_picture(start + 1s));
  state = video_read_e::frame;
  ASSERT_TRUE(feed.update_frame(start + 1100ms));
  next.input = 1;
  feed.set_device("card", next, 3, true);
  EXPECT_FALSE(feed.transition_picture(start + 1101ms));
  ASSERT_TRUE(feed.update_frame(start + 1200ms));
  feed.set_device("other-card", next, 4, true);
  EXPECT_FALSE(feed.transition_picture(start + 1201ms));
}

/** @brief A failed mode change clears the transition picture and retains the driver's error on retry. */
TEST(ConsoleVideoModesTest, ClearsHeldFrameOnOpenErrorAndRepublishesItsCause) {
  const auto start = std::chrono::steady_clock::time_point {};
  auto state = video_read_e::frame;
  auto mode = video_mode_t {0, "NV12", 1920, 1080, 60, 1};
  video_feed_t feed {{}, 2, 2, 60, [&](const auto &, int, int, int, const auto &requested) -> video_open_result_t {
                       if (requested.format == "YUYV") {
                         return {nullptr, {}, "Capture device busy"};
                       }
                       return {std::make_unique<mode_capture_t>(state), requested};
                     }};
  feed.set_device("card", mode, 1);
  ASSERT_TRUE(feed.update_frame(start));
  mode.format = "YUYV";
  feed.set_device("card", mode, 2, true);
  EXPECT_FALSE(feed.update_frame(start + 1ms));
  EXPECT_FALSE(feed.transition_picture(start + 2ms));
  feed.set_device("card", mode, 3, true);
  const auto status = video_status();
  EXPECT_EQ(status.at("route_generation"), 3);
  EXPECT_EQ(status.at("state"), "open_failed");
  EXPECT_EQ(status.at("error"), "Capture device busy");
}

/** @brief An early backlog remains visible at the end of its reporting window, then expires. */
TEST(ConsoleVideoModesTest, PublishesOnlyObservedDequeueMeasurements) {
  const auto start = std::chrono::steady_clock::time_point {};
  const auto state = video_read_e::frame;
  v4l2::dequeue_sample_t sample {1, 4.5};
  video_feed_t feed {"card", 2, 2, 60, [&](const auto &, int, int, int, const auto &) -> video_open_result_t {
                       return {std::make_unique<mode_capture_t>(state, nullptr, &sample)};
                     }};
  ASSERT_TRUE(feed.update_frame(start));
  sample = {2, 17.5};
  ASSERT_TRUE(feed.update_frame(start + 100ms));
  sample = {0, 1.0};
  ASSERT_TRUE(feed.update_frame(start + 1s));
  EXPECT_EQ(video_status().at("dequeue_max_age_ms"), 17.5);
  EXPECT_EQ(video_status().at("dequeue_skipped"), 3);
  sample = {};
  ASSERT_TRUE(feed.update_frame(start + 2s));
  EXPECT_TRUE(video_status().at("dequeue_max_age_ms").is_null());
  EXPECT_EQ(video_status().at("dequeue_skipped"), 0);
  feed.set_device({});
  EXPECT_TRUE(video_status().at("dequeue_skipped").is_null());
}

TEST(ConsoleVideoModesTest, ExpandsOnlyComposeAfterTheCaptureFormatGrows) {
  v4l2_format format {};
  format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  format.fmt.pix.width = 1280;
  format.fmt.pix.height = 720;
  format.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
  std::vector<unsigned long> calls;
  const auto ioctl = [&](unsigned long command, void *arg) {
    calls.push_back(command);
    if (command == VIDIOC_G_FMT) {
      static_cast<v4l2_format *>(arg)->fmt.pix.bytesperline = 2560;
      return 0;
    }
    auto &selection = *static_cast<v4l2_selection *>(arg);
    EXPECT_EQ(selection.target, V4L2_SEL_TGT_COMPOSE);
    EXPECT_EQ(selection.type, V4L2_BUF_TYPE_VIDEO_CAPTURE);
    if (command == VIDIOC_G_SELECTION) {
      selection.r = {0, 0, 640, 480};
      return 0;
    }
    EXPECT_EQ(command, VIDIOC_S_SELECTION);
    EXPECT_EQ(selection.r.left, 0);
    EXPECT_EQ(selection.r.top, 0);
    EXPECT_EQ(selection.r.width, 1280);
    EXPECT_EQ(selection.r.height, 720);
    return 0;
  };
  EXPECT_TRUE(platf::console::testing::normalize_capture_compose(format, ioctl));
  EXPECT_EQ(calls, (std::vector<unsigned long> {VIDIOC_G_SELECTION, VIDIOC_S_SELECTION, VIDIOC_G_FMT}));
  EXPECT_EQ(format.fmt.pix.bytesperline, 2560);
}

TEST(ConsoleVideoModesTest, LeavesFullFramesAndReceiversWithoutComposeAlone) {
  v4l2_format format {};
  format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  format.fmt.pix.width = 1280;
  format.fmt.pix.height = 720;
  for (const bool supported : {true, false}) {
    const auto ioctl = [&](unsigned long command, void *arg) {
      EXPECT_EQ(command, VIDIOC_G_SELECTION);
      static_cast<v4l2_selection *>(arg)->r = {0, 0, 1280, 720};
      return supported ? 0 : -1;
    };
    EXPECT_TRUE(platf::console::testing::normalize_capture_compose(format, ioctl));
  }
}

TEST(ConsoleVideoModesTest, RejectsAReceiverThatLeavesPartOfTheFrameUnfilled) {
  v4l2_format format {};
  format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  format.fmt.pix.width = 1280;
  format.fmt.pix.height = 720;
  for (const bool refused : {true, false}) {
    const auto ioctl = [&](unsigned long command, void *arg) {
      if (command == VIDIOC_G_FMT) {
        return 0;
      }
      static_cast<v4l2_selection *>(arg)->r = {0, 0, 640, 480};
      return refused && command == VIDIOC_S_SELECTION ? -1 : 0;
    };
    EXPECT_FALSE(platf::console::testing::normalize_capture_compose(format, ioctl));
  }
}

TEST(ConsoleVideoModesTest, ReopensOnModeChangeAndReportsActualSignalState) {
  const video_mode_t first {3, "NV12", 1280, 720, 60000, 1001};
  const video_mode_t rejected {3, "YUYV", 1280, 720, 60, 1};
  const video_mode_t last {1, "YUYV", 640, 480, 30, 1};
  int opened = 0;
  auto read = video_read_e::frame;
  const auto now = std::chrono::steady_clock::time_point {};
  {
    video_feed_t feed {{}, 2, 2, 60, [&](const std::string &path, int, int, int, const video_mode_t &mode) -> video_open_result_t {
                         EXPECT_EQ(path, "/dev/test-video");
                         ++opened;
                         if (mode == rejected) {
                           return {nullptr, {}, "Format rejected"};
                         }
                         return {std::make_unique<mode_capture_t>(read), mode};
                       }};
    feed.set_device("/dev/test-video", first);
    EXPECT_EQ(video_status().at("state"), "opening");
    EXPECT_TRUE(feed.update(now));
    auto status = video_status();
    EXPECT_EQ(status.at("state"), "streaming");
    EXPECT_EQ(status.at("requested"), video_mode_json(first));
    EXPECT_EQ(status.at("actual"), video_mode_json(first));

    read = video_read_e::no_signal;
    EXPECT_FALSE(feed.update(now + 100ms));
    EXPECT_EQ(video_status().at("state"), "no_signal");
    EXPECT_EQ(video_status().at("actual"), video_mode_json(first));

    feed.set_device("/dev/test-video", rejected);
    EXPECT_FALSE(feed.update(now + 200ms));
    EXPECT_EQ(video_status().at("state"), "open_failed");
    EXPECT_EQ(video_status().at("error"), "Format rejected");
    EXPECT_TRUE(video_status().at("actual").is_null());

    read = video_read_e::frame;
    feed.set_device("/dev/test-video", last);
    EXPECT_TRUE(feed.update(now + 300ms));
    EXPECT_EQ(video_status().at("actual"), video_mode_json(last));
    EXPECT_EQ(opened, 3);
  }
  EXPECT_EQ(video_status().at("state"), "idle");
}
#endif
