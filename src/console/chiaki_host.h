/**
 * @file src/console/chiaki_host.h
 * @brief PlayStation 5 LAN discovery, registration and Remote Play session control.
 */
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace platf {
  struct gamepad_state_t;
  struct gamepad_feedback_msg_t;
  struct gamepad_motion_t;
  struct gamepad_touch_t;
}  // namespace platf

namespace console {
  namespace psn_account {
    struct registration_t;
  }

  /** @brief Locally retained Remote Play keys and console identity. */
  struct host_credentials_t {
    std::array<std::uint8_t, 16> registration_key {};  ///< Remote Play registration key, with its original padding.
    std::array<std::uint8_t, 16> session_key {};  ///< Remote Play session key.
    std::uint32_t key_type {};  ///< Key type from the registered host.
    std::array<std::uint8_t, 6> mac {};  ///< Physical console identifier from registration.
    bool operator==(const host_credentials_t &) const = default;  ///< Compare registration data for session reuse.
  };

  /**
   * @brief Validate the registration key and session key used by PS5 LAN Remote Play.
   * @param credentials Registration and session key material to check.
   * @return Whether both keys are usable.
   */
  bool valid_host_credentials(const host_credentials_t &credentials);

  /**
   * @brief Check that an address is a numeric IPv4 unicast destination.
   * @param address Address supplied by the host configuration or operator.
   * @return Whether the address is usable.
   */
  bool valid_host_address(std::string_view address);

  /** @brief PlayStation power state reported by discovery. */
  enum class host_power_e {
    unknown,  ///< No power information.
    standby,  ///< The console reported Rest Mode.
    on,  ///< The console reported that it is ready.
  };

  /** @brief Non-secret information from a PlayStation discovery response. */
  struct discovered_host_t {
    std::string address;  ///< Numeric address of the replying console.
    std::string id;  ///< Console identifier reported by the reply.
    std::string name;  ///< Console name reported by the reply.
    host_power_e power {};  ///< Power state in this reply.
  };

  /** @brief Requested host management action. */
  enum class host_operation_e {
    discover,  ///< Search for PS5 consoles on the LAN.
    pair,  ///< Register using the PIN shown on the PS5.
    wake,  ///< Send a Rest Mode wake request.
    connect,  ///< Start a Remote Play session.
    disconnect,  ///< End a Remote Play session.
    reconnect,  ///< Restart a Remote Play session.
    standby,  ///< Send an explicit Rest Mode request over the connected session.
  };

  /** @brief Progress of an individual host management command. */
  enum class host_operation_state_e {
    queued,  ///< Waiting to be run.
    running,  ///< Executing.
    succeeded,  ///< Finished successfully.
    failed,  ///< Finished with an error.
    canceled,  ///< Canceled before completion.
  };

  /** @brief State of the Remote Play session managed by the adapter. */
  enum class host_session_state_e {
    disconnected,  ///< No Remote Play connection is active.
    connecting,  ///< A new session is being established.
    connected,  ///< The Remote Play stream is connected.
    reconnecting,  ///< A previous session is being restarted.
    stopping,  ///< A session is being stopped and joined.
    failed,  ///< The last session attempt ended with an error.
  };

  /** @brief Identifier of an accepted operation. Zero means the command was rejected. */
  using host_operation_id_t = std::uint64_t;

  /** @brief Readable command result with no Remote Play credentials. */
  struct host_operation_status_t {
    host_operation_id_t id {};  ///< Identifier returned when the operation was accepted.
    host_operation_e operation {};  ///< Action being executed.
    host_operation_state_e state {};  ///< Current progress or terminal result.
    std::string error;  ///< Stable error code when the operation fails.
    std::vector<discovered_host_t> hosts;  ///< Results for a completed LAN search.
  };

  /** @brief SDR video codecs supported by the Remote Play decoder. */
  enum class remote_codec_e {
    h264,
    hevc
  };

  /** @brief Requested Remote Play settings; Chiaki may negotiate a smaller frame. */
  struct remote_quality_t {
    int height {1080};  ///< Requested vertical resolution in pixels.
    int fps {60};  ///< Requested frame rate.
    int bitrate_kbps {};  ///< Zero selects the native preset bitrate.
    remote_codec_e codec {remote_codec_e::hevc};  ///< Requested PS5 input codec, independent of the Moonlight output.
    bool operator==(const remote_quality_t &) const = default;  ///< Compare session requirements.
  };

  /** @brief Live Remote Play status with no Remote Play credentials. */
  struct host_session_status_t {
    host_session_state_e state {};  ///< Current session state.
    std::string host_id;  ///< Configured ID of the session's host.
    std::string error;  ///< Stable error code for the last failure.
    bool login_pin_required {};  ///< The console requested its profile login passcode.
    std::uint64_t generation {};  ///< Input token for the connected native session, zero before it is ready.
    bool media {};  ///< The native connection negotiated regular audio and video.
    remote_quality_t quality {};  ///< Requested quality of the current connection or its last attempt.
    bool video_connected {};  ///< The native session recently received a supported video sample.
    bool audio_connected {};  ///< The native session recently received a Remote Play audio packet.
    bool controller_connected {};  ///< The live native session accepts controller updates.
    bool requested_media {};  ///< The current connection or its last attempt requested audio and video.
  };

  /** @brief Official PS5 Remote Play LAN pairing information. */
  struct host_pairing_t {
    std::string address;  ///< PS5 address.
    std::array<std::uint8_t, 8> account_id {};  ///< Decoded PlayStation Network account ID.
    std::string pin;  ///< Eight-digit code shown under Settings, System, Remote Play, Link Device.
  };

  /** @brief Save the registration to the private credential store, returning true after the save completes. */
  using host_registration_handler_t = std::function<bool(const host_credentials_t &, std::string_view nickname)>;

  /** @brief Deliver controller feedback tagged with the connected Remote Play session generation. */
  using host_controller_feedback_t = std::function<void(std::uint64_t, const platf::gamepad_feedback_msg_t &)>;

  /** @brief A configured PS5 and its private Remote Play keys. */
  struct host_connection_t {
    std::string host_id;  ///< ID from Sunshine's host configuration.
    std::string address;  ///< PS5 address.
    host_credentials_t credentials;  ///< Private keys loaded from the protected store.
    bool media {};  ///< Receive Remote Play audio/video in addition to controller traffic.
    remote_quality_t quality {};  ///< Requested profile when media is enabled.
  };

  /** @brief Manage a Remote Play session independently of any Moonlight connection. */
  class chiaki_host_t {
  public:
    /** @brief Start the host command worker. */
    chiaki_host_t();

    /** @brief Cancel and join host operations and close the local session. */
    ~chiaki_host_t();

    /**
     * @brief Search the IPv4 LAN, or send a discovery request to a specific address.
     * @param address Destination or empty to broadcast.
     * @param timeout Time to collect responses, up to ten seconds.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t discover(std::string address = {}, std::chrono::milliseconds timeout = std::chrono::seconds(2));

    /**
     * @brief Refresh known addresses asynchronously and report recent PS5 discovery replies.
     * @param addresses Saved numeric IPv4 destinations to probe.
     * @return Recently observed consoles, with absent responses omitted.
     */
    std::vector<discovered_host_t> observe(const std::vector<std::string> &addresses);

    /**
     * @brief Register a PS5 and pass its new keys directly to the credential store.
     * @param pairing Account ID and current registration PIN from the console.
     * @param save_credentials Private persistence callback invoked on the host worker.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t pair(host_pairing_t pairing, host_registration_handler_t save_credentials);
    /** @brief Register the account-selected PS5 over Sony Remote Play without a Link Device code. */
    host_operation_id_t pair_psn(std::string address, std::unique_ptr<psn_account::registration_t> registration, host_registration_handler_t save_credentials);

    /**
     * @brief Send a PS5 wake request. Success means the datagram was sent.
     * @param host Configured address and private keys.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t wake(host_connection_t host);

    /**
     * @brief Start the configured PS5 session or reuse a matching one.
     * @param host Configured address and private keys.
     * @param reused Optional output set when the operation belongs to an existing session or attempt.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t connect(host_connection_t host, bool *reused = nullptr);

    /**
     * @brief Stop the selected session and its retries, or succeed if it is already stopped.
     * @param host_id The configured host ID associated with the session.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t disconnect(std::string host_id);

    /**
     * @brief Restart the selected session with the host's current address and keys.
     * @param host Updated configuration for the same host ID.
     * @param reused Optional output set when a matching connection attempt is already underway.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t reconnect(host_connection_t host, bool *reused = nullptr);

    /**
     * @brief Queue a Rest Mode command on the active session after explicit user confirmation.
     * @param host_id The configured host ID associated with the session.
     * @return Operation ID, or zero if the command was rejected.
     */
    host_operation_id_t standby(std::string host_id);

    /**
     * @brief Provide the four-digit profile passcode requested by the active session.
     * @param host_id The configured host ID associated with the session.
     * @param pin The console profile passcode.
     * @return Whether the PIN was accepted for delivery to the session.
     */
    bool submit_login_pin(std::string_view host_id, std::string pin);

    /**
     * @brief Cancel an unfinished command before its result or side effects have been committed.
     * @param id Operation ID returned by command submission.
     * @return Whether cancellation was accepted.
     */
    bool cancel(host_operation_id_t id);

    /**
     * @brief Update the downstream state and automatically release an unused session after the configured interval.
     * @param downstream_connected Whether any downstream Moonlight client is connected.
     * @param idle_timeout_seconds Idle interval in seconds. Zero keeps the session until explicitly disconnected.
     */
    void set_retention(bool downstream_connected, std::uint32_t idle_timeout_seconds);

    /**
     * @brief Update the native console controller for the specified live session.
     * @param generation Token from the connected session snapshot.
     * @param state Controller state with Moonlight buttons and axes.
     * @return Whether the active session accepted the update.
     */
    bool set_controller(std::uint64_t generation, const platf::gamepad_state_t &state);

    /** @brief Forward a touch event for the current session's primary controller. */
    void set_controller_touch(std::uint64_t generation, const platf::gamepad_touch_t &touch);

    /** @brief Forward a motion sample for the current session's primary controller. */
    void set_controller_motion(std::uint64_t generation, const platf::gamepad_motion_t &motion);

    /** @brief Clear buttons, axes, contacts, and motion for the current controller owner. */
    void reset_controller(std::uint64_t generation);

    /**
     * @brief Set the receiver for rumble and controller status feedback from the PS5.
     * @param receiver Fast, thread-safe feedback callback, or empty to clear it.
     */
    void set_controller_feedback(host_controller_feedback_t receiver);

    /**
     * @brief Check the result of an individual host command.
     * @param id Operation ID returned by command submission.
     * @return The status, or no value if the operation is no longer retained.
     */
    std::optional<host_operation_status_t> operation(host_operation_id_t id) const;

    /**
     * @brief Read the session status independently from other host commands.
     * @return Current session status.
     */
    host_session_status_t session() const;

    /**
     * @brief Read the session and a tracked operation at the same point in time.
     * @param id Operation ID returned by command submission, or zero for the session alone.
     * @return Current session and the retained operation, if found.
     */
    std::pair<host_session_status_t, std::optional<host_operation_status_t>> snapshot(host_operation_id_t id) const;

  private:
    struct impl_t;  ///< Owns the worker and the Chiaki objects.
    std::unique_ptr<impl_t> impl;  ///< Implementation shared by the public methods.
  };
}  // namespace console
