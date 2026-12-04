/**
 * @file tests/unit/platform/linux/test_console_media.cpp
 * @brief Verify independent selection, persistence and failure handling of Console inputs.
 */
#include "../../../tests_common.h"

#ifdef SUNSHINE_ENABLE_CONSOLE
  #include "src/platform/linux/console_media.h"
  #include "src/platform/linux/console_v4l2.h"
  #include "src/uuid.h"

  #include <filesystem>
  #include <fstream>
  #include <nlohmann/json.hpp>

namespace {
  /** @brief Exercise selection changes in an isolated configuration directory. */
  class ConsoleMediaSelectionTest: public testing::Test {
  protected:
    void SetUp() override {
      std::filesystem::create_directory(path.parent_path());
      platf::console::set_media_selection("", "");
    }

    void TearDown() override {
      platf::console::set_media_selection(original->video, original->audio, original->mode);
      std::filesystem::remove_all(path.parent_path());
    }

    const std::filesystem::path path = std::filesystem::temp_directory_path() / uuid_util::uuid_t::generate().string() / "console-media.json";  ///< Per-test configuration file.
    const std::shared_ptr<const platf::console::media_selection_t> original = platf::console::media_selection();  ///< Settings to restore.
  };
}  // namespace

TEST_F(ConsoleMediaSelectionTest, ChangesOnlySelectedTrackAndRestoresBothAfterRestart) {
  using namespace platf::console;
  const auto usb = save_media_selection(path, "/dev/console-video", "plughw:CARD=USB,DEV=0");
  const auto line_in = save_media_selection(path, std::nullopt, "plughw:CARD=PCH,DEV=0");
  EXPECT_EQ(line_in->video, usb->video);
  EXPECT_EQ(line_in->video_revision, usb->video_revision);
  EXPECT_GT(line_in->audio_revision, usb->audio_revision);
  const auto no_video = save_media_selection(path, "", std::nullopt);
  EXPECT_EQ(no_video->audio_revision, line_in->audio_revision);
  set_media_selection("/dev/video4", "");
  load_media_selection(path);
  EXPECT_TRUE(media_selection()->video.empty());
  EXPECT_EQ(media_selection()->audio, line_in->audio);
}

TEST_F(ConsoleMediaSelectionTest, InvalidOrUnwritableSettingsKeepLastGoodSelection) {
  using namespace platf::console;
  const auto good = save_media_selection(path, "/dev/video1", "hw:CARD=USB,DEV=1");
  EXPECT_THROW(save_media_selection(path, "/dev/../tmp/input", std::nullopt), std::invalid_argument);
  EXPECT_THROW(save_media_selection(path, std::nullopt, "file:/tmp/invalid"), std::invalid_argument);
  EXPECT_THROW(save_media_selection(path / "missing", "", ""), std::system_error);
  EXPECT_EQ(media_selection(), good);
  std::ofstream(path) << "{\"schema_version\":0}";
  load_media_selection(path);
  EXPECT_EQ(media_selection(), good);
}

/** @brief Replacing existing defaults installs private permissions and leaves no temporary file. */
TEST_F(ConsoleMediaSelectionTest, ReplacesPublicDefaultsWithOwnerOnlyFile) {
  namespace fs = std::filesystem;
  std::ofstream(path) << "{}";
  fs::permissions(path, fs::perms::group_read | fs::perms::others_read, fs::perm_options::add);
  platf::console::save_media_selection(path, "/dev/video1", "line_in");
  EXPECT_EQ(fs::status(path).permissions() & (fs::perms::group_all | fs::perms::others_all), fs::perms::none);
  EXPECT_EQ(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator {}), 1);
}

TEST_F(ConsoleMediaSelectionTest, UpgradesOldSettingsAndChangesOnlyTheVideoRevisionForModes) {
  using namespace platf::console;
  std::ofstream(path) << R"({"schema_version":1,"video":"/dev/video1","audio":"line_in"})";
  load_media_selection(path);
  const auto original_selection = media_selection();
  EXPECT_EQ(original_selection->mode, video_mode_t {});
  const auto mode = parse_video_mode({{"input", 0}, {"format", "MJPG"}, {"width", 1920}, {"height", 1080}, {"fps_num", 120000}, {"fps_den", 2002}});
  const auto selected = save_media_selection(path, {}, {}, mode, "/dev/video1");
  EXPECT_EQ(selected->mode.fps_num, 60000);
  EXPECT_EQ(selected->mode.fps_den, 1001);
  EXPECT_GT(selected->video_revision, original_selection->video_revision);
  EXPECT_EQ(selected->audio_revision, original_selection->audio_revision);
  EXPECT_EQ(save_media_selection(path, {}, "microphone")->video_revision, selected->video_revision);
  set_media_selection("", "");
  load_media_selection(path);
  EXPECT_EQ(media_selection()->mode, mode);
  EXPECT_EQ(save_media_selection(path, "/dev/video2", {})->mode, video_mode_t {});
  EXPECT_THROW(save_media_selection(path, {}, {}, mode, "/dev/video1"), std::invalid_argument);
  EXPECT_THROW(save_media_selection(path, "", {}, mode), std::invalid_argument);
}

TEST_F(ConsoleMediaSelectionTest, RejectsMalformedCaptureModes) {
  using namespace platf::console;
  EXPECT_THROW(parse_video_mode({{"width", 1080}}), std::invalid_argument);
  EXPECT_THROW(parse_video_mode({{"fps_num", 60}}), std::invalid_argument);
  EXPECT_THROW(parse_video_mode({{"input", -1}}), std::invalid_argument);
  EXPECT_THROW(parse_video_mode({{"fps_num", 29.97}, {"fps_den", 1}}), std::invalid_argument);
  EXPECT_THROW(parse_video_mode({{"input", UINT64_MAX}}), std::invalid_argument);
  EXPECT_THROW(parse_video_mode({{"format", "ABCD"}}), std::invalid_argument);
  EXPECT_THROW(parse_video_mode({{"format", "YUY"}}), std::invalid_argument);
  EXPECT_EQ(parse_video_mode(video_mode_json({})), video_mode_t {});
}

TEST_F(ConsoleMediaSelectionTest, ConflictingEditsToTheSameVideoNodeKeepTheNewerMode) {
  using namespace platf::console;
  const video_mode_t first {0, "NV12", 1920, 1080, 60, 1};
  const video_mode_t second {0, "YUYV", 1280, 720, 30, 1};
  const auto original = save_media_selection(path, "/dev/video1", "null", first);
  const auto saved = save_media_selection(path, {}, {}, second, original->video, original->mode);
  EXPECT_EQ(saved->mode, second);
  EXPECT_THROW(save_media_selection(path, {}, {}, first, original->video, original->mode), std::invalid_argument);
  EXPECT_EQ(media_selection(), saved);
  EXPECT_EQ(save_media_selection(path, {}, "microphone")->mode, second);
}

/** @brief Confirm both device trees prefer persistent video identities over numbered nodes. */
TEST_F(ConsoleMediaSelectionTest, DiscoversStableVideoPathsInBothDeviceTrees) {
  namespace fs = std::filesystem;
  const auto native = path.parent_path() / "native";
  const auto host = path.parent_path() / "host";
  fs::create_directories(native / "v4l/by-path");
  fs::create_directories(host / "v4l/by-id");
  fs::create_directories(host / "v4l/by-path");
  fs::create_symlink("../../video0", host / "v4l/by-id/card-video-index0");
  fs::create_symlink("../../video2", host / "v4l/by-id/card-video-index1");
  fs::create_symlink("../../video3", native / "v4l/by-path/native-card");
  fs::create_symlink("../../video0", host / "v4l/by-path/host-card");
  std::ofstream(native / "video3");
  std::ofstream(host / "video2");
  std::ofstream(host / "video0");
  std::ofstream(host / "video-control");
  std::ofstream(host / "media0");

  const std::vector expected {
    host / "v4l/by-id/card-video-index0",
    host / "v4l/by-id/card-video-index1",
    native / "v4l/by-path/native-card",
    host / "v4l/by-path/host-card",
    native / "console-video",
    native / "video3",
    host / "video0",
    host / "video2",
  };
  EXPECT_EQ(platf::console::testing::video_candidates(native, host), expected);
}

/** @brief Keep saved device identities when a deployment exposes the same node through its host mount. */
TEST_F(ConsoleMediaSelectionTest, ResolvesLegacyPathsWithoutGuessingCustomDeviceMappings) {
  using platf::console::testing::host_video_fallback;
  EXPECT_EQ(host_video_fallback("/dev/v4l/by-id/capture-video-index0"), "/dev/console-host/v4l/by-id/capture-video-index0");
  EXPECT_EQ(host_video_fallback("/dev/v4l/by-path/pci-card"), "/dev/console-host/v4l/by-path/pci-card");
  EXPECT_EQ(host_video_fallback("/dev/video31"), "/dev/console-host/video31");
  EXPECT_TRUE(host_video_fallback("/dev/video12x").empty());
  EXPECT_TRUE(host_video_fallback("/dev/console-video").empty());
  EXPECT_TRUE(host_video_fallback("/dev/v4l/by-id/..").empty());
  EXPECT_TRUE(host_video_fallback("/dev/v4l/by-path/other/capture-video-index0").empty());
}

/** @brief Store mounted video and stable ALSA device selections exactly across restarts. */
TEST_F(ConsoleMediaSelectionTest, KeepsPersistentMountedVideoAndAlsaSelections) {
  using namespace platf::console;
  const auto saved = save_media_selection(path, "/dev/console-host/v4l/by-id/card-video-index1", "by-path:pci-0000:00:1f.3,DEV=2");
  set_media_selection({}, {});
  load_media_selection(path);
  EXPECT_EQ(media_selection()->video, saved->video);
  EXPECT_EQ(media_selection()->audio, saved->audio);
}
#endif
