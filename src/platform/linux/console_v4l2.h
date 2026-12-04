/**
 * @file src/platform/linux/console_v4l2.h
 * @brief System-memory video capture for the Linux Console Canvas.
 */
#pragma once

// standard includes
#include "console_v4l2_modes.h"
#include "src/video_colorspace.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

struct v4l2_pix_format;
struct v4l2_format;

namespace platf::console {
  using bgr0_pixel_t = std::array<std::uint8_t, 4>;  ///< One BGR0 pixel in byte order.
  using video_pixels_t = std::vector<bgr0_pixel_t>;  ///< Contiguous Canvas pixel storage.

  /** @brief Own a progressive NV12 frame from HDMI capture or the Remote Play decoder. */
  struct nv12_frame_t {
    int width {};  ///< Luma plane width.
    int height {};  ///< Luma plane height.
    int stride {};  ///< Bytes between rows in each plane.
    video::sunshine_colorspace_t colorspace {};  ///< Colorimetry reported by V4L2.
    std::vector<std::uint8_t> bytes;  ///< Luma followed by UV, with scaler padding at the end.

    /**
     * @brief Convert to BGR0 once for consumers with different output requirements.
     * @return A reference to the converted Canvas, or null if it could not be converted.
     */
    std::shared_ptr<video_pixels_t> bgr0() const;

  private:
    mutable std::mutex mutex_;  ///< Serializes lazy conversion across concurrent encoders.
    mutable std::shared_ptr<video_pixels_t> bgr0_;  ///< Converted Canvas retained with the frame.
  };

  /**
   * @brief Rectangle occupied by the fitted source within the Canvas.
   */
  struct canvas_rect_t {
    int left;  ///< Horizontal offset in pixels.
    int top;  ///< Vertical offset in pixels.
    int width;  ///< Fitted width in pixels.
    int height;  ///< Fitted height in pixels.
  };

  /**
   * @brief Check that Canvas dimensions fit the per-frame memory and stride limits.
   *
   * @param width Negotiated width in pixels.
   * @param height Negotiated height in pixels.
   * @return True if both dimensions are positive and the BGR0 frame fits the limits.
   */
  bool valid_canvas_size(int width, int height);

  /**
   * @brief Fit a source into the Canvas while preserving its aspect ratio.
   *
   * @param source_width Positive source width in pixels.
   * @param source_height Positive source height in pixels.
   * @param canvas_width Validated Canvas width in pixels.
   * @param canvas_height Validated Canvas height in pixels.
   * @return Centered rectangle within the Canvas.
   */
  canvas_rect_t fit_in_canvas(int source_width, int source_height, int canvas_width, int canvas_height);

  /**
   * @brief Result of a nonblocking capture read.
   */
  enum class video_read_e {
    frame,  ///< A new complete frame is available.
    pending,  ///< No complete frame is ready yet.
    source_changed,  ///< The receiver detected new timings and its buffers must be renegotiated.
    no_signal,  ///< The device reports that its input has lost its signal or lock.
    disconnected  ///< The capture device must be reopened.
  };

  /**
   * @brief Captured pixels and the read result.
   */
  struct video_frame_t {
    video_read_e status = video_read_e::pending;  ///< Capture read outcome.
    std::shared_ptr<video_pixels_t> pixels;  ///< Canvas pixels on a successful read.
    std::shared_ptr<const nv12_frame_t> nv12 {};  ///< Native NV12 Canvas on a compatible read.
    std::optional<v4l2::dequeue_sample_t> dequeue {};  ///< Present only for frames received from a V4L2 driver.

    /** @brief Return whether the result contains a Canvas frame. */
    explicit operator bool() const {
      return pixels || nv12;
    }
  };

  /**
   * @brief Read frames from a Console video capture device.
   */
  class video_capture_t {
  public:
    virtual ~video_capture_t() = default;

    /**
     * @brief Return the newest available frame without waiting for the device.
     *
     * @return Read result and, when available, a frame converted to the Canvas dimensions.
     */
    virtual video_frame_t read() = 0;

    /**
     * @brief Read the newest frame and allow a streaming device to wait for readiness.
     * @param deadline Latest monotonic time to wait for the device.
     * @return Read result, or pending when the deadline passes without a frame.
     */
    virtual video_frame_t read_until(std::chrono::steady_clock::time_point deadline) {
      return read();
    }

    /**
     * @brief Permit native NV12 frames whose source colorimetry matches the primary consumer.
     * @param colorspace Output colorimetry requested by the primary encoder.
     */
    virtual void prefer_nv12(const video::sunshine_colorspace_t &colorspace) {
    }
  };

  /** @brief Result of opening a video device, including negotiated settings and diagnostic details. */
  struct video_open_result_t {
    std::unique_ptr<video_capture_t> capture;  ///< Open capture device, if started.
    std::optional<video_mode_t> actual {};  ///< Actual capture mode, if configured successfully.
    std::string error {};  ///< Failure to open or configure the device.
    bool no_signal {};  ///< Whether the device reports no signal while opening failed.

    /** @brief Return whether the capture device was successfully opened. */
    explicit operator bool() const {
      return static_cast<bool>(capture);
    }
  };

  using open_video_capture_t = std::function<video_open_result_t(const std::string &, int, int, int, const video_mode_t &)>;  ///< Creates a capture device for a path, Canvas requirements, and explicit mode.

  /**
   * @brief Check whether the Console converter accepts a single-plane V4L2 pixel format.
   * @param fourcc V4L2 FourCC identifier.
   * @return True if a matching converter is available.
   */
  bool supported_video_format(std::uint32_t fourcc);

  /**
   * @brief Get the format preference among modes that satisfy the capture requirements.
   * @return Supported FourCC identifiers in preference order.
   */
  std::span<const std::uint32_t> preferred_video_formats();

  /**
   * @brief Open a single-plane V4L2 capture device and start MMAP streaming.
   *
   * @param path Path of the V4L2 capture node.
   * @param width Canvas width in pixels.
   * @param height Canvas height in pixels.
   * @param framerate Requested capture frames per second.
   * @param mode Explicit capture parameters to honor exactly, when set.
   * @return Active capture device and driver mode, or an error describing the failure.
   */
  video_open_result_t open_v4l2_capture(const std::string &path, int width, int height, int framerate, const video_mode_t &mode = {});

  /**
   * @brief Enumerate accessible streaming capture nodes in the native and mounted host device trees.
   *
   * @return Device paths and card names, preferring by-id and by-path aliases with one entry per physical node.
   */
  std::vector<std::pair<std::string, std::string>> list_video_inputs();

  /**
   * @brief Keep the latest valid frame and retry an unavailable capture device at a fixed interval.
   */
  class video_feed_t {
  public:
    /**
     * @brief Set the device and output requirements for the current stream.
     *
     * @param path Path of the capture device, empty for a Dashboard-only stream.
     * @param width Canvas width in pixels.
     * @param height Canvas height in pixels.
     * @param framerate Desired number of captured frames per second.
     * @param open_capture Capture device factory.
     * @param colorspace Optional encoder colorimetry used to enable native NV12.
     */
    video_feed_t(std::string path, int width, int height, int framerate, open_video_capture_t open_capture, std::optional<video::sunshine_colorspace_t> colorspace = std::nullopt);

    /** @brief Clear the runtime status when this capture feed ends. */
    ~video_feed_t();

    /**
     * @brief Switch to a newly selected device and drop frames from the previous one.
     *
     * @param path Path of the new device, empty to turn off external video.
     * @param mode Capture parameters or automatic defaults.
     * @param route_generation Profile generation selecting this source.
     * @param keep_picture Retain the last same-input picture briefly during a live mode edit.
     */
    void set_device(std::string path, video_mode_t mode = {}, std::uint64_t route_generation = 0, bool keep_picture = false);

    /** @brief Get a display-only picture during a same-input restart, expiring it after one second. */
    video_frame_t transition_picture(std::chrono::steady_clock::time_point now);

    /** @brief Return the most recent capture state observed on the capture thread. */
    v4l2::state_e state() const {
      return reported_state_;
    }

    /** @brief Return the diagnostic belonging to the current capture state. */
    const std::string &error() const {
      return error_;
    }

    /**
     * @brief Check capture once and return the most recent frame while the source is live.
     *
     * @param now Current monotonic time for loss detection and retry scheduling.
     * @return Current video pixels, or nullptr while the Dashboard should be shown.
     */
    std::shared_ptr<video_pixels_t> update(std::chrono::steady_clock::time_point now);

    /**
     * @brief Check whether the live device's frame rate is close enough to phase-align with the Canvas.
     * @return True after the first frame at the requested frame rate or its fractional equivalent.
     */
    bool aligns_to_source() const;

    /**
     * @brief Check capture once and return its current native or converted Canvas frame.
     * @param now Current monotonic time for loss detection and retry scheduling.
     * @param deadline Optional deadline to wait until on a live source with a matching frame rate.
     * @return The current video frame, or an empty frame while the Dashboard is visible.
     */
    video_frame_t update_frame(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point deadline = {});

  private:
    /**
     * @brief Report a new observable status for the current capture selection.
     * @param state Capture state.
     * @param error Description for failures or signal loss.
     */
    void report(v4l2::state_e state, std::string_view error = {});

    std::string path_;  ///< Capture device path.
    video_mode_t mode_;  ///< User-provided capture mode.
    int width_;  ///< Output frame width.
    int height_;  ///< Output frame height.
    int framerate_;  ///< Requested capture rate.
    open_video_capture_t open_capture_;  ///< Factory used to open the device.
    std::optional<video::sunshine_colorspace_t> colorspace_;  ///< Primary consumer colorimetry for native frames.
    std::unique_ptr<video_capture_t> capture_;  ///< Current capture device, if open.
    std::optional<video_mode_t> actual_mode_;  ///< Driver-reported mode last negotiated for this selection.
    video_frame_t frame_ {};  ///< Last frame returned by the active capture device.
    std::chrono::steady_clock::time_point retry_at_ = std::chrono::steady_clock::time_point::min();  ///< Earliest next open attempt.
    std::chrono::steady_clock::time_point last_frame_;  ///< Last frame received, or the time the device was opened.
    std::chrono::steady_clock::time_point sample_start_;  ///< Start of the delivered-frame measurement window.
    unsigned int sample_frames_ {};  ///< Newly captured frames in this window, excluding repeated frames.
    std::optional<v4l2::dequeue_sample_t> dequeue_window_;  ///< Total skipped buffers and highest observed age in the current reporting window.
    bool reported_open_failure_ {};  ///< Suppress repeated warnings while the same device is unavailable.
    std::uint64_t route_generation_ {};  ///< Route to which negotiated mode and frame rate belong.
    std::uint64_t owner_ {};  ///< Generation of this feed's status publication.
    v4l2::state_e reported_state_ = v4l2::state_e::idle;  ///< Last published capture state.
    std::string error_;  ///< Last diagnostic from this feed, retained across an unchanged device selection.
    video_frame_t previous_picture_;  ///< Display fallback only while reopening the same source.
    std::chrono::steady_clock::time_point picture_expires_ {};  ///< End of the hold period for the original frame.
  };

#ifdef SUNSHINE_TESTS
  namespace testing {
    /**
     * @brief Verify the compatibility path used for a missing Linux capture node.
     * @param path Previously saved or manually entered device path.
     * @return Equivalent mounted host path, or an empty path when the identity is unknown.
     */
    std::filesystem::path host_video_fallback(const std::filesystem::path &path);

    /**
     * @brief Verify discovery ordering against controlled native and host directory trees.
     * @param local Native device directory.
     * @param host Mounted host device directory.
     * @return Candidate paths in preference order.
     */
    std::vector<std::filesystem::path> video_candidates(const std::filesystem::path &local, const std::filesystem::path &host);

    /**
     * @brief Normalize capture composition through an ioctl supplied by a test.
     * @param format Device format to validate after the request.
     * @param ioctl Function that implements the V4L2 selection requests.
     * @return True if a full frame can be read.
     */
    bool normalize_capture_compose(v4l2_format &format, const std::function<int(unsigned long, void *)> &ioctl);

    /**
     * @brief Interpret the selected V4L2 input's signal status.
     *
     * @param status Status flags returned by VIDIOC_ENUMINPUT.
     * @return True when the driver reports loss of power, signal, or synchronization.
     */
    bool reports_signal_loss(std::uint32_t status);

    /**
     * @brief Convert synthetic V4L2 buffer contents through the production layout and color conversion code.
     *
     * @param format V4L2 fourcc.
     * @param width Source width.
     * @param height Source height.
     * @param stride Source row stride, including padding.
     * @param bytes Raw mapped buffer.
     * @param bytes_used Number of bytes filled by the capture driver.
     * @param output_width Canvas width.
     * @param output_height Canvas height.
     * @return Converted Canvas pixels, or nullptr if the frame layout is invalid.
     */
    std::shared_ptr<video_pixels_t> convert_frame(std::uint32_t format, int width, int height, int stride, const std::vector<std::uint8_t> &bytes, std::size_t bytes_used, int output_width, int output_height);

    /**
     * @brief Convert an example capture buffer using driver-supplied format metadata.
     * @param format Negotiated V4L2 format and color metadata.
     * @param bytes Raw capture buffer.
     * @param bytes_used Bytes written to the buffer.
     * @param output_width Width of the Canvas.
     * @param output_height Height of the Canvas.
     * @return Converted output when the frame is valid.
     */
    std::shared_ptr<video_pixels_t> convert_frame(const v4l2_pix_format &format, const std::vector<std::uint8_t> &bytes, std::size_t bytes_used, int output_width, int output_height);

    /**
     * @brief Verify native V4L2 forwarding against a buffer without opening a device.
     * @param format Negotiated input format.
     * @param bytes Input buffer.
     * @param bytes_used Payload size reported by the driver.
     * @param output_width Canvas width.
     * @param output_height Canvas height.
     * @param colorspace Requested output colorimetry.
     * @return Owned native NV12 frame when all requirements match.
     */
    std::shared_ptr<nv12_frame_t> copy_native_nv12(const v4l2_pix_format &format, const std::vector<std::uint8_t> &bytes, std::size_t bytes_used, int output_width, int output_height, const video::sunshine_colorspace_t &colorspace);
  }  // namespace testing
#endif
}  // namespace platf::console
