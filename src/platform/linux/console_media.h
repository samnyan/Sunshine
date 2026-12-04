/**
 * @file src/platform/linux/console_media.h
 * @brief Select independent Console video and audio capture devices.
 */
#pragma once

#include "console_v4l2_modes.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace platf::console {
  /** @brief Immutable device selection observed by the active capture threads. */
  struct media_selection_t {
    std::string video;  ///< V4L2 device path, or empty for the Dashboard.
    std::string audio;  ///< ALSA capture PCM name, or empty for silence.
    std::uint64_t video_revision {};  ///< Changes when the selected video device changes.
    std::uint64_t audio_revision {};  ///< Changes when the selected PCM changes.
    video_mode_t mode;  ///< Requested input and capture format on the selected node.
  };

  /**
   * @brief Read and validate user-supplied V4L2 mode settings.
   * @param json Settings object.
   * @return Validated mode.
   */
  video_mode_t parse_video_mode(const nlohmann::json &json);

  /**
   * @brief Check the syntax of a capture device path before opening it.
   * @param video Path, or empty for Dashboard.
   * @return Whether the path is valid.
   */
  bool valid_video_path(const std::string &video);

  /**
   * @brief Read the current selection without locking the capture threads during disk I/O.
   * @return Immutable selection shared by the readers.
   */
  std::shared_ptr<const media_selection_t> media_selection();

  /**
   * @brief Publish a selection to the running capture threads.
   * @param video V4L2 path or empty for the Dashboard.
   * @param audio ALSA PCM name or empty for silence.
   * @param mode Requested capture mode.
   */
  void set_media_selection(std::string video, std::string audio, const video_mode_t &mode = {});

  /**
   * @brief Load the saved selection, using deployment defaults at first startup.
   * @param path JSON settings path below the Sunshine configuration directory.
   */
  void load_media_selection(const std::filesystem::path &path);

  /**
   * @brief Persist changed fields and publish them after the file has been replaced.
   * @param path JSON settings path below the Sunshine configuration directory.
   * @param video New V4L2 path, or no value to keep the current selection.
   * @param audio New ALSA capture PCM, or no value to keep the current selection.
   * @param mode Mode on the selected video device, or no value to retain its settings.
   * @param expected_video Reject the video edit if another client selected a different node.
   * @param expected_mode Reject the video edit if another client saved a different mode.
   * @return The effective selection saved by this call.
   */
  std::shared_ptr<const media_selection_t> save_media_selection(const std::filesystem::path &path, const std::optional<std::string> &video, const std::optional<std::string> &audio, const std::optional<video_mode_t> &mode = {}, const std::optional<std::string> &expected_video = {}, const std::optional<video_mode_t> &expected_mode = {});
}  // namespace platf::console
