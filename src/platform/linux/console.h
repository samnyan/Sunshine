/**
 * @file src/platform/linux/console.h
 * @brief Linux Console Canvas and Dashboard input.
 */
#pragma once

// local includes
#include "src/platform/common.h"

#ifdef SUNSHINE_TESTS
  #include "console_v4l2.h"
  #include "src/console/chiaki_host.h"

namespace console {
  struct profile_menu_t;
}
#endif

namespace platf::console {
  /** @brief Read an optional source label from this exact live Canvas frame (true for Remote Play). */
  std::optional<bool> source_hud(const img_t &frame);
  struct nv12_frame_t;
  inline constexpr char display_name[] = "Console";  ///< Name exposed by the Canvas display.

  /**
   * @brief Find an accessible headless DRM render node, preferring Intel for VA-API.
   * @param devices Directory containing DRM device nodes.
   * @param sysfs DRM class directory containing the corresponding PCI vendor IDs.
   * @return Selected render node or an empty path when no node can be opened.
   */
  std::filesystem::path find_render_node(const std::filesystem::path &devices, const std::filesystem::path &sysfs);

  /** @brief Advertise GameStream on the LAN when no system Avahi daemon is available. */
  std::unique_ptr<deinit_t> publish_mdns();

  /**
   * @brief Controller actions handled by the Dashboard.
   */
  enum class dashboard_action_e {
    up,  ///< Move focus up.
    down,  ///< Move focus down.
    left,  ///< Move focus left.
    right,  ///< Move focus right.
    confirm,  ///< Open the focused item.
    back  ///< Close the opened item, or switch between HDMI and the Dashboard.
  };

  /**
   * @brief Apply a controller action to the shared Dashboard.
   *
   * @param action Action raised when the corresponding button is pressed.
   */
  void dashboard_action(dashboard_action_e action);

  /**
   * @brief Determine whether the Dashboard currently receives controller input.
   * @return True while the Dashboard is being shown.
   */
  bool dashboard_has_focus();

  /** @brief Open the Dashboard over the current game source. */
  void open_dashboard();

  /**
   * @brief Inspect the native V4L2 image carried by a Canvas frame.
   * @param frame Captured frame that owns the native image.
   * @return The native image, if the frame contains one.
   */
  const nv12_frame_t *native_nv12(const img_t &frame);

  /**
   * @brief Check whether this build can try encoding the Canvas with the given device type.
   *
   * @param type Memory type requested by the encoder.
   * @return True if the AVCodec encoder can consume Canvas frames through an existing conversion path.
   */
  bool supports_memory_type(mem_type_e type);

  /**
   * @brief Create a system-memory Canvas using the requested stream cadence.
   *
   * @param type Memory type requested by the encoder.
   * @param config Negotiated video settings.
   * @return Canvas display or nullptr if the encoder type or frame interval is unsupported.
   */
  std::shared_ptr<display_t> make_display(mem_type_e type, const video::config_t &config);

#ifdef SUNSHINE_TESTS
  namespace testing {
    /** @brief Host and command status sampled for a test Dashboard frame. */
    struct dashboard_observation_t {
      ::console::host_session_status_t host;  ///< Native host session observation.
      std::optional<::console::host_operation_status_t> command;  ///< Most recent observation of a Dashboard command.
    };

    /**
     * @brief Render successive Dashboard frames using the capture loop's frame cache.
     * @param menu Profile rows and current Dashboard operation.
     * @param focused_row Index of the row receiving input.
     * @param observations Host and command observations for each frame.
     * @return Dashboard frames in observation order at the native Dashboard size.
     */
    std::vector<std::shared_ptr<video_pixels_t>> render_dashboard_sequence(const ::console::profile_menu_t &menu, std::size_t focused_row, std::span<const dashboard_observation_t> observations);

    /**
     * @brief Create a Canvas using a test capture source factory.
     *
     * @param config Negotiated video settings.
     * @param open_capture Factory used to open the selected device.
     * @return Canvas display that uses the supplied factory.
     */
    std::shared_ptr<display_t> make_display_with_video(const video::config_t &config, open_video_capture_t open_capture);
  }  // namespace testing
#endif
  /** @brief Close the Dashboard menu when launching a profile shortcut; keep it visible until video arrives. */
  void show_profile_video();
}  // namespace platf::console
