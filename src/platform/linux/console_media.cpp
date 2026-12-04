/**
 * @file src/platform/linux/console_media.cpp
 * @brief Store the Console capture device choices for live switching and restart.
 */
#include "console_media.h"

#include "console_alsa.h"
#include "console_v4l2.h"
#include "src/console/settings.h"
#include "src/logging.h"

#include <atomic>
#include <fstream>
#include <limits>
#include <lizardbyte/common/env.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <numeric>
#include <stdexcept>

namespace platf::console {
  namespace {
    std::atomic<std::shared_ptr<const media_selection_t>> current {std::make_shared<media_selection_t>()};  ///< Published capture settings.
    std::mutex writer;  ///< Serializes disk replacement and revisions across HTTP clients.

    /**
     * @brief Read a bounded settings integer without truncating floating point or large unsigned values.
     * @param json Settings object.
     * @param key Setting name.
     * @param max Maximum value.
     * @return Setting value, or zero if absent.
     */
    int mode_integer(const nlohmann::json &json, const char *key, int max) {
      const auto it = json.find(key);
      if (it == json.end()) {
        return 0;
      }
      if (!it->is_number_integer() || (!it->is_number_unsigned() && it->get<std::int64_t>() < 0) || it->get<std::uint64_t>() > static_cast<std::uint64_t>(max)) {
        throw std::invalid_argument(std::string("Invalid capture mode field: ") + key);
      }
      return it->get<int>();
    }

    /**
     * @brief Validate device identifiers and advance the revisions of changed sources.
     * @param video V4L2 character device path.
     * @param audio ALSA PCM name.
     * @param mode Requested V4L2 settings.
     * @return Selection ready to publish.
     */
    std::shared_ptr<const media_selection_t> next_selection(const std::string &video, const std::string &audio, const video_mode_t &mode) {
      if (!valid_video_path(video)) {
        throw std::invalid_argument("Expected an absolute capture device path under /dev");
      }
      if (!valid_audio_input(audio)) {
        throw std::invalid_argument("Expected an ALSA input name such as plughw:CARD=USB,DEV=0");
      }
      const auto old = current.load();
      const bool changed = old->video != video || old->mode != mode;
      return std::make_shared<media_selection_t>(video, audio, old->video_revision + changed, old->audio_revision + (old->audio != audio), mode);
    }
  }  // namespace

  bool valid_video_path(const std::string &video) {
    const std::filesystem::path path(video);
    return video.empty() || (video.starts_with("/dev/") && path.lexically_normal() == path && !path.filename().empty() && video.size() <= 4095 && video.find_first_of("\r\n\0", 0, 3) == std::string::npos);
  }

  video_mode_t parse_video_mode(const nlohmann::json &json) {
    if (!json.is_object()) {
      throw std::invalid_argument("Expected a capture mode object");
    }
    video_mode_t mode;
    if (json.contains("input") && !json.at("input").is_null()) {
      mode.input = mode_integer(json, "input", std::numeric_limits<int>::max());
    }
    mode.format = json.value("format", std::string {});
    if (!mode.format.empty() && !supported_video_format(v4l2::format_id(mode.format))) {
      throw std::invalid_argument("Unsupported video capture format");
    }
    mode.width = mode_integer(json, "width", 8192);
    mode.height = mode_integer(json, "height", 8192);
    mode.fps_num = mode_integer(json, "fps_num", std::numeric_limits<int>::max());
    mode.fps_den = mode_integer(json, "fps_den", std::numeric_limits<int>::max());
    if (!valid_video_mode(mode)) {
      throw std::invalid_argument("Invalid capture dimensions or frame rate");
    }
    if (mode.fps_num) {
      const auto divisor = std::gcd(mode.fps_num, mode.fps_den);
      mode.fps_num /= divisor;
      mode.fps_den /= divisor;
    }
    return mode;
  }

  std::shared_ptr<const media_selection_t> media_selection() {
    return current.load();
  }

  void set_media_selection(std::string video, std::string audio, const video_mode_t &mode) {
    const std::lock_guard lock {writer};
    current.store(next_selection(video, audio, mode));
  }

  void load_media_selection(const std::filesystem::path &path) {
    try {
      if (std::filesystem::exists(path)) {
        std::ifstream file(path);
        const auto json = nlohmann::json::parse(file);
        if (json.at("schema_version") != 1) {
          throw std::invalid_argument("Unsupported Console media settings version");
        }
        set_media_selection(json.at("video").get<std::string>(), json.at("audio").get<std::string>(), parse_video_mode(json.value("mode", nlohmann::json::object())));
      } else {
        set_media_selection(lizardbyte::common::get_env("SUNSHINE_CONSOLE_VIDEO_DEVICE"), lizardbyte::common::get_env("SUNSHINE_CONSOLE_AUDIO_DEVICE"));
      }
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "Unable to load Console inputs: " << e.what();
    }
  }

  std::shared_ptr<const media_selection_t> save_media_selection(const std::filesystem::path &path, const std::optional<std::string> &video, const std::optional<std::string> &audio, const std::optional<video_mode_t> &mode, const std::optional<std::string> &expected_video, const std::optional<video_mode_t> &expected_mode) {
    const std::lock_guard lock {writer};
    const auto old = current.load();
    if (expected_video && *expected_video != old->video) {
      throw std::invalid_argument("Video device changed. Refresh inputs and try again");
    }
    if (expected_mode && *expected_mode != old->mode) {
      throw std::invalid_argument("Capture mode changed. Refresh inputs and try again");
    }
    const auto device = video.value_or(old->video);
    const auto requested = mode.value_or(device == old->video ? old->mode : video_mode_t {});
    if (device.empty() && requested != video_mode_t {}) {
      throw std::invalid_argument("Select a video device before choosing its capture mode");
    }
    const auto next = next_selection(device, audio.value_or(old->audio), requested);
    const nlohmann::json json {{"schema_version", 1}, {"video", next->video}, {"audio", next->audio}, {"mode", video_mode_json(next->mode)}};
    ::console::write_private_settings(path, json);
    current.store(next);
    return next;
  }
}  // namespace platf::console
