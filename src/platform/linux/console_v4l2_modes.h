/**
 * @file src/platform/linux/console_v4l2_modes.h
 * @brief Console capture mode, V4L2 capabilities and runtime reporting.
 */
#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace platf::console {
  /** @brief Requested or negotiated video mode. Unset fields request automatic selection. */
  struct video_mode_t {
    std::optional<int> input;  ///< V4L2 input index or the current hardware input.
    std::string format;  ///< FourCC byte string or automatic format.
    int width {};  ///< Capture width in pixels, zero for automatic.
    int height {};  ///< Capture height in pixels, zero for automatic.
    int fps_num {};  ///< Frame rate numerator, zero for automatic or unreported.
    int fps_den {};  ///< Frame rate denominator, zero for automatic or unreported.

    bool operator==(const video_mode_t &) const = default;
  };

  /**
   * @brief Validate the structure of an automatic or explicit capture mode.
   * @param mode Capture mode to validate.
   * @return True when provided fields can be represented by the capture backend.
   */
  bool valid_video_mode(const video_mode_t &mode);

  /**
   * @brief Serialize a requested or negotiated video mode.
   * @param mode Capture settings.
   * @return JSON object with the input, FourCC, dimensions and FPS fraction.
   */
  nlohmann::json video_mode_json(const video_mode_t &mode);

  /**
   * @brief Query a capture node without changing its input or stream configuration.
   * @param path V4L2 capture node.
   * @param input Input to query, or the driver's current input by default.
   * @param format FourCC for an optional detailed frame interval query.
   * @param width Capture width for the detailed query.
   * @param height Capture height for the detailed query.
   * @return Inputs, advertised formats, sizes, intervals, and the supported automatic format order, even if probing fails.
   */
  nlohmann::json video_modes(const std::string &path, std::optional<int> input = {}, const std::string &format = {}, int width = 0, int height = 0);

  /**
   * @brief Snapshot the capture state last published by the active video feed.
   * @return Runtime state, requested and negotiated modes, and any current error.
   */
  nlohmann::json video_status();

  namespace v4l2 {
    /** @brief Dequeue observations for a single read or its reporting window. */
    struct dequeue_sample_t {
      unsigned skipped {};  ///< Number of older complete buffers returned to the driver.
      std::optional<double> age_ms;  ///< Maximum monotonic driver timestamp to dequeue interval in milliseconds.
    };
    /** @brief Device format returned by the V4L2 format enumerator. */
    struct format_t {
      std::uint32_t fourcc;  ///< Kernel FourCC identifier.
      std::string description;  ///< Device-reported human-readable format name.
    };

    /**
     * @brief Run a V4L2 ioctl and retry on interruption.
     * @param fd Open capture device.
     * @param request Linux ioctl request.
     * @param argument Request data.
     * @return Ioctl result.
     */
    int capture_ioctl(int fd, unsigned long request, void *argument);

    /**
     * @brief Convert V4L2 FourCC bytes to a string for use in the Web UI.
     * @param fourcc Linux FourCC value.
     * @return Four bytes in V4L2 order.
     */
    std::string format_name(std::uint32_t fourcc);

    /**
     * @brief Convert a validated FourCC string into a V4L2 format identifier.
     * @param format Four ASCII bytes in V4L2 order.
     * @return The packed FourCC or zero for an invalid string.
     */
    std::uint32_t format_id(std::string_view format);

    /**
     * @brief Enumerate single-plane formats for the device's current input.
     * @param fd Open capture device.
     * @param truncated Set if the enumeration reaches its bound.
     * @return Advertised formats in driver order.
     */
    std::vector<format_t> formats(int fd, bool &truncated);

    /**
     * @brief Determine whether the driver confirmed each explicitly requested setting.
     * @param requested The explicit fields to check.
     * @param actual The mode returned by the device.
     * @return True if each explicit field matches, including equivalent frame rate fractions.
     */
    bool matches_mode(const video_mode_t &requested, const video_mode_t &actual);

    /**
     * @brief Check whether a V4L2 input reports loss of signal or synchronization.
     * @param status Driver-reported input status flags.
     * @return True if the driver considers the signal unusable.
     */
    bool reports_signal_loss(std::uint32_t status);

    /**
     * @brief Build read-only mode capabilities from an already validated capture descriptor.
     * @param fd Open capture device, or -1 for an inaccessible device.
     * @param path Capture node for the response.
     * @param input Input whose capabilities are requested.
     * @param format Optional FourCC to query for exact frame intervals.
     * @param width Width for the exact interval query.
     * @param height Height for the exact interval query.
     * @return JSON describing the current node and capabilities.
     */
    nlohmann::json query_modes(int fd, const std::string &path, std::optional<int> input, const std::string &format, int width, int height);

    /** @brief Runtime state of the Console video capture loop. */
    enum class state_e {
      idle,  ///< No source is selected or no stream is running.
      opening,  ///< Opening the source or waiting for a first frame.
      streaming,  ///< The device delivered a usable frame.
      no_signal,  ///< Input lost lock or failed to deliver a frame in time.
      open_failed  ///< The device failed to open, configure or continue streaming.
    };

    /**
     * @brief Reserve a status publisher for a new video feed.
     * @return Generation used to prevent one feed from clearing another feed's status.
     */
    std::uint64_t new_status_owner();

    /**
     * @brief Publish the result of opening or reading the current capture device.
     * @param owner Status publisher generation.
     * @param state Current device state.
     * @param path Selected capture node.
     * @param requested User-provided capture mode.
     * @param actual Negotiated mode, when available.
     * @param error Current capture error, or empty on success.
     * @param route_generation Profile generation that requested this mode.
     * @param delivered_fps Fresh capture frames supplied to the Canvas per second over the last sample window.
     * @param sample Driver dequeue measurements for the delivered-frame reporting window, when available.
     */
    void publish_status(std::uint64_t owner, state_e state, const std::string &path, const video_mode_t &requested, const std::optional<video_mode_t> &actual, std::string_view error = {}, std::optional<double> delivered_fps = {}, std::uint64_t route_generation = 0, std::optional<dequeue_sample_t> sample = {});
  }  // namespace v4l2
}  // namespace platf::console
