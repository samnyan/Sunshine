/**
 * @file tests/unit/platform/linux/test_console_profiles.cpp
 * @brief Cover route switching, source selection, persistence and recovery.
 */
#include "../../../tests_common.h"

#ifdef SUNSHINE_ENABLE_CONSOLE
  #include "src/config.h"
  #include "src/console/host_manager.h"
  #include "src/console/profiles.h"
  #include "src/console/remote_media.h"
  #include "src/process.h"
  #include "src/rtsp.h"
  #include "src/uuid.h"
  #include "src/video.h"

  #include <algorithm>
  #include <fstream>
  #include <limits>
  #include <nlohmann/json.hpp>
  #include <thread>

namespace {
  /** @brief Run the real profile worker against a temporary catalog. */
  class ConsoleProfilesTest: public testing::Test {
  protected:
    std::filesystem::path path = std::filesystem::temp_directory_path() / uuid_util::uuid_t::generate().string() / "profiles.json";  ///< Test settings.

    void SetUp() override {
      std::filesystem::create_directory(path.parent_path());
      console::start_profiles(path);
    }

    void TearDown() override {
      console::stop_profiles();
      std::filesystem::remove_all(path.parent_path());
    }

    /** @brief Wait for the worker to publish or fail within the test deadline. */
    bool ready() const {
      return wait_for([](const auto &status) {
        return status.at("switching") == false;
      });
    }

    /** @brief Wait for a requested transition step without holding locks in the profile worker. */
    template<class Predicate>
    bool wait_for(Predicate match) const {
      for (int i = 0; i < 200; ++i) {
        if (match(console::profile_status())) {
          return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      return false;
    }
  };
}  // namespace

/** @brief Repeated activation keeps the current route both while applying and after it is ready. */
TEST_F(ConsoleProfilesTest, AppliesAndPersistsLiveCaptureQualityOnTheExistingStream) {
  using nlohmann::json;
  using namespace platf::console::v4l2;
  const std::string path = "/dev/video20";
  const auto id = console::profile_command({{"action", "save"}, {"name", "HDMI"}, {"video", path}}).at("id");
  const json activate {{"action", "activate"}, {"id", id}};
  console::profile_command(activate);
  ASSERT_TRUE(ready());
  const auto previous = console::active_route();
  const auto revision = console::profile_status().at("revision");
  console::profile_command(activate);
  EXPECT_EQ(console::active_route(), previous);
  EXPECT_EQ(console::profile_status().at("revision"), revision);

  console::set_remote_media_downstream(true);
  const auto downstream = util::fail_guard([] {
    console::set_remote_media_downstream(false);
  });
  const auto owner = new_status_owner();
  publish_status(owner, state_e::streaming, path, {}, {}, {}, {}, previous->generation);
  const json mode {{"format", "YUYV"}, {"width", 1280}, {"height", 720}, {"fps_num", 60}, {"fps_den", 1}};
  const auto accepted = console::profile_command({{"action", "save"}, {"id", id}, {"name", "HDMI"}, {"video", path}, {"mode", mode}});
  ASSERT_EQ(accepted.at("pending"), true);
  ASSERT_TRUE(wait_for([](const auto &status) {
    return status.at("stage") == "opening_capture";
  }));
  EXPECT_EQ(console::profile_menu()->stage, console::profile_stage_e::opening_capture);
  EXPECT_EQ(console::profile_menu()->selected_id, id.get<std::string>());
  EXPECT_EQ(console::profile_menu()->active_id, id.get<std::string>());
  const auto candidate = console::active_route();
  EXPECT_EQ(candidate->id, previous->id);
  EXPECT_EQ(candidate->generation, previous->generation + 1);
  EXPECT_EQ(console::profile_status().at("profiles").at(0).at("mode").at("width"), 0);
  console::profile_command(activate);
  EXPECT_EQ(console::active_route(), candidate);
  EXPECT_EQ(console::profile_status().at("revision"), accepted.at("revision"));
  EXPECT_EQ(console::profile_status().at("switching"), true);
  publish_status(owner, state_e::streaming, path, candidate->media.mode, candidate->media.mode, {}, {}, candidate->generation);
  ASSERT_TRUE(ready());
  EXPECT_EQ(console::profile_status().at("stage"), "ready");
  EXPECT_EQ(console::profile_status().at("downstream_connected"), true);
  EXPECT_EQ(console::profile_status().at("generation"), candidate->generation);
  std::ifstream settings(this->path);
  EXPECT_EQ(json::parse(settings).at("profiles").at(0).at("mode").at("width"), 1280);
}

/** @brief A failed mode change restores the prior device settings and reports the driver failure. */
TEST_F(ConsoleProfilesTest, RollsBackAFailedLiveCaptureMode) {
  using namespace platf::console::v4l2;
  const std::string device = "/dev/video21";
  const auto id = console::profile_command({{"action", "save"}, {"name", "HDMI"}, {"video", device}}).at("id");
  console::profile_command({{"action", "activate"}, {"id", id}});
  ASSERT_TRUE(ready());
  const auto previous = console::active_route();
  console::set_remote_media_downstream(true);
  const auto downstream = util::fail_guard([] {
    console::set_remote_media_downstream(false);
  });
  console::profile_command({{"action", "save"}, {"id", id}, {"name", "HDMI"}, {"video", device}, {"mode", {{"format", "YUYV"}}}});
  ASSERT_TRUE(wait_for([](const auto &status) {
    return status.at("stage") == "opening_capture";
  }));
  const auto candidate = console::active_route();
  publish_status(new_status_owner(), state_e::open_failed, device, candidate->media.mode, {}, "Driver rejected YUYV", {}, candidate->generation);
  ASSERT_TRUE(ready());
  const auto result = console::profile_status();
  EXPECT_EQ(result.at("stage"), "failed");
  EXPECT_EQ(result.at("error"), "Driver rejected YUYV");
  EXPECT_EQ(result.at("edit_failed"), true);
  EXPECT_EQ(result.at("selected"), id);
  EXPECT_EQ(result.at("active"), id);
  EXPECT_EQ(result.at("downstream_connected"), true);
  EXPECT_EQ(console::active_route()->media.mode, previous->media.mode);
  EXPECT_GT(console::active_route()->generation, candidate->generation);
  EXPECT_EQ(result.at("profiles").at(0).at("mode").at("format"), "");
}

/** @brief An unavailable profile leaves the Dashboard live and can be corrected by editing the failed selection. */
TEST_F(ConsoleProfilesTest, RecoversTheFailedSelectedProfileFromTheDashboard) {
  using namespace platf::console::v4l2;
  const std::string missing = "/dev/video23";
  const std::string working = "/dev/video24";
  const auto id = console::profile_command({{"action", "save"}, {"name", "HDMI"}, {"video", missing}}).at("id");
  console::set_remote_media_downstream(true);
  const auto downstream = util::fail_guard([] {
    console::set_remote_media_downstream(false);
  });
  const auto opening = [](const auto &status) {
    return status.at("stage") == "opening_capture";
  };
  const auto owner = new_status_owner();
  console::profile_command({{"action", "activate"}, {"id", id}});
  ASSERT_TRUE(wait_for(opening));
  const auto failed_generation = console::active_route()->generation;
  publish_status(owner, state_e::open_failed, missing, {}, {}, "Capture device missing", {}, failed_generation);
  ASSERT_TRUE(ready());
  auto result = console::profile_status();
  EXPECT_EQ(result.at("active"), "");
  EXPECT_EQ(result.at("selected"), id);
  EXPECT_EQ(result.at("stage"), "failed");
  EXPECT_EQ(result.at("error"), "Capture device missing");
  EXPECT_FALSE(console::active_route()->manual);
  EXPECT_GT(console::active_route()->generation, failed_generation);

  const auto rejected = console::profile_command({{"action", "save"}, {"id", id}, {"name", "HDMI"}, {"video", missing}, {"mode", {{"format", "YUYV"}}}});
  ASSERT_EQ(rejected.at("pending"), true);
  ASSERT_TRUE(wait_for(opening));
  const auto candidate = console::active_route();
  publish_status(owner, state_e::open_failed, missing, candidate->media.mode, {}, "Capture device still missing", {}, candidate->generation);
  ASSERT_TRUE(ready());
  result = console::profile_status();
  EXPECT_EQ(result.at("active"), "");
  EXPECT_EQ(result.at("selected"), id);
  EXPECT_EQ(result.at("edit_failed"), true);
  EXPECT_EQ(result.at("profiles").at(0).at("mode").at("format"), "");

  const auto repaired = console::profile_command({{"action", "save"}, {"id", id}, {"name", "HDMI"}, {"video", working}});
  ASSERT_EQ(repaired.at("pending"), true);
  ASSERT_TRUE(wait_for(opening));
  publish_status(owner, state_e::streaming, working, {}, {}, {}, {}, console::active_route()->generation);
  ASSERT_TRUE(ready());
  result = console::profile_status();
  EXPECT_EQ(result.at("stage"), "ready");
  EXPECT_EQ(result.at("error"), "");
  EXPECT_EQ(result.at("active"), id);
  EXPECT_EQ(result.at("selected"), id);
  EXPECT_EQ(result.at("profiles").at(0).at("video"), working);
  EXPECT_EQ(result.at("downstream_connected"), true);
}

/** @brief Ignore delayed disconnects after another activation and duplicate releases of the same profile. */
TEST_F(ConsoleProfilesTest, DisconnectOnlyAffectsTheRequestedProfileRevision) {
  using nlohmann::json;
  const auto a = console::profile_command({{"action", "save"}, {"name", "A"}}).at("id");
  const auto b = console::profile_command({{"action", "save"}, {"name", "B"}}).at("id");
  console::profile_command({{"action", "activate"}, {"id", a}});
  ASSERT_TRUE(ready());
  const json first {{"action", "disconnect"}, {"id", a}, {"revision", console::profile_status().at("revision")}};
  console::profile_command({{"action", "activate"}, {"id", b}});
  ASSERT_TRUE(ready());
  console::profile_command(first);
  EXPECT_EQ(console::profile_status().at("active"), b);
  console::profile_command({{"action", "activate"}, {"id", a}});
  ASSERT_TRUE(ready());
  console::profile_command(first);
  EXPECT_EQ(console::profile_status().at("active"), a);
  const json current {{"action", "disconnect"}, {"id", a}, {"revision", console::profile_status().at("revision")}};
  console::profile_command(current);
  const auto dashboard = console::active_route();
  EXPECT_TRUE(dashboard->id.empty());
  EXPECT_FALSE(dashboard->manual);
  console::profile_command(current);
  EXPECT_EQ(console::active_route(), dashboard);
}

/** @brief Abandon a pending edit when another profile is selected before its first frame. */
TEST_F(ConsoleProfilesTest, DiscardsAStagedEditWhenActivationMovesToAnotherProfile) {
  using namespace platf::console::v4l2;
  const std::string device = "/dev/video22";
  const auto a = console::profile_command({{"action", "save"}, {"name", "A"}, {"video", device}}).at("id").get<std::string>();
  const auto b = console::profile_command({{"action", "save"}, {"name", "B"}}).at("id");
  console::profile_command({{"action", "activate"}, {"id", a}});
  ASSERT_TRUE(ready());
  console::set_remote_media_downstream(true);
  const auto downstream = util::fail_guard([] {
    console::set_remote_media_downstream(false);
  });
  console::profile_command({{"action", "save"}, {"id", a}, {"name", "Edited"}, {"video", device}, {"mode", {{"format", "YUYV"}}}});
  ASSERT_TRUE(wait_for([](const auto &status) {
    return status.at("stage") == "opening_capture";
  }));
  const auto candidate = console::active_route();
  console::profile_command({{"action", "activate"}, {"id", b}});
  publish_status(new_status_owner(), state_e::streaming, device, candidate->media.mode, candidate->media.mode, {}, {}, candidate->generation);
  ASSERT_TRUE(ready());
  EXPECT_EQ(console::profile_status().at("active"), b);
  const auto menu = console::profile_menu();
  const auto saved = std::ranges::find(menu->rows, a, &console::route_t::id);
  ASSERT_NE(saved, menu->rows.end());
  EXPECT_EQ(saved->name, "A");
  EXPECT_TRUE(saved->media.mode.format.empty());
}

/** @brief Report a prepared Console encoder until its owning session ends, including reinitialization. */
TEST_F(ConsoleProfilesTest, ReportsOnlyTheCurrentMoonlightEncoder) {
  const auto previous = std::exchange(config::video.capture, "console");
  auto restore = util::fail_guard([&] {
    config::video.capture = previous;
  });
  video::config_t config {};
  config.videoFormat = 1;
  config.width = 1920;
  config.height = 1080;
  config.framerate = 60;
  config.framerateX100 = 5994;
  EXPECT_TRUE(console::profile_status().at("output_encoder").is_null());
  auto first = console::observe_output_encoder(video::nvenc, config);
  const auto status = console::profile_status().at("output_encoder");
  EXPECT_EQ(status.at("backend"), "nvenc");
  EXPECT_EQ(status.at("codec"), "hevc_nvenc");
  EXPECT_EQ(status.at("width"), 1920);
  EXPECT_EQ(status.at("height"), 1080);
  EXPECT_EQ(status.at("fps_num"), 60000);
  EXPECT_EQ(status.at("fps_den"), 1001);
  auto next = console::observe_output_encoder(video::software, config);
  first.reset();
  EXPECT_EQ(console::profile_status().at("output_encoder").at("backend"), "software");
  next.reset();
  EXPECT_TRUE(console::profile_status().at("output_encoder").is_null());
  config::video.capture.clear();
  EXPECT_FALSE(console::observe_output_encoder(video::software, config));
}

TEST_F(ConsoleProfilesTest, SelectsLocalSourcesTogetherAndRestoresLastSelection) {
  const auto first = console::profile_command({{"action", "save"}, {"name", "HDMI"}, {"video", "/dev/video2"}, {"audio", "hw:CARD=USB"}}).at("id").get<std::string>();
  const auto second = console::profile_command({{"action", "save"}, {"name", "Line in"}, {"audio", "hw:CARD=PCH"}}).at("id").get<std::string>();
  ASSERT_EQ(console::profile_menu()->rows.size(), 2);
  console::profile_command({{"action", "activate"}, {"id", first}});
  ASSERT_TRUE(ready());
  const auto original = console::active_route();
  EXPECT_EQ(original->id, first);
  EXPECT_FALSE(original->manual);
  EXPECT_EQ(console::route_media(original)->video, "/dev/video2");
  EXPECT_EQ(console::route_media(original)->audio, "hw:CARD=USB");
  EXPECT_THROW(console::profile_command({{"action", "remove"}, {"id", first}}), std::invalid_argument);
  console::profile_command({{"action", "activate"}, {"id", second}});
  ASSERT_TRUE(ready());
  EXPECT_GT(console::active_route()->generation, original->generation);
  EXPECT_EQ(console::active_route()->media.audio, "hw:CARD=PCH");
  EXPECT_TRUE(console::active_route()->media.video.empty());
  console::stop_profiles();
  console::start_profiles(path);
  ASSERT_TRUE(ready());
  EXPECT_EQ(console::active_route()->id, second);
  console::profile_command({{"action", "activate"}, {"id", ""}});
  ASSERT_TRUE(ready());
  EXPECT_TRUE(console::active_route()->manual);
  console::profile_command({{"action", "remove"}, {"id", second}});
  EXPECT_EQ(console::profile_status().at("profiles").size(), 1);
}

TEST_F(ConsoleProfilesTest, InvalidSourceAndUnreadableCatalogRemainRecoverable) {
  EXPECT_THROW(console::profile_command({{"action", "save"}, {"name", "Bad"}, {"video", "/tmp/input"}}), std::invalid_argument);
  EXPECT_THROW(console::profile_command({{"action", "activate"}, {"id", "missing"}}), std::invalid_argument);
  console::stop_profiles();
  std::ofstream(path) << "invalid";
  console::start_profiles(path);
  EXPECT_FALSE(console::profile_status().at("error").get<std::string>().empty());
  EXPECT_THROW(console::profile_command({{"action", "save"}, {"name", "HDMI"}}), std::invalid_argument);
  EXPECT_EQ(std::filesystem::file_size(path), 7);
}

/** @brief Opening the Dashboard discards pending profile activation and clears saved selection. */
TEST_F(ConsoleProfilesTest, DashboardClearsThePendingProfileSelection) {
  const auto id = console::profile_command({{"action", "save"}, {"name", "HDMI"}, {"video", "/dev/video2"}}).at("id").get<std::string>();
  console::profile_command({{"action", "activate"}, {"id", id}});
  console::profile_command({{"action", "dashboard"}});
  ASSERT_TRUE(ready());
  EXPECT_TRUE(console::active_route()->id.empty());
  EXPECT_FALSE(console::active_route()->manual);
  EXPECT_TRUE(console::route_media(console::active_route())->video.empty());
  EXPECT_EQ(console::profile_status().at("selected"), "");

  console::stop_profiles();
  console::start_profiles(path);
  ASSERT_TRUE(ready());
  EXPECT_TRUE(console::active_route()->id.empty());
  EXPECT_TRUE(console::active_route()->manual);
}

/** @brief Check the activation revision before dispatching any host command. */
TEST(ConsoleProfiles, SkipsHostCommandsFromSupersededSwitches) {
  bool checked = false;
  const auto is_current = [&] {
    checked = true;
    return false;
  };
  EXPECT_THROW(console::host_command(nlohmann::json::object(), is_current), std::invalid_argument);
  EXPECT_TRUE(checked);
}

TEST_F(ConsoleProfilesTest, MoonlightAppUsesItsSavedSourcesAndProtectsProfileReferences) {
  const auto apps = path.parent_path() / "console-apps.json";
  const auto old_apps = std::exchange(config::stream.file_apps, apps.string());
  const auto old_capture = std::exchange(config::video.capture, "console");
  auto restore_config = util::fail_guard([&] {
    config::stream.file_apps = old_apps;
    config::video.capture = old_capture;
  });
  const auto id = console::profile_command({{"action", "save"}, {"name", "Camera"}, {"video", "/dev/video2"}, {"audio", "hw:CARD=USB"}}).at("id").get<std::string>();
  const nlohmann::json catalog = {{"env", nlohmann::json::object()}, {"apps", {{{"name", "Camera"}, {"console-profile", id}, {"cmd", "/missing-command"}}, {{"name", "Desktop"}}, {{"name", "Missing profile"}, {"console-profile", "missing"}}}}};
  std::ofstream(apps) << catalog.dump();
  EXPECT_THROW(console::profile_command({{"action", "remove"}, {"id", id}}), std::invalid_argument);
  auto manager = proc::parse(apps.string());
  ASSERT_TRUE(manager);
  const auto &shortcuts = manager->get_apps();
  ASSERT_EQ(shortcuts.size(), 3);
  const auto app_id = std::stoi(shortcuts.front().id);
  EXPECT_EQ(manager->execute(app_id, {}), 0);
  ASSERT_TRUE(ready());
  EXPECT_EQ(manager->running(), app_id);
  EXPECT_EQ(console::active_route()->id, id);
  EXPECT_EQ(console::active_route()->media.audio, "hw:CARD=USB");
  EXPECT_FALSE(console::active_route()->control_host);
  manager->terminate();
  EXPECT_EQ(manager->execute(std::stoi(shortcuts.back().id), {}), 400);
  EXPECT_EQ(manager->running(), 0);
  EXPECT_EQ(console::active_route()->id, id);
  ASSERT_EQ(manager->execute(std::stoi(shortcuts[1].id), std::make_shared<rtsp_stream::launch_session_t>()), 0);
  ASSERT_TRUE(ready());
  console::resume_profile();
  EXPECT_TRUE(console::active_route()->id.empty());
  EXPECT_FALSE(console::active_route()->manual);
  EXPECT_TRUE(console::route_media(console::active_route())->video.empty());
  manager->terminate();
}

TEST_F(ConsoleProfilesTest, QualityDefaultsAndCustomRequestsSurviveReload) {
  const nlohmann::json request {{"action", "save"}, {"name", "Capture"}, {"mode_default", true}, {"audio_rate", 44100}, {"remote_quality", {{"height", 720}, {"fps", 30}, {"bitrate_kbps", 8000}, {"codec", "h264"}}}};
  console::profile_command(request);
  console::stop_profiles();
  console::start_profiles(path);
  const auto row = console::profile_status().at("profiles").at(0);
  EXPECT_EQ(row.at("audio_rate"), 44100);
  EXPECT_EQ(row.at("remote_quality"), request.at("remote_quality"));
  EXPECT_TRUE(row.at("mode_default").get<bool>());
  auto invalid = request;
  invalid["remote_quality"]["height"] = 2160;
  EXPECT_THROW(console::profile_command(invalid), std::invalid_argument);
  invalid = request;
  invalid["audio_rate"] = 42;
  EXPECT_THROW(console::profile_command(invalid), std::invalid_argument);
}

/** @brief Reject audio capture rates that would become valid only after narrowing. */
TEST_F(ConsoleProfilesTest, RequiresAnExactSupportedAudioRate) {
  using nlohmann::json;
  constexpr std::uint64_t wrapped_rate = (std::uint64_t {1} << 32) + 44100;
  auto request = json {{"action", "save"}, {"name", "Capture"}};
  for (const auto &rate : {json(44100.5), json(wrapped_rate), json(-44100), json(true), json(nullptr)}) {
    SCOPED_TRACE(rate.dump());
    request["audio_rate"] = rate;
    EXPECT_THROW(console::profile_command(request), std::invalid_argument);
  }
  EXPECT_TRUE(console::profile_status().at("profiles").empty());
}

/** @brief Validate Remote Play quality as integers before converting to native settings. */
TEST(ConsoleProfiles, RequiresExactRemotePlayQualityIntegers) {
  using nlohmann::json;
  constexpr auto wrap = std::uint64_t {1} << 32;
  EXPECT_EQ(console::parse_remote_quality(json::object()), console::remote_quality_t {});
  EXPECT_EQ(console::parse_remote_quality({{"height", 360}, {"fps", 30}, {"bitrate_kbps", 1000}}), (console::remote_quality_t {360, 30, 1000}));
  EXPECT_EQ(console::parse_remote_quality({{"height", 540}, {"fps", 60}, {"bitrate_kbps", 100000}}), (console::remote_quality_t {540, 60, 100000}));
  EXPECT_THROW(console::parse_remote_quality(json::array()), std::invalid_argument);
  EXPECT_THROW(console::parse_remote_quality({{"codec", "av1"}}), std::invalid_argument);
  EXPECT_THROW(console::parse_remote_quality({{"codec", nullptr}}), std::invalid_argument);
  for (const auto &quality : {
         json {{"height", 720.5}},
         json {{"height", wrap + 720}},
         json {{"fps", 30.5}},
         json {{"fps", wrap + 30}},
         json {{"fps", 120}},
         json {{"bitrate_kbps", 8000.5}},
         json {{"bitrate_kbps", wrap + 8000}},
         json {{"bitrate_kbps", std::numeric_limits<std::uint64_t>::max()}},
         json {{"bitrate_kbps", 999}},
         json {{"bitrate_kbps", 100001}},
       }) {
    SCOPED_TRACE(quality.dump());
    EXPECT_THROW(console::parse_remote_quality(quality), std::invalid_argument);
  }
}
#endif
