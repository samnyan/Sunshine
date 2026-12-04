/**
 * @file src/platform/linux/console_v4l2_modes.cpp
 * @brief Discover V4L2 input modes and publish the current Console capture state.
 */

#include "console_v4l2_modes.h"

#include "console_v4l2.h"

#include <algorithm>
#include <cerrno>
#include <linux/videodev2.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sys/ioctl.h>

namespace platf::console {
  namespace {
    using nlohmann::json;

    constexpr auto capture_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;  ///< Single-plane capture format namespace.
    constexpr unsigned max_inputs = 64;  ///< Maximum input indexes probed per capability request.
    constexpr unsigned max_formats = 128;  ///< Maximum format indexes probed per device.
    constexpr unsigned max_sizes = 32;  ///< Maximum size indexes probed per format.
    constexpr unsigned max_intervals = 64;  ///< Maximum intervals in a targeted format and size query.
    constexpr unsigned max_summary_intervals = 8;  ///< Maximum embedded intervals per discrete size.
    constexpr int max_size_queries = 512;  ///< Shared budget for size queries in the summary.
    constexpr int max_summary_intervals_per_format = 24;  ///< Keep one format's detail from exhausting the summary.
    constexpr int max_capture_axis = 8192;  ///< Maximum width or height accepted by the input converter.

    /** @brief The last status published by the most recent Console capture feed. */
    struct runtime_t {
      std::uint64_t owner {};  ///< Generation of the most recent status publisher.
      v4l2::state_e state = v4l2::state_e::idle;  ///< Capture state.
      std::string path;  ///< Current capture node.
      video_mode_t requested;  ///< User-provided mode.
      std::optional<video_mode_t> actual;  ///< Driver-reported capture mode.
      std::string error;  ///< Current failure description.
      std::uint64_t route_generation {};  ///< Profile for which these parameters were observed.
      std::optional<double> delivered_fps;  ///< Fresh source frames observed at the Canvas, when measured.
      std::optional<v4l2::dequeue_sample_t> sample;  ///< Driver queue sample from the current feed.
    };

    std::mutex runtime_mutex;  ///< Synchronizes snapshots between capture and API threads.
    std::uint64_t next_owner {};  ///< Last assigned publisher generation.
    runtime_t runtime;  ///< Runtime status visible to the Web UI.

    /**
     * @brief Read the bounded, possibly unterminated string returned in a V4L2 structure.
     * @param value Array returned by the kernel.
     * @return Null-terminated copy of the value.
     */
    template<std::size_t Size>
    std::string driver_string(const unsigned char (&value)[Size]) {
      return {value, std::find(value, value + Size, 0)};
    }

    /**
     * @brief Return the current capture state as an API value.
     * @param state Current capture state.
     * @return Stable string identifier.
     */
    const char *state_name(v4l2::state_e state) {
      using enum v4l2::state_e;
      switch (state) {
        case idle:
          return "idle";
        case opening:
          return "opening";
        case streaming:
          return "streaming";
        case no_signal:
          return "no_signal";
        case open_failed:
          return "open_failed";
      }
      return "idle";
    }

    /**
     * @brief Validate raw input dimensions before converting them to kernel values.
     * @param width Horizontal capture resolution.
     * @param height Vertical capture resolution.
     * @return Whether both dimensions fit the input converter's range.
     */
    bool valid_capture_size(int width, int height) {
      return width > 0 && width <= max_capture_axis && height > 0 && height <= max_capture_axis;
    }

    /**
     * @brief Encode a V4L2 frame interval without rounding it to an integer rate.
     * @param interval Kernel frame interval in seconds per frame.
     * @return Interval numerator and denominator.
     */
    json fraction_json(const v4l2_fract &interval) {
      return {{"num", interval.numerator}, {"den", interval.denominator}};
    }

    /**
     * @brief Return bounded interval options for a precise format and size.
     * @param fd Open video device.
     * @param format Pixel format FourCC.
     * @param width Capture width in pixels.
     * @param height Capture height in pixels.
     * @param limit Maximum number of intervals to probe.
     * @param budget Remaining ioctl allowance shared across the whole request.
     * @param truncated Set when either bound is reached.
     * @return Array of discrete, continuous or stepwise intervals.
     */
    json frame_intervals(int fd, std::uint32_t format, std::uint32_t width, std::uint32_t height, unsigned limit, int &budget, bool &truncated) {
      auto result = json::array();
      for (unsigned index = 0; index < limit && budget > 0; ++index) {
        --budget;
        v4l2_frmivalenum interval {};
        interval.index = index;
        interval.pixel_format = format;
        interval.width = width;
        interval.height = height;
        if (v4l2::capture_ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &interval) < 0) {
          return result;
        }
        if (interval.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
          if (interval.discrete.numerator && interval.discrete.denominator) {
            auto entry = fraction_json(interval.discrete);
            entry["type"] = "discrete";
            result.emplace_back(std::move(entry));
          }
          continue;
        }
        if (interval.type == V4L2_FRMIVAL_TYPE_CONTINUOUS || interval.type == V4L2_FRMIVAL_TYPE_STEPWISE) {
          result.push_back({
            {"type", interval.type == V4L2_FRMIVAL_TYPE_CONTINUOUS ? "continuous" : "stepwise"},
            {"min", fraction_json(interval.stepwise.min)},
            {"max", fraction_json(interval.stepwise.max)},
            {"step", fraction_json(interval.stepwise.step)},
          });
        }
        return result;
      }
      truncated = true;
      return result;
    }

    /**
     * @brief Enumerate the sizes advertised for a selected format.
     * @param fd Open capture device.
     * @param format Pixel format FourCC.
     * @param budget Remaining size ioctl allowance.
     * @param include_intervals Add interval summaries for supported formats.
     * @param truncated Set when a size or interval query reaches its bound.
     * @return Array of discrete or ranged frame sizes.
     */
    json frame_sizes(int fd, std::uint32_t format, int &budget, bool include_intervals, bool &truncated) {
      auto result = json::array();
      int interval_budget = max_summary_intervals_per_format;
      for (unsigned index = 0; index < max_sizes && budget > 0; ++index) {
        --budget;
        v4l2_frmsizeenum size {};
        size.index = index;
        size.pixel_format = format;
        if (v4l2::capture_ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) < 0) {
          return result;
        }
        if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
          const auto [width, height] = size.discrete;
          auto intervals = include_intervals ? frame_intervals(fd, format, width, height, max_summary_intervals, interval_budget, truncated) : json::array();
          result.push_back({{"type", "discrete"}, {"width", width}, {"height", height}, {"intervals", std::move(intervals)}});
          continue;
        }
        if (size.type == V4L2_FRMSIZE_TYPE_CONTINUOUS || size.type == V4L2_FRMSIZE_TYPE_STEPWISE) {
          const auto &range = size.stepwise;
          result.push_back({
            {"type", size.type == V4L2_FRMSIZE_TYPE_CONTINUOUS ? "continuous" : "stepwise"},
            {"min_width", range.min_width},
            {"max_width", range.max_width},
            {"step_width", range.step_width},
            {"min_height", range.min_height},
            {"max_height", range.max_height},
            {"step_height", range.step_height},
            {"intervals", json::array()},
          });
        }
        return result;
      }
      truncated = true;
      return result;
    }
  }  // namespace

  bool valid_video_mode(const video_mode_t &mode) {
    return (!mode.input || *mode.input >= 0) && (mode.format.empty() || v4l2::format_id(mode.format) != 0) &&
           ((mode.width == 0 && mode.height == 0) || valid_capture_size(mode.width, mode.height)) &&
           ((mode.fps_num == 0 && mode.fps_den == 0) || (mode.fps_num > 0 && mode.fps_den > 0));
  }

  nlohmann::json video_mode_json(const video_mode_t &mode) {
    return {
      {"input", mode.input ? json(*mode.input) : json(nullptr)},
      {"format", mode.format},
      {"width", mode.width},
      {"height", mode.height},
      {"fps_num", mode.fps_num},
      {"fps_den", mode.fps_den},
    };
  }

  nlohmann::json video_status() {
    const std::lock_guard lock {runtime_mutex};
    return {
      {"state", state_name(runtime.state)},
      {"path", runtime.path},
      {"requested", video_mode_json(runtime.requested)},
      {"actual", runtime.actual ? video_mode_json(*runtime.actual) : json(nullptr)},
      {"route_generation", runtime.route_generation},
      {"delivered_fps", runtime.delivered_fps ? json(*runtime.delivered_fps) : json(nullptr)},
      {"dequeue_max_age_ms", runtime.sample && runtime.sample->age_ms ? json(*runtime.sample->age_ms) : json(nullptr)},
      {"dequeue_skipped", runtime.sample ? json(runtime.sample->skipped) : json(nullptr)},
      {"error", runtime.error.empty() ? json(nullptr) : json(runtime.error)},
    };
  }

  namespace v4l2 {
    int capture_ioctl(int fd, unsigned long request, void *argument) {
      int result;
      do {
        result = ioctl(fd, request, argument);
      } while (result < 0 && errno == EINTR);
      return result;
    }

    std::uint32_t format_id(std::string_view format) {
      if (format.size() != 4 || std::ranges::any_of(format, [](unsigned char byte) {
            return byte < 32 || byte > 126;
          })) {
        return 0;
      }
      return v4l2_fourcc(format[0], format[1], format[2], format[3]);
    }

    std::string format_name(std::uint32_t fourcc) {
      return {static_cast<char>(fourcc & 0xff), static_cast<char>((fourcc >> 8) & 0xff), static_cast<char>((fourcc >> 16) & 0xff), static_cast<char>((fourcc >> 24) & 0x7f)};
    }

    std::vector<format_t> formats(int fd, bool &truncated) {
      std::vector<format_t> result;
      for (unsigned index = 0; index < max_formats; ++index) {
        v4l2_fmtdesc format {};
        format.index = index;
        format.type = capture_type;
        if (capture_ioctl(fd, VIDIOC_ENUM_FMT, &format) < 0) {
          return result;
        }
        result.push_back({format.pixelformat, driver_string(format.description)});
      }
      truncated = true;
      return result;
    }

    bool matches_mode(const video_mode_t &requested, const video_mode_t &actual) {
      const bool rate_matches = !requested.fps_num || (actual.fps_num && actual.fps_den &&
                                                       static_cast<std::int64_t>(requested.fps_num) * actual.fps_den == static_cast<std::int64_t>(actual.fps_num) * requested.fps_den);
      return (!requested.input || requested.input == actual.input) && (requested.format.empty() || requested.format == actual.format) &&
             (!requested.width || (requested.width == actual.width && requested.height == actual.height)) && rate_matches;
    }

    bool reports_signal_loss(std::uint32_t status) {
      constexpr auto lost_signal = V4L2_IN_ST_NO_POWER | V4L2_IN_ST_NO_SIGNAL | V4L2_IN_ST_NO_H_LOCK | V4L2_IN_ST_NO_V_LOCK | V4L2_IN_ST_NO_SYNC;
      return (status & lost_signal) != 0;
    }

    nlohmann::json query_modes(int fd, const std::string &path, std::optional<int> input, const std::string &format, int width, int height) {
      json result {
        {"path", path},
        {"current_input", nullptr},
        {"queried_input", nullptr},
        {"inputs", json::array()},
        {"preferred_formats", json::array()},
        {"formats", json::array()},
        {"intervals", json::array()},
        {"signal", nullptr},
        {"error", nullptr},
        {"truncated", false},
      };
      for (const auto fourcc : preferred_video_formats()) {
        result["preferred_formats"].push_back(format_name(fourcc));
      }
      if (fd < 0) {
        result["error"] = "Unable to open a V4L2 capture node";
        return result;
      }
      int current_input = -1;
      if (capture_ioctl(fd, VIDIOC_G_INPUT, &current_input) == 0 && current_input >= 0) {
        result["current_input"] = current_input;
      }
      bool truncated = false;
      for (unsigned index = 0; index < max_inputs; ++index) {
        v4l2_input entry {};
        entry.index = index;
        if (capture_ioctl(fd, VIDIOC_ENUMINPUT, &entry) < 0) {
          break;
        }
        result["inputs"].push_back({{"index", index}, {"name", driver_string(entry.name)}, {"type", entry.type}, {"status", entry.status}});
        if (current_input >= 0 && index == static_cast<unsigned>(current_input)) {
          const bool no_signal = reports_signal_loss(entry.status);
          auto &signal = result["signal"];
          signal = {
            {"input", current_input},
            {"status", entry.status},
            {"no_signal", no_signal},
            {"width", nullptr},
            {"height", nullptr},
            {"interlaced", nullptr},
          };
          v4l2_dv_timings timings {};
          if (!no_signal && (entry.capabilities & V4L2_IN_CAP_DV_TIMINGS) && capture_ioctl(fd, VIDIOC_QUERY_DV_TIMINGS, &timings) == 0 && timings.type == V4L2_DV_BT_656_1120) {
            signal["width"] = static_cast<std::uint32_t>(timings.bt.width);
            signal["height"] = static_cast<std::uint32_t>(timings.bt.height);
            signal["interlaced"] = timings.bt.interlaced != 0;
          }
        }
        truncated |= index == max_inputs - 1;
      }
      if (input && current_input != *input) {
        result["error"] = "Only the current input can be queried without changing the device";
        result["truncated"] = truncated;
        return result;
      }
      result["queried_input"] = result["current_input"];

      const auto fourcc = format_id(format);
      const bool wants_intervals = !format.empty() || width || height;
      if (wants_intervals && (!fourcc || !valid_capture_size(width, height))) {
        result["error"] = "Enter a FourCC and valid capture dimensions to query frame intervals";
        return result;
      }
      if (wants_intervals) {
        int budget = max_intervals;
        result["intervals"] = frame_intervals(fd, fourcc, width, height, max_intervals, budget, truncated);
      } else {
        auto advertised = formats(fd, truncated);
        std::ranges::stable_partition(advertised, [](const auto &entry) {
          return supported_video_format(entry.fourcc);
        });
        int budget = max_size_queries;
        for (const auto &entry : advertised) {
          const bool supported = supported_video_format(entry.fourcc);
          result["formats"].push_back({
            {"format", format_name(entry.fourcc)},
            {"description", entry.description},
            {"supported", supported},
            {"sizes", frame_sizes(fd, entry.fourcc, budget, supported, truncated)},
          });
        }
      }
      result["truncated"] = truncated;
      return result;
    }

    std::uint64_t new_status_owner() {
      const std::lock_guard lock {runtime_mutex};
      return ++next_owner;
    }

    void publish_status(std::uint64_t owner, state_e state, const std::string &path, const video_mode_t &requested, const std::optional<video_mode_t> &actual, std::string_view error, std::optional<double> delivered_fps, std::uint64_t route_generation, std::optional<dequeue_sample_t> sample) {
      const std::lock_guard lock {runtime_mutex};
      if (owner >= runtime.owner) {
        runtime = {owner, state, path, requested, actual, std::string(error), route_generation, delivered_fps, sample};
      }
    }
  }  // namespace v4l2
}  // namespace platf::console
