/**
 * @file src/console/profiles.h
 * @brief Live Console routes shared by capture, audio, input and the Dashboard.
 */
#pragma once

#include "chiaki_host.h"
#include "src/platform/linux/console_media.h"

#include <functional>

namespace video {
  struct encoder_t;
  struct config_t;
}  // namespace video

namespace console {
  /** @brief Immutable source and controller bindings for one route generation. */
  struct route_t {
    std::string id, name, host_id;  ///< Profile identity, label and optional PlayStation reference.
    bool manual {true};  ///< Use the regular Audio/Video settings when no profile is selected.
    bool control_host {}, remote_video {}, remote_audio {}, wake {};  ///< Optional Remote Play routes and wake policy.
    bool mode_default {};  ///< Reuse the default capture mode when this profile uses the default card.
    unsigned audio_rate {};  ///< Preferred capture PCM rate; zero uses the encoder rate.
    remote_quality_t remote_quality {};  ///< Requested native Remote Play session parameters.
    bool source_hud {};  ///< Blend a source label into supported CUDA NV12 output frames.
    platf::console::media_selection_t media;  ///< Local V4L2 and ALSA sources for this profile.
    std::uint64_t generation {};  ///< Changes on each route transition.
  };

  /** @brief Read a coherent live route without accessing disk or waiting for host I/O. */
  std::shared_ptr<const route_t> active_route();
  /** @brief Resolve V4L2/ALSA selections against the same snapshot used for the host tracks. */
  std::shared_ptr<const platf::console::media_selection_t> route_media(const std::shared_ptr<const route_t> &route);

  /** @brief Progress of the current profile activation or live edit. */
  enum class profile_stage_e {
    none,  ///< No profile change is in progress.
    preparing,  ///< Starting the requested profile change.
    waking,  ///< Sending the wake request.
    waiting_for_host,  ///< Waiting for the PlayStation to advertise readiness.
    disconnecting,  ///< Stopping the current Remote Play session.
    connecting,  ///< Connecting or reusing a compatible Remote Play session.
    opening_capture,  ///< Waiting for the newly selected source to deliver media.
    ready,  ///< The requested route is ready.
    failed  ///< The profile change failed and the error is available.
  };

  /** @brief Immutable Dashboard menu shared across repeated Canvas frames. */
  struct profile_menu_t {
    std::vector<route_t> rows;  ///< Saved profiles in display order.
    std::string selected_id, active_id;  ///< Requested and currently published profile IDs.
    std::string target;  ///< Name of the profile targeted by this transition.
    profile_stage_e stage {};  ///< Current transition step.
    std::string status;  ///< Short status from the last switch or host action.
    host_operation_id_t dashboard_operation {};  ///< Last standalone Dashboard command to observe until the menu changes.
  };

  /** @brief Read menu labels and switch progress without a storage lock. */
  std::shared_ptr<const profile_menu_t> profile_menu();
  /** @brief Queue the selected Dashboard command on the task pool. */
  void dashboard_profile_action(route_t profile, std::string action);
  /** @brief Load saved profiles at startup and schedule restoration of the last selected profile. */
  void start_profiles(const std::filesystem::path &path);
  /** @brief Stop and join the route worker before platform shutdown. */
  void stop_profiles();
  /** @brief Reopen the selected host route on a new downstream connection if retention expired. */
  void resume_profile();
  /** @brief Invalidate pending work and automatic profile restoration for an explicitly disconnected host. Caller holds catalog_edits(). */
  void cancel_pending_profile_for_host(std::string_view host_id);
  /**
   * @brief Report the output encoder for the lifetime of a prepared Moonlight session.
   * @param encoder Backend that opened the session.
   * @param config Negotiated output settings used to create the encoder.
   * @return Session-owned status, empty for desktop capture.
   */
  std::shared_ptr<const nlohmann::json> observe_output_encoder(const video::encoder_t &encoder, const video::config_t &config);
  /** @brief Return configured profiles, active route and transition diagnostics. */
  nlohmann::json profile_status();
  /** @brief Execute a profile edit or schedule activation without blocking a media thread. */
  nlohmann::json profile_command(const nlohmann::json &body);
  /** @brief Check for a stored profile reference before removing a host. */
  bool profile_uses_host(const std::string &id);
  /** @brief Request an IDR on the current Moonlight stream after committing a new route. */
  void set_route_refresh(std::function<void()> callback);
}  // namespace console
