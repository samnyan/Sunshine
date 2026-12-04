/**
 * @file src/platform/linux/console.cpp
 * @brief Draw and publish the Linux Console Dashboard as a system-memory video source.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>

// local includes
#include "console.h"
#include "console_media.h"
#include "console_v4l2.h"
#include "src/console/host_manager.h"
#include "src/console/profiles.h"
#include "src/console/remote_media.h"
#include "src/video.h"

namespace platf::console {
  namespace {
    using clock_t = std::chrono::steady_clock;  ///< Clock for frame pacing and timestamps.
    using pixel_t = bgr0_pixel_t;  ///< One BGR0 pixel in byte order.
    using pixels_t = video_pixels_t;  ///< Contiguous Canvas pixels.

    constexpr int dashboard_width = 1280;  ///< Width of the Dashboard layout.
    constexpr int dashboard_height = 720;  ///< Height of the Dashboard layout.

    constexpr pixel_t background {25, 21, 18, 0};  ///< Frame background.
    constexpr pixel_t panel {51, 43, 36, 0};  ///< Unfocused card background.
    constexpr pixel_t focused_panel {50, 67, 79, 0};  ///< Focused card background.
    constexpr pixel_t accent {111, 206, 250, 0};  ///< Focus indicator and action labels.
    constexpr pixel_t white {247, 244, 236, 0};  ///< Primary text.
    constexpr pixel_t secondary {193, 182, 165, 0};  ///< Secondary text.

    /**
     * @brief Navigation state copied by the renderer before drawing.
     */
    struct dashboard_state_t {
      bool manual_inputs {};  ///< Offer manual routing when a default input has been configured.
      bool controls_selected {};  ///< True when the Controls card has focus.
      bool details_open {};  ///< True when the focused card is open.
      bool dashboard_requested {};  ///< Keep the Dashboard open even while HDMI is available.
      bool video_selected {};  ///< An external video device is configured.
      bool video_available {};  ///< A complete frame from the current device is available.
      bool remote_video {};  ///< Remote Play supplies the selected video.
      v4l2::state_e capture_state {};  ///< Current input state, including loss while the encoder remains live.
      std::string capture_error;  ///< Driver diagnostic for the current input.
      std::string host_id, host_error;  ///< Last observed native session identity and diagnostic.
      ::console::host_session_state_e host_state {};  ///< Native connection state, independent of the selected profile.
      bool login_pin_required {};  ///< Whether the active connection is waiting for user input.
      std::string command_result;  ///< Progress or terminal result of the Dashboard host command being shown.
      std::shared_ptr<const ::console::profile_menu_t> profiles;  ///< Menu labels and switch status.
      std::size_t profile_index {}, command_index {};  ///< Profile and action selected with the D-pad.
      bool confirm_standby {};  ///< Require a second press before putting a console in Rest Mode.

      /**
       * @brief Report whether external video currently has focus.
       *
       * @return True while the user is viewing live video.
       */
      bool shows_video() const {
        return video_available && !dashboard_requested;
      }

      /**
       * @brief Record a fresh snapshot of the native host session.
       * @param host Current session observation.
       */
      void observe_host(const ::console::host_session_status_t &host) {
        host_id = host.host_id;
        host_state = host.state;
        host_error = host.error;
        login_pin_required = host.login_pin_required;
      }

      /**
       * @brief Display the sampled result only while the menu still refers to that operation.
       * @param operation ID of the sampled operation.
       * @param result Status label for that operation.
       */
      void observe_command(::console::host_operation_id_t operation, const std::string &result) {
        command_result = profiles->dashboard_operation == operation ? result : "";
      }

      /**
       * @brief Compare snapshots to decide whether to redraw.
       *
       * @param other Previous Dashboard snapshot.
       * @return True when the same card and page are visible.
       */
      bool operator==(const dashboard_state_t &other) const = default;
    };

    std::mutex dashboard_mutex;  ///< Protects Dashboard navigation state.
    dashboard_state_t dashboard;  ///< Current navigation state shared across streams.

    /**
     * @brief Copy the Dashboard state without holding the lock during rendering.
     *
     * @return Current Dashboard snapshot.
     */
    dashboard_state_t dashboard_snapshot() {
      const std::lock_guard lock {dashboard_mutex};
      return dashboard;
    }

    /**
     * @brief Publish current capture state and copy the Dashboard navigation state.
     *
     * @param selected Whether an external video device was selected.
     * @param available Whether a current video frame can be displayed.
     * @param remote Whether the current source is Remote Play.
     * @param choosing_source Desktop is waiting for an explicit source selection.
     * @param feed V4L2 feed supplying the current input diagnostics.
     * @param host Most recent native session observation, sampled outside the Dashboard lock.
     * @param operation ID of the host operation last observed by the capture thread.
     * @param result Progress of that operation.
     * @return Dashboard snapshot including the updated capture state.
     */
    dashboard_state_t update_video_state(bool selected, bool available, bool remote, bool choosing_source, const video_feed_t &feed, const ::console::host_session_status_t &host, ::console::host_operation_id_t operation, const std::string &result) {
      const std::lock_guard lock {dashboard_mutex};
      dashboard.video_selected = selected;
      dashboard.video_available = available;
      dashboard.remote_video = remote;
      dashboard.capture_state = feed.state();
      dashboard.capture_error = feed.error();
      dashboard.observe_host(host);
      const auto defaults = media_selection();
      dashboard.manual_inputs = choosing_source && (!defaults->video.empty() || !defaults->audio.empty());
      dashboard.profiles = ::console::profile_menu();
      dashboard.observe_command(operation, result);
      dashboard.profile_index = std::min(dashboard.profile_index, dashboard.profiles->rows.size());
      return dashboard;
    }

    /**
     * @brief Paint a rectangle inside the Dashboard layout.
     *
     * @param pixels Destination pixels.
     * @param x Left edge.
     * @param y Top edge.
     * @param width Rectangle width.
     * @param height Rectangle height.
     * @param color Pixel color.
     */
    void fill_rect(pixels_t &pixels, int x, int y, int width, int height, pixel_t color) {
      for (int row = y; row < y + height; ++row) {
        std::fill_n(pixels.begin() + row * dashboard_width + x, width, color);
      }
    }

    /**
     * @brief Draw uppercase Dashboard text using built-in five-by-seven pixel glyphs.
     *
     * @param pixels Destination pixels.
     * @param x Left edge of the first character.
     * @param y Top edge of the text.
     * @param scale Size of one glyph pixel on the Canvas.
     * @param color Text color.
     * @param text Uppercase label, with spaces and hyphens allowed.
     */
    void draw_text(pixels_t &pixels, int x, int y, int scale, pixel_t color, std::string_view text) {
      constexpr std::uint8_t alphabet[][7] {
        {14, 17, 17, 31, 17, 17, 17},  // A
        {30, 17, 17, 30, 17, 17, 30},  // B
        {14, 17, 16, 16, 16, 17, 14},  // C
        {30, 17, 17, 17, 17, 17, 30},  // D
        {31, 16, 16, 30, 16, 16, 31},  // E
        {31, 16, 16, 30, 16, 16, 16},  // F
        {14, 17, 16, 23, 17, 17, 15},  // G
        {17, 17, 17, 31, 17, 17, 17},  // H
        {14, 4, 4, 4, 4, 4, 14},  // I
        {7, 2, 2, 2, 18, 18, 12},  // J
        {17, 18, 20, 24, 20, 18, 17},  // K
        {16, 16, 16, 16, 16, 16, 31},  // L
        {17, 27, 21, 21, 17, 17, 17},  // M
        {17, 25, 21, 19, 17, 17, 17},  // N
        {14, 17, 17, 17, 17, 17, 14},  // O
        {30, 17, 17, 30, 16, 16, 16},  // P
        {14, 17, 17, 17, 21, 18, 13},  // Q
        {30, 17, 17, 30, 20, 18, 17},  // R
        {15, 16, 16, 14, 1, 1, 30},  // S
        {31, 4, 4, 4, 4, 4, 4},  // T
        {17, 17, 17, 17, 17, 17, 14},  // U
        {17, 17, 17, 17, 17, 10, 4},  // V
        {17, 17, 17, 21, 21, 27, 17},  // W
        {17, 17, 10, 4, 10, 17, 17},  // X
        {17, 17, 10, 4, 4, 4, 4},  // Y
        {31, 1, 2, 4, 8, 16, 31}  // Z
      };
      constexpr std::uint8_t hyphen[7] {0, 0, 0, 31, 0, 0, 0};
      constexpr std::uint8_t digits[][7] {
        {14, 17, 19, 21, 25, 17, 14},
        {4, 12, 4, 4, 4, 4, 14},
        {14, 17, 1, 2, 4, 8, 31},
        {30, 1, 1, 14, 1, 1, 30},
        {2, 6, 10, 18, 31, 2, 2},
        {31, 16, 16, 30, 1, 1, 30},
        {6, 8, 16, 30, 17, 17, 14},
        {31, 1, 2, 4, 8, 8, 8},
        {14, 17, 17, 14, 17, 17, 14},
        {14, 17, 17, 15, 1, 2, 12},
      };

      for (const char ch : text) {
        const auto *glyph = ch == '-' ? hyphen : (ch >= 'A' && ch <= 'Z' ? alphabet[ch - 'A'] : (ch >= '0' && ch <= '9' ? digits[ch - '0'] : nullptr));
        if (glyph) {
          for (int row = 0; row < 7; ++row) {
            for (int column = 0; column < 5; ++column) {
              if (glyph[row] & (1 << (4 - column))) {
                fill_rect(pixels, x + column * scale, y + row * scale, scale, scale, color);
              }
            }
          }
        }
        x += 6 * scale;
      }
    }

    /**
     * @brief Draw one Dashboard card and, if focused, its focus indicator.
     *
     * @param pixels Destination pixels.
     * @param x Left edge of the card.
     * @param focused Whether the card has controller focus.
     * @param title Card title.
     * @param description Status or action associated with the card.
     */
    void draw_card(pixels_t &pixels, int x, bool focused, std::string_view title, std::string_view description) {
      fill_rect(pixels, x, 235, 526, 260, focused ? focused_panel : panel);
      if (focused) {
        fill_rect(pixels, x, 235, 526, 5, accent);
      }
      draw_text(pixels, x + 34, 304, 5, white, title);
      draw_text(pixels, x + 34, 388, 3, secondary, description);
    }

    constexpr std::array profile_actions {"activate", "wake", "connect", "disconnect", "standby"};  ///< Actions in D-pad order.

    /** @brief Fit a user label to the built-in Dashboard font and column width. */
    std::string dashboard_label(std::string text, std::size_t limit) {
      text.resize(std::min(text.size(), limit));
      for (auto &c : text) {
        if (c >= 'a' && c <= 'z') {
          c -= 'a' - 'A';
        } else if (c == '_') {
          c = ' ';
        }
      }
      return text;
    }

    /** @brief Label a profile using the actual PS5 session and profile transition. */
    std::string_view profile_row_state(const ::console::route_t &row, const dashboard_state_t &state) {
      using stage = ::console::profile_stage_e;
      using session = ::console::host_session_state_e;
      if (row.id == state.profiles->selected_id) {
        switch (state.profiles->stage) {
          case stage::preparing:
            return "SWITCHING PROFILE";
          case stage::waking:
            return "WAKING PS5";
          case stage::waiting_for_host:
            return "WAITING FOR PS5";
          case stage::disconnecting:
            return "DISCONNECTING PS5";
          case stage::connecting:
            return state.login_pin_required && row.host_id == state.host_id ? "PS5 LOGIN PIN NEEDED" : "CONNECTING REMOTE PLAY";
          case stage::opening_capture:
            return row.remote_video ? "WAITING FOR VIDEO" : (!row.media.video.empty() ? "OPENING CAPTURE" : "WAITING FOR AUDIO");
          case stage::failed:
            return "SWITCH FAILED";
          default:
            break;
        }
      }
      if (!row.host_id.empty() && row.host_id == state.host_id) {
        if (state.login_pin_required) {
          return "PS5 LOGIN PIN NEEDED";
        }
        switch (state.host_state) {
          case session::connecting:
            return "PS5 CONNECTING";
          case session::reconnecting:
            return "PS5 RECONNECTING";
          case session::stopping:
            return "PS5 DISCONNECTING";
          case session::failed:
            return "PS5 CONNECTION FAILED";
          case session::connected:
            return "PS5 CONNECTED";
          default:
            break;
        }
      }
      if (!row.host_id.empty()) {
        return "PS5 DISCONNECTED";
      }
      return row.id == state.profiles->active_id ? "ACTIVE PROFILE" : "";
    }

    /** @brief Convert an accepted command's latest native result into a Dashboard label. */
    std::string command_progress(const std::optional<::console::host_operation_status_t> &operation) {
      using state = ::console::host_operation_state_e;
      if (!operation) {
        return "RESULT EXPIRED";
      }
      switch (operation->state) {
        case state::queued:
          return "QUEUED";
        case state::running:
          return "IN PROGRESS";
        case state::succeeded:
          return "COMPLETE";
        case state::canceled:
          return "CANCELED";
        case state::failed:
          return "FAILED - " + operation->error;
      }
      return {};
    }

    /** @brief Describe what is blocking the currently published source while the Canvas stays available. */
    std::string_view source_progress(const dashboard_state_t &state) {
      if (state.remote_video && !state.video_available) {
        return "WAITING FOR REMOTE PLAY VIDEO";
      }
      switch (state.capture_state) {
        case v4l2::state_e::opening:
          return "OPENING CAPTURE - WAITING FOR VIDEO";
        case v4l2::state_e::no_signal:
          return "NO HDMI SIGNAL - RETRYING";
        case v4l2::state_e::open_failed:
          return "CAPTURE FAILED - RETRYING";
        default:
          return {};
      }
    }

    /**
     * @brief Draw the Dashboard once at its layout size for the given navigation state.
     *
     * @param state State snapshot determining the focused card and visible page.
     * @return BGR0 pixels at the Dashboard layout dimensions.
     */
    std::shared_ptr<pixels_t> draw_dashboard(dashboard_state_t state) {
      auto pixels = std::make_shared<pixels_t>(dashboard_width * dashboard_height, background);
      draw_text(*pixels, 100, 112, 6, white, "SUNSHINE CONSOLE");
      if (state.profiles && (!state.profiles->rows.empty() || state.manual_inputs)) {
        const auto &rows = state.profiles->rows;
        const auto index = std::min(rows.size(), state.profile_index);
        const auto count = index < rows.size() && !rows[index].host_id.empty() ? profile_actions.size() : 1;
        const auto action = profile_actions[state.command_index % count];
        const auto start = index > 2 ? index - 2 : 0;
        for (auto i = start; i <= std::min(start + 3, rows.size()); ++i) {
          const int y = 210 + static_cast<int>(i - start) * 65;
          fill_rect(*pixels, 100, y, 1080, 55, i == index ? focused_panel : panel);
          const auto label = i == rows.size() ? "MANUAL INPUTS" : std::to_string(i + 1) + "  " + dashboard_label(rows[i].name, 29);
          draw_text(*pixels, 125, y + 15, 3, i == index ? accent : white, label);
          if (i < rows.size()) {
            draw_text(*pixels, 790, y + 19, 2, secondary, profile_row_state(rows[i], state));
          }
        }
        draw_text(*pixels, 100, 503, 4, white, state.confirm_standby ? "PRESS A AGAIN FOR REST MODE" : "A  " + dashboard_label(action, 14));
        draw_text(*pixels, 100, 570, 3, secondary, "UP DOWN  PROFILE   LEFT RIGHT  ACTION   B  VIDEO");
        const auto &menu = *state.profiles;
        auto message = menu.status;
        if (menu.dashboard_operation) {
          message = dashboard_label(message, 25) + "  " + state.command_result;
        } else if (!menu.target.empty() && menu.stage != ::console::profile_stage_e::ready && menu.stage != ::console::profile_stage_e::none) {
          if (message.empty()) {
            const auto target = std::ranges::find(rows, menu.selected_id, &::console::route_t::id);
            if (target != rows.end()) {
              message = profile_row_state(*target, state);
            }
          }
          message = dashboard_label(menu.target, 20) + "  " + message;
        }
        draw_text(*pixels, 100, 617, 3, accent, dashboard_label(message, 59));
        const auto progress = source_progress(state);
        if (!progress.empty()) {
          draw_text(*pixels, 100, 650, 2, white, progress);
        }
        std::string_view detail = state.capture_error;
        if (detail.empty() && index < rows.size() && !state.host_id.empty() && rows[index].host_id == state.host_id) {
          detail = state.host_error;
        }
        draw_text(*pixels, 100, 677, 2, secondary, dashboard_label(std::string {detail}, 88));
        return pixels;
      }
      const auto display_status = state.remote_video ? (state.video_available ? "REMOTE PLAY READY" : "WAITING FOR REMOTE PLAY") :
                                                       (state.video_available ? "HDMI READY" : (state.video_selected ? "WAITING FOR HDMI" : "NO VIDEO SOURCE"));
      if (!state.details_open) {
        draw_card(*pixels, 100, !state.controls_selected, "DISPLAY", display_status);
        draw_card(*pixels, 654, state.controls_selected, "CONTROLS", "CONTROLLER INPUT");
        draw_text(*pixels, 134, 449, 2, secondary, source_progress(state));
        draw_text(*pixels, 100, 591, 3, accent, "D-PAD MOVE");
        draw_text(*pixels, 370, 591, 3, accent, "A OPEN");
        if (state.video_available) {
          draw_text(*pixels, 570, 591, 3, accent, "B VIDEO");
        }
      } else {
        fill_rect(*pixels, 100, 235, 1080, 260, panel);
        fill_rect(*pixels, 100, 235, 1080, 5, accent);
        if (state.controls_selected) {
          draw_text(*pixels, 134, 288, 5, white, "CONTROLS");
          draw_text(*pixels, 134, 367, 3, secondary, "D-PAD MOVE   A OPEN   B BACK");
        } else {
          draw_text(*pixels, 134, 288, 5, white, "DISPLAY");
          draw_text(*pixels, 134, 367, 3, secondary, display_status);
          draw_text(*pixels, 134, 415, 3, secondary, "DASHBOARD ACTIVE");
        }
        draw_text(*pixels, 100, 591, 3, accent, "B BACK");
      }
      return pixels;
    }

    /**
     * @brief Scale the Dashboard layout to the negotiated Canvas while preserving its aspect ratio.
     *
     * @param state Navigation and capture state to render.
     * @param width Validated Canvas width.
     * @param height Validated Canvas height.
     * @return BGR0 pixels shared by frames with identical Dashboard content.
     */
    std::shared_ptr<pixels_t> render_dashboard(dashboard_state_t state, int width, int height) {
      auto source = draw_dashboard(state);
      if (width == dashboard_width && height == dashboard_height) {
        return source;
      }

      const auto fit = fit_in_canvas(dashboard_width, dashboard_height, width, height);
      auto pixels = std::make_shared<pixels_t>(static_cast<std::size_t>(width) * height);
      for (int y = 0; y < fit.height; ++y) {
        const auto *input = source->data() + (y * dashboard_height / fit.height) * dashboard_width;
        auto *output = pixels->data() + (fit.top + y) * width + fit.left;
        for (int x = 0; x < fit.width; ++x) {
          output[x] = input[x * dashboard_width / fit.width];
        }
      }
      return pixels;
    }

    /** @brief Keep the most recent Dashboard frame until its drawing inputs change. */
    class dashboard_frame_cache_t {
    public:
      /**
       * @brief Return the Dashboard pixels for the current Canvas frame.
       * @param state Navigation and status inputs to draw.
       * @param width Negotiated Canvas width for this cache.
       * @param height Negotiated Canvas height for this cache.
       * @return Drawn pixels, or the existing frame while the inputs match.
       */
      const std::shared_ptr<pixels_t> &render(const dashboard_state_t &state, int width, int height) {
        if (!pixels_ || state_ != state) {
          pixels_ = render_dashboard(state, width, height);
          state_ = state;
        }
        return pixels_;
      }

    private:
      dashboard_state_t state_;  ///< Inputs used to draw the cached frame.
      std::shared_ptr<pixels_t> pixels_;  ///< Most recent Dashboard frame.
    };

    /**
     * @brief Frame metadata and ownership of the current Canvas pixels.
     */
    class canvas_img_t: public img_t {
    public:
      std::optional<bool> hud;  ///< Requested source label for this frame.

      /**
       * @brief Initialize the image dimensions, stride, and pixel size.
       *
       * @param frame_width Validated Canvas width.
       * @param frame_height Validated Canvas height.
       */
      canvas_img_t(int frame_width, int frame_height) {
        width = frame_width;
        height = frame_height;
        pixel_pitch = sizeof(pixel_t);
        row_pitch = width * pixel_pitch;
      }

      /**
       * @brief Point the frame at rendered pixels without copying them.
       *
       * @param pixels Rendered pixel storage. Published pixels are read-only for the lifetime of the frame.
       */
      void set_pixels(const std::shared_ptr<pixels_t> &pixels) {
        nv12_.reset();
        pixels_ = pixels;
        data = pixels_->front().data();
        pixel_pitch = sizeof(pixel_t);
        row_pitch = width * pixel_pitch;
      }

      /**
       * @brief Keep the native NV12 frame alive without an intermediate BGR0 copy.
       * @param frame Native HDMI or Remote Play image to publish.
       */
      void set_nv12(const std::shared_ptr<const nv12_frame_t> &frame) {
        pixels_.reset();
        nv12_ = frame;
        data = const_cast<std::uint8_t *>(nv12_->bytes.data());
        pixel_pitch = 1;
        row_pitch = nv12_->stride;
      }

      /** @brief Return the native NV12 image owned by this Canvas frame. */
      const nv12_frame_t *native_nv12() const {
        return nv12_.get();
      }

    private:
      std::shared_ptr<pixels_t> pixels_;  ///< Owned BGR0 data for the Dashboard and converted sources.
      std::shared_ptr<const nv12_frame_t> nv12_;  ///< Owned native HDMI or Remote Play source data.
    };

    /**
     * @brief Sunshine capture source that combines live video and Dashboard frames.
     */
    class canvas_display_t: public display_t {
    public:
      /**
       * @brief Set the source dimensions and capture cadence.
       *
       * @param frame_width Negotiated Canvas width.
       * @param frame_height Negotiated Canvas height.
       * @param frame_interval Time between frames in the negotiated stream.
       * @param framerate Requested video capture frames per second.
       * @param open_capture Device factory for HDMI video.
       * @param colorspace Colorimetry of the consumer that opened the Canvas.
       */
      canvas_display_t(int frame_width, int frame_height, std::chrono::nanoseconds frame_interval, int framerate, open_video_capture_t open_capture, video::sunshine_colorspace_t colorspace):
          frame_interval_ {frame_interval},
          framerate_ {framerate},
          open_capture_ {std::move(open_capture)},
          colorspace_ {colorspace} {
        width = logical_width = env_width = env_logical_width = frame_width;
        height = logical_height = env_height = env_logical_height = frame_height;
      }

      /**
       * @brief Publish paced HDMI, Remote Play or Dashboard frames until capture stops.
       *
       * @param push Receives a frame referencing the current Canvas pixels.
       * @param pull Supplies a frame object from the video capture pool.
       * @param cursor Ignored because the Dashboard uses controller focus.
       * @return Capture result.
       */
      capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *cursor) override {
        dashboard_frame_cache_t dashboard_frames;
        video_feed_t video {{}, width, height, framerate_, open_capture_, colorspace_};
        std::optional<decltype(media_selection()->video_revision)> video_revision;
        std::optional<std::uint64_t> route_generation;
        std::string profile_id;
        ::console::host_session_status_t host;
        ::console::host_operation_id_t operation = 0;
        std::string command_result;
        clock_t::time_point next_host_check {};
        const auto reset_video_state = util::fail_guard([]() {
          const std::lock_guard lock {dashboard_mutex};
          dashboard.video_selected = false;
          dashboard.video_available = false;
          dashboard.manual_inputs = false;
          dashboard.remote_video = false;
          dashboard.capture_state = v4l2::state_e::idle;
          dashboard.capture_error.clear();
          dashboard.host_id.clear();
          dashboard.host_error.clear();
          dashboard.dashboard_requested = false;
        });
        auto next_frame = clock_t::now();

        while (true) {
          // Give the HDMI driver time to wake the Canvas around its usual tick.
          // A mismatched or missing source uses the normal fixed Canvas cadence.
          const auto alignment = video.aligns_to_source() ? std::min(frame_interval_ / 2, std::chrono::nanoseconds {std::chrono::milliseconds {16}}) : std::chrono::nanoseconds::zero();
          std::this_thread::sleep_until(next_frame - alignment);
          std::shared_ptr<img_t> image;
          if (!pull(image)) {
            return capture_e::ok;
          }

          auto *frame = dynamic_cast<canvas_img_t *>(image.get());
          if (!frame) {
            return capture_e::error;
          }

          const auto route = ::console::active_route();
          const auto selection = ::console::route_media(route);
          const auto defaults = route->mode_default ? media_selection() : selection;
          if (route_generation != route->generation || video_revision != defaults->video_revision) {
            if (route->remote_video) {
              video.set_device({}, {}, route->generation);
            } else {
              video.set_device(selection->video, route->mode_default && defaults->video != selection->video ? video_mode_t {} : defaults->mode, route->generation, !route->id.empty() && profile_id == route->id);
            }
            video_revision = defaults->video_revision;
            route_generation = route->generation;
            profile_id = route->id;
          }
          if (alignment != std::chrono::nanoseconds::zero() && !video.aligns_to_source()) {
            std::this_thread::sleep_until(next_frame);
          }
          auto source = route->remote_video ?
                          ::console::read_remote_video(route->host_id, route->generation, width, height) :
                          video.update_frame(clock_t::now(), next_frame + alignment);
          if (!source && !route->remote_video) {
            source = video.transition_picture(clock_t::now());
          }
          if (clock_t::now() >= next_host_check) {
            const auto menu = ::console::profile_menu();
            if (menu->dashboard_operation || std::ranges::any_of(menu->rows, [](const auto &row) {
                  return !row.host_id.empty();
                })) {
              auto [session, observed] = ::console::host_adapter().snapshot(menu->dashboard_operation);
              host = std::move(session);
              if (observed || operation != menu->dashboard_operation) {
                command_result = menu->dashboard_operation ? command_progress(observed) : "";
              }
            } else {
              host = {};
              command_result.clear();
            }
            operation = menu->dashboard_operation;
            next_host_check = clock_t::now() + std::chrono::milliseconds {250};
          }
          const auto state = update_video_state(route->remote_video || !selection->video.empty(), static_cast<bool>(source), route->remote_video, route->id.empty() && !route->manual, video, host, operation, command_result);
          if (state.shows_video()) {
            if (source.nv12) {
              frame->set_nv12(source.nv12);
            } else {
              frame->set_pixels(source.pixels);
            }
          } else {
            frame->set_pixels(dashboard_frames.render(state, width, height));
          }
          frame->hud = route->source_hud && state.shows_video() ? std::optional<bool>(route->remote_video) : std::nullopt;
          const auto now = clock_t::now();
          frame->frame_timestamp = now;
          if (!push(std::move(image), true)) {
            return capture_e::ok;
          }

          next_frame += frame_interval_;
          if (next_frame <= now) {
            next_frame = now + frame_interval_;
          }
        }
      }

      /**
       * @brief Allocate frame metadata for the capture pool.
       *
       * @return Frame object ready to reference Canvas pixels.
       */
      std::shared_ptr<img_t> alloc_img() override {
        return std::make_shared<canvas_img_t>(width, height);
      }

      /**
       * @brief Provide a complete Dashboard frame for encoder probing and stream startup.
       *
       * @param image Image previously allocated by this capture backend.
       * @return Zero on success or -1 for an incompatible image.
       */
      int dummy_img(img_t *image) override {
        auto *frame = dynamic_cast<canvas_img_t *>(image);
        if (!frame) {
          return -1;
        }
        auto state = dashboard_snapshot();
        const auto route = ::console::active_route();
        state.video_selected = route->remote_video || !::console::route_media(route)->video.empty();
        state.remote_video = route->remote_video;
        state.video_available = false;
        frame->hud.reset();
        frame->set_pixels(render_dashboard(state, width, height));
        return 0;
      }

      /**
       * @brief Select AVCodec's CPU converter and optional upload to the encoder's hardware frames.
       *
       * @param pix_fmt Chroma format selected by the encoder.
       * @return Base device with no custom conversion callback.
       */
      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
        return std::make_unique<avcodec_encode_device_t>();
      }

      /**
       * @brief Allow codec probing in SDR, matching the Console Canvas output.
       *
       * @param name Codec implementation being probed.
       * @param config Proposed encoding settings.
       * @return True for SDR configurations.
       */
      bool is_codec_supported(std::string_view name, const video::config_t &config) override {
        return !config.dynamicRange;
      }

    private:
      std::chrono::nanoseconds frame_interval_;  ///< Time between capture frames.
      int framerate_;  ///< Capture rate to request from the selected device.
      open_video_capture_t open_capture_;  ///< Device factory used by the capture loop.
      video::sunshine_colorspace_t colorspace_;  ///< Consumer colorimetry, used to allow native V4L2 frames.
    };

    /**
     * @brief Validate the Canvas dimensions and cadence before constructing a capture source.
     *
     * @param config Negotiated video settings.
     * @param open_capture Source factory used for the selected HDMI device.
     * @return Canvas display or nullptr when its dimensions or cadence are invalid.
     */
    std::shared_ptr<display_t> make_canvas_display(const video::config_t &config, open_video_capture_t open_capture) {
      if (!valid_canvas_size(config.width, config.height) || config.framerate <= 0) {
        return nullptr;
      }
      const auto interval = video::capture_frame_interval(config);
      if (interval <= std::chrono::nanoseconds::zero()) {
        return nullptr;
      }
      return std::make_shared<canvas_display_t>(config.width, config.height, interval, config.framerate, std::move(open_capture), video::colorspace_from_client_config(config, false));
    }
  }  // namespace

  void dashboard_action(dashboard_action_e action) {
    std::unique_lock lock {dashboard_mutex};
    if (dashboard.shows_video()) {
      if (action == dashboard_action_e::back) {
        dashboard.dashboard_requested = true;
        dashboard.details_open = false;
      }
      return;
    }

    if (const auto menu = ::console::profile_menu(); !menu->rows.empty() || dashboard.manual_inputs) {
      auto &index = dashboard.profile_index;
      auto &command = dashboard.command_index;
      index = std::min(index, menu->rows.size());
      const auto profile = index < menu->rows.size() ? menu->rows[index] : ::console::route_t {};
      const auto count = profile.host_id.empty() ? 1 : profile_actions.size();
      command %= count;
      if (action != dashboard_action_e::confirm) {
        dashboard.confirm_standby = false;
      }
      switch (action) {
        case dashboard_action_e::up:
          index = index == 0 ? menu->rows.size() : index - 1;
          command = 0;
          break;
        case dashboard_action_e::down:
          index = (index + 1) % (menu->rows.size() + 1);
          command = 0;
          break;
        case dashboard_action_e::left:
          command = (command + count - 1) % count;
          break;
        case dashboard_action_e::right:
          command = (command + 1) % count;
          break;
        case dashboard_action_e::back:
          dashboard.dashboard_requested = false;
          break;
        case dashboard_action_e::confirm:
          {
            const std::string name = profile_actions[command];
            if (name == "standby" && !dashboard.confirm_standby) {
              dashboard.confirm_standby = true;
              break;
            }
            dashboard.confirm_standby = false;
            if (name == "activate") {
              dashboard.dashboard_requested = false;
            }
            lock.unlock();
            ::console::dashboard_profile_action(profile, name);
            break;
          }
      }
      return;
    }

    switch (action) {
      case dashboard_action_e::up:
      case dashboard_action_e::left:
        if (!dashboard.details_open) {
          dashboard.controls_selected = false;
        }
        break;
      case dashboard_action_e::down:
      case dashboard_action_e::right:
        if (!dashboard.details_open) {
          dashboard.controls_selected = true;
        }
        break;
      case dashboard_action_e::confirm:
        dashboard.details_open = true;
        break;
      case dashboard_action_e::back:
        if (dashboard.details_open) {
          dashboard.details_open = false;
        } else {
          dashboard.dashboard_requested = false;
        }
        break;
    }
  }

  void show_profile_video() {
    const std::lock_guard lock {dashboard_mutex};
    dashboard.dashboard_requested = false;
    dashboard.details_open = false;
    dashboard.confirm_standby = false;
    dashboard.video_available = false;
  }

  bool dashboard_has_focus() {
    const std::lock_guard lock {dashboard_mutex};
    return !dashboard.shows_video();
  }

  void open_dashboard() {
    const std::lock_guard lock {dashboard_mutex};
    dashboard.dashboard_requested = true;
    dashboard.details_open = false;
  }

  const nv12_frame_t *native_nv12(const img_t &frame) {
    const auto *canvas = dynamic_cast<const canvas_img_t *>(&frame);
    return canvas ? canvas->native_nv12() : nullptr;
  }

  std::optional<bool> source_hud(const img_t &frame) {
    const auto *canvas = dynamic_cast<const canvas_img_t *>(&frame);
    return canvas ? canvas->hud : std::nullopt;
  }

  bool supports_memory_type(mem_type_e type) {
    switch (type) {
      case mem_type_e::system:
#ifdef SUNSHINE_BUILD_VAAPI
      case mem_type_e::vaapi:
#endif
      // FFmpeg uploads system-memory frames through the runtime CUDA driver.
      case mem_type_e::cuda:
        return true;
      default:
        return false;
    }
  }

  std::shared_ptr<display_t> make_display(mem_type_e type, const video::config_t &config) {
    if (!supports_memory_type(type)) {
      return nullptr;
    }
    return make_canvas_display(config, open_v4l2_capture);
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    std::vector<std::shared_ptr<video_pixels_t>> render_dashboard_sequence(const ::console::profile_menu_t &menu, std::size_t focused_row, std::span<const dashboard_observation_t> observations) {
      dashboard_frame_cache_t cache;
      dashboard_state_t state;
      state.profiles = std::make_shared<::console::profile_menu_t>(menu);
      state.profile_index = focused_row;
      std::vector<std::shared_ptr<video_pixels_t>> frames;
      frames.reserve(observations.size());
      for (const auto &observation : observations) {
        state.observe_host(observation.host);
        state.observe_command(observation.command ? observation.command->id : 0, command_progress(observation.command));
        frames.push_back(cache.render(state, dashboard_width, dashboard_height));
      }
      return frames;
    }

    std::shared_ptr<display_t> make_display_with_video(const video::config_t &config, open_video_capture_t open_capture) {
      return make_canvas_display(config, std::move(open_capture));
    }
  }  // namespace testing
#endif
}  // namespace platf::console
