/**
 * @file src/console/chiaki_host.cpp
 * @brief Run the PS5 LAN protocol through libchiaki-ng.
 */
#include "chiaki_host.h"

#include "psn_registration.h"
#include "remote_media.h"
#include "src/platform/common.h"
#include "src/utility.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/locale/encoding_utf.hpp>
#include <charconv>
#include <chiaki/discovery.h>
#include <chiaki/orientation.h>
#include <chiaki/regist.h>
#include <chiaki/session.h>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <ifaddrs.h>
#include <moonlight-common-c/src/Limelight.h>
#include <mutex>
#include <net/if.h>
#include <numbers>
#include <openssl/crypto.h>
#include <thread>
#include <utility>

namespace console {
  namespace {
    using namespace std::chrono_literals;

    constexpr auto pairing_timeout = 20s;  ///< Outer bound for the native pairing operation.
    constexpr auto connection_timeout = 30s;  ///< Outer bound for connection and console login.
    constexpr auto stable_connection_time = 30s;  ///< A sustained connection starts a new retry budget.
    constexpr std::array retry_delays {1s, 3s, 7s};  ///< Backoff for the three retries allowed after a session drops.
    constexpr auto operation_history = 32U;  ///< Number of retained command results.
    constexpr auto discovery_limit = 64U;  ///< Number of hosts retained from one discovery window.
    constexpr auto probe_interval = 5s;  ///< Minimum time between directed status probes.
    constexpr auto power_lifetime = 12s;  ///< A reply supplies power state for this long.
    constexpr auto media_lifetime = 5s;  ///< A native media packet marks its track as connected for this long.
    using clock_t = std::chrono::steady_clock;  ///< Monotonic clock used for host command deadlines.

    /** @brief Parse a numeric IPv4 destination into network byte order. */
    std::optional<in_addr> ipv4_address(std::string_view address) {
      if (address.size() >= INET_ADDRSTRLEN || address.find('\0') != address.npos) {
        return std::nullopt;
      }
      in_addr result {};
      const std::string value {address};
      if (inet_pton(AF_INET, value.c_str(), &result) != 1) {
        return std::nullopt;
      }
      return result;
    }

    /** @brief Decode the padded hexadecimal value accepted by the PS5 wake protocol. */
    std::optional<std::uint64_t> wake_credential(const host_credentials_t &credentials) {
      const auto &bytes = credentials.registration_key;
      const auto padding = std::ranges::find(bytes, 0);
      const auto length = padding - bytes.begin();
      if (length < 1 || length > 8 || !std::all_of(padding, bytes.end(), [](auto byte) {
            return byte == 0;
          })) {
        return std::nullopt;
      }
      const auto first = reinterpret_cast<const char *>(bytes.data());
      const auto last = first + length;
      std::uint64_t value {};
      const auto [end, error] = std::from_chars(first, last, value, 16);
      return error == std::errc {} && end == last ? std::optional {value} : std::nullopt;
    }

    /** @brief Accept an ASCII numeric passcode of the given length. */
    bool valid_pin(std::string_view pin, std::size_t size) {
      return pin.size() == size && std::ranges::all_of(pin, [](char digit) {
               return digit >= '0' && digit <= '9';
             });
    }

    /** @brief Return a valid UTF-8 string for an untrusted discovery or registration label. */
    std::string host_label(std::string_view label) {
      return boost::locale::conv::utf_to_utf<char>(label.data(), label.data() + label.size());
    }

    /** @brief Initialize the Chiaki process-wide runtime once. */
    bool chiaki_available() {
      static const bool ready = chiaki_lib_init() == CHIAKI_ERR_SUCCESS;
      return ready;
    }

    /** @brief Translate native connection failures into codes without logging protocol data. */
    const char *session_error(ChiakiQuitReason reason) {
      switch (reason) {
        case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
          return "remote_play_in_use";
        case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH:
          return "remote_play_version_mismatch";
        case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED:
        case CHIAKI_QUIT_REASON_CTRL_CONNECTION_REFUSED:
          return "connection_refused";
        case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_SHUTDOWN:
          return "remote_shutdown";
        case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_DISCONNECTED:
          return "remote_disconnected";
        default:
          return "connection_failed";
      }
    }

    /** @brief Identify failures that a new LAN connection can recover from. */
    bool can_retry(std::string_view error) {
      return error == "connection_failed" || error == "connection_refused" || error == "remote_disconnected" || error == "connection_timeout";
    }

    /** @brief Identify commands that establish a native Remote Play session. */
    bool starts_session(host_operation_e operation) {
      return operation == host_operation_e::connect || operation == host_operation_e::reconnect;
    }

    /** @brief Check that a connection attempt can satisfy the same request. */
    bool same_connection(const host_connection_t &current, const host_connection_t &requested) {
      return current.host_id == requested.host_id && current.address == requested.address && current.credentials == requested.credentials &&
             current.media == requested.media && (!current.media || current.quality == requested.quality);
    }

    /** @brief Convert Moonlight's upward-positive axis to the PS5 downward-positive axis. */
    std::int16_t invert_axis(std::int16_t axis) {
      return static_cast<std::int16_t>(std::min(-static_cast<int>(axis), 32767));
    }

    /** @brief Update the buttons and axes while retaining the current touch and motion state. */
    void update_controller_buttons(ChiakiControllerState &state, const platf::gamepad_state_t &input) {
      constexpr std::pair<std::uint32_t, ChiakiControllerButton> buttons[] {
        {platf::A, CHIAKI_CONTROLLER_BUTTON_CROSS},
        {platf::B, CHIAKI_CONTROLLER_BUTTON_MOON},
        {platf::X, CHIAKI_CONTROLLER_BUTTON_BOX},
        {platf::Y, CHIAKI_CONTROLLER_BUTTON_PYRAMID},
        {platf::DPAD_UP, CHIAKI_CONTROLLER_BUTTON_DPAD_UP},
        {platf::DPAD_DOWN, CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN},
        {platf::DPAD_LEFT, CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT},
        {platf::DPAD_RIGHT, CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT},
        {platf::LEFT_BUTTON, CHIAKI_CONTROLLER_BUTTON_L1},
        {platf::RIGHT_BUTTON, CHIAKI_CONTROLLER_BUTTON_R1},
        {platf::LEFT_STICK, CHIAKI_CONTROLLER_BUTTON_L3},
        {platf::RIGHT_STICK, CHIAKI_CONTROLLER_BUTTON_R3},
        {platf::START, CHIAKI_CONTROLLER_BUTTON_OPTIONS},
        {platf::BACK, CHIAKI_CONTROLLER_BUTTON_SHARE},
        {platf::HOME, CHIAKI_CONTROLLER_BUTTON_PS},
        {platf::TOUCHPAD_BUTTON, CHIAKI_CONTROLLER_BUTTON_TOUCHPAD},
      };
      state.buttons = 0;
      for (const auto &[source, target] : buttons) {
        if (input.buttonFlags & source) {
          state.buttons |= target;
        }
      }
      state.l2_state = input.lt;
      state.r2_state = input.rt;
      state.left_x = input.lsX;
      state.left_y = invert_axis(input.lsY);
      state.right_x = input.rsX;
      state.right_y = invert_axis(input.rsY);
    }

    /** @brief Retain the native state shared by button, touch and motion packets. */
    struct native_controller_t {
      ChiakiControllerState state {};  ///< State copied into the Chiaki feedback sender.
      ChiakiOrientationTracker orientation {};  ///< Motion integrated using local monotonic timestamps.
      std::array<std::optional<std::pair<std::uint32_t, std::uint8_t>>, CHIAKI_CONTROLLER_TOUCHES_MAX> touches;  ///< Moonlight IDs paired with Chiaki touch IDs.
      std::optional<clock_t::time_point> last_motion;  ///< Last motion sample accepted for this owner.

      /** @brief Initialize a fresh neutral controller. */
      native_controller_t() {
        reset();
      }

      /** @brief Reset all state when the controller owner or focus changes. */
      void reset() {
        const auto next_touch_id = state.touch_id_next;
        chiaki_controller_state_set_idle(&state);
        state.touch_id_next = next_touch_id;
        chiaki_orientation_tracker_init(&orientation);
        touches = {};
        last_motion.reset();
      }

      /** @brief Apply a first-touchpad event to one of the two native touch slots. */
      bool touch(const platf::gamepad_touch_t &input) {
        if (input.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
          for (auto &slot : touches) {
            if (slot) {
              chiaki_controller_state_stop_touch(&state, slot->second);
              slot.reset();
            }
          }
          return true;
        }
        const auto slot = std::ranges::find_if(touches, [&](const auto &entry) {
          return entry && entry->first == input.pointerId;
        });
        if (input.eventType == LI_TOUCH_EVENT_UP || input.eventType == LI_TOUCH_EVENT_CANCEL) {
          if (slot == touches.end()) {
            return false;
          }
          chiaki_controller_state_stop_touch(&state, (*slot)->second);
          slot->reset();
          return true;
        }
        if ((input.eventType != LI_TOUCH_EVENT_DOWN && input.eventType != LI_TOUCH_EVENT_MOVE) || !std::isfinite(input.x) || !std::isfinite(input.y)) {
          return false;
        }
        const auto x = static_cast<std::uint16_t>(std::lround(std::clamp(input.x, 0.0f, 1.0f) * 1919.0f));
        const auto y = static_cast<std::uint16_t>(std::lround(std::clamp(input.y, 0.0f, 1.0f) * 1079.0f));
        if (slot != touches.end()) {
          chiaki_controller_state_set_touch_pos(&state, (*slot)->second, x, y);
          return true;
        }
        const auto free_slot = std::ranges::find_if(touches, [](const auto &entry) {
          return !entry;
        });
        if (input.eventType != LI_TOUCH_EVENT_DOWN || free_slot == touches.end()) {
          return false;
        }
        const auto id = chiaki_controller_state_start_touch(&state, x, y);
        if (id < 0) {
          return false;
        }
        *free_slot = std::pair {input.pointerId, static_cast<std::uint8_t>(id)};
        return true;
      }

      /** @brief Convert Moonlight's motion units and update the native quaternion. */
      bool motion(const platf::gamepad_motion_t &input) {
        constexpr auto max_component = 10000.0f;
        if ((input.motionType != LI_MOTION_TYPE_ACCEL && input.motionType != LI_MOTION_TYPE_GYRO) ||
            !(std::abs(input.x) <= max_component && std::abs(input.y) <= max_component && std::abs(input.z) <= max_component)) {
          return false;
        }
        const auto now = clock_t::now();
        if (last_motion && now - *last_motion > 250ms) {
          // Resume integration without carrying stale motion across a stalled stream.
          chiaki_orientation_tracker_init(&orientation);
        }
        last_motion = now;
        if (input.motionType == LI_MOTION_TYPE_ACCEL) {
          constexpr auto gravity = 9.80665f;
          orientation.accel_x = input.x / gravity;
          orientation.accel_y = input.y / gravity;
          orientation.accel_z = input.z / gravity;
        } else {
          constexpr auto radians = std::numbers::pi_v<float> / 180.0f;
          orientation.gyro_x = input.x * radians;
          orientation.gyro_y = input.y * radians;
          orientation.gyro_z = input.z * radians;
        }
        const auto timestamp = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
        chiaki_orientation_tracker_update(&orientation, orientation.gyro_x, orientation.gyro_y, orientation.gyro_z, orientation.accel_x, orientation.accel_y, orientation.accel_z, nullptr, true, timestamp);
        chiaki_orientation_tracker_apply_to_controller_state(&orientation, &state);
        return true;
      }
    };

    /** @brief Translate the native DualSense trigger bytes to Moonlight's feedback packet. */
    platf::gamepad_feedback_msg_t trigger_feedback(const ChiakiTriggerEffectsEvent &effect) {
      constexpr std::uint8_t enable_triggers = 0x04 | 0x08;
      return platf::gamepad_feedback_msg_t::make_adaptive_triggers(0, enable_triggers, effect.type_left, effect.type_right, std::to_array(effect.left), std::to_array(effect.right));
    }

    /** @brief Construct an IPv4 discovery destination at the PS5 discovery port. */
    sockaddr_in discovery_address(in_addr address) {
      sockaddr_in result {};
      result.sin_family = AF_INET;
      result.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
      result.sin_addr = address;
      return result;
    }

    /** @brief Own the native discovery socket and its receiving thread. */
    struct discovery_t {
      /** @brief A discovery result and the time it was received. */
      struct observation_t {
        discovered_host_t host;  ///< PS5 that replied to discovery.
        clock_t::time_point received;  ///< Time of its most recent reply.
      };

      ChiakiDiscovery socket {};  ///< Chiaki discovery sender and receiver socket.
      ChiakiDiscoveryThread thread {};  ///< Receiver thread owned until stopped.
      bool initialized {};  ///< The socket must be released.
      bool started {};  ///< The receiving thread must be joined.
      std::string address;  ///< Specific expected IPv4 responder, or empty for broadcast.
      std::mutex mutex;  ///< Protects replies from the receiver thread.
      std::vector<observation_t> observations;  ///< Bounded discovery replies, refreshed by host address and ID.

      /** @brief Stop receiving and release the native socket. */
      ~discovery_t() {
        stop();
        if (initialized) {
          chiaki_discovery_fini(&socket);
        }
      }

      /** @brief Open the socket and attach the receiver before sending probes. */
      bool start(ChiakiLog &log) {
        if (!initialized) {
          initialized = chiaki_discovery_init(&socket, &log, AF_INET) == CHIAKI_ERR_SUCCESS;
        }
        if (initialized && !started) {
          started = chiaki_discovery_thread_start(&thread, &socket, &on_host, this) == CHIAKI_ERR_SUCCESS;
        }
        return started;
      }

      /** @brief Send a PS5 discovery packet to one IPv4 destination. */
      bool send(sockaddr_in target) {
        char protocol[] = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5;
        ChiakiDiscoveryPacket packet {.cmd = CHIAKI_DISCOVERY_CMD_SRCH, .protocol_version = protocol};
        return chiaki_discovery_send(&socket, &packet, reinterpret_cast<sockaddr *>(&target), sizeof(target)) == CHIAKI_ERR_SUCCESS;
      }

      /** @brief Return current discovery replies and discard expired observations. */
      std::vector<discovered_host_t> snapshot() {
        const std::scoped_lock lock {mutex};
        const auto cutoff = clock_t::now() - power_lifetime;
        std::erase_if(observations, [&](const auto &entry) {
          return entry.received < cutoff;
        });
        std::vector<discovered_host_t> hosts;
        hosts.reserve(observations.size());
        for (const auto &entry : observations) {
          hosts.push_back(entry.host);
        }
        return hosts;
      }

      /** @brief Stop receiving and wait for the last discovery callback. */
      void stop() {
        if (started) {
          chiaki_discovery_thread_stop(&thread);
          started = false;
        }
      }

      /** @brief Copy a PS5 reply into the bounded list before Chiaki frees the packet. */
      static void on_host(ChiakiDiscoveryHost *host, void *user) noexcept {
        auto &self = *static_cast<discovery_t *>(user);
        if (!chiaki_discovery_host_is_ps5(host) || !host->host_id || !*host->host_id || !host->host_addr || (!self.address.empty() && self.address != host->host_addr)) {
          return;
        }
        try {
          discovered_host_t found;
          found.address = host->host_addr;
          found.id = host_label(host->host_id);
          if (host->host_name) {
            found.name = host_label(host->host_name);
          }
          if (host->state == CHIAKI_DISCOVERY_HOST_STATE_READY) {
            found.power = host_power_e::on;
          } else if (host->state == CHIAKI_DISCOVERY_HOST_STATE_STANDBY) {
            found.power = host_power_e::standby;
          }
          const std::scoped_lock lock {self.mutex};
          const auto now = clock_t::now();
          std::erase_if(self.observations, [&](const auto &entry) {
            return entry.received < now - power_lifetime || entry.host.address == found.address || boost::iequals(entry.host.id, found.id);
          });
          if (!found.id.empty() && self.observations.size() < discovery_limit) {
            self.observations.push_back({std::move(found), now});
          }
        } catch (...) {
          // A discovery callback cannot unwind through the Chiaki thread.
        }
      }
    };

    /** @brief Record native media arriving independently of the downstream client. */
    struct media_activity_t {
      std::atomic<clock_t::time_point> video {};  ///< Time of the last supported video sample.
      std::atomic<clock_t::time_point> audio {};  ///< Time of the last compressed audio packet.
    };

    /** @brief Own the native session from successful initialization through stop and join. */
    struct session_t {
      media_activity_t &activity;  ///< Receive timestamps owned by the adapter.
      ChiakiSession session {};  ///< Native session and its control transport.
      std::shared_ptr<remote_media_session_t> media;  ///< Optional AV decoder endpoint tied to this native session.
      bool initialized {};  ///< Native session initialization succeeded.
      bool started {};  ///< The native session thread needs to be joined.

      /** @brief Track receive state for the session created by the worker. */
      explicit session_t(media_activity_t &activity):
          activity(activity) {
      }

      /** @brief Stop and join the Chiaki worker before releasing its resources. */
      ~session_t() {
        if (media) {
          deactivate_remote_media(media);
        }
        if (started) {
          chiaki_session_stop(&session);
          chiaki_session_join(&session);
        }
        if (initialized) {
          chiaki_session_fini(&session);
        }
        OPENSSL_cleanse(&session, sizeof(session));
      }

      /** @brief Forward complete or reference-repaired access units delivered by the Chiaki receiver. */
      static bool on_video(std::uint8_t *bytes, std::size_t length, std::int32_t, bool, void *data) {
        auto &self = *static_cast<session_t *>(data);
        const auto codec = self.session.connect_info.video_profile.codec;
        if (codec != CHIAKI_CODEC_H264 && codec != CHIAKI_CODEC_H265) {
          return true;
        }
        if (length) {
          self.activity.video.store(clock_t::now(), std::memory_order_relaxed);
        }
        try {
          self.media->push_video({bytes, length}, codec == CHIAKI_CODEC_H264 ? remote_codec_e::h264 : remote_codec_e::hevc);
        } catch (...) {
          // An exception must never cross a native media callback.
        }
        return true;
      }

      /** @brief Configure the Opus receive path from the negotiated audio header. */
      static void on_audio_header(ChiakiAudioHeader *header, void *data) {
        static_cast<session_t *>(data)->media->configure_audio(header->rate, header->channels);
      }

      /** @brief Forward a compressed Opus packet to the session's decoder worker. */
      static void on_audio_frame(std::uint8_t *bytes, std::size_t length, void *data) {
        auto &self = *static_cast<session_t *>(data);
        if (length) {
          self.activity.audio.store(clock_t::now(), std::memory_order_relaxed);
        }
        try {
          self.media->push_audio({bytes, length});
        } catch (...) {
          // An exception must never cross a native media callback.
        }
      }

      /** @brief Honor console notifications that temporarily restrict Remote Play output. */
      static void on_display(void *data, bool restricted) {
        auto &self = *static_cast<session_t *>(data);
        if (self.media) {
          self.media->set_restricted(restricted);
        }
      }
    };

    /** @brief Erase private Remote Play keys from adapter-owned storage. */
    void clear_credentials(host_credentials_t &credentials) {
      OPENSSL_cleanse(&credentials, sizeof(credentials));
    }
  }  // namespace

  bool valid_host_address(std::string_view address) {
    const auto parsed = ipv4_address(address);
    if (!parsed) {
      return false;
    }
    const auto first_octet = ntohl(parsed->s_addr) >> 24;
    return first_octet > 0 && first_octet < 224;
  }

  bool valid_host_credentials(const host_credentials_t &credentials) {
    return wake_credential(credentials).has_value() && std::ranges::any_of(credentials.session_key, [](auto byte) {
             return byte != 0;
           });
  }

  /** @brief Serialize native host commands and keep private credentials out of visible results. */
  struct chiaki_host_t::impl_t {
    /** @brief One queued command, with any credentials needed to execute it. */
    struct command_t {
      host_operation_id_t id {};  ///< ID assigned on submission.
      host_operation_e operation {};  ///< Command to execute.
      host_connection_t host;  ///< Configured host or discovery destination.
      host_pairing_t pairing;  ///< Pairing information supplied by the user.
      std::unique_ptr<psn_account::registration_t> psn;  ///< Account-authorized alternative to the LAN PIN.
      host_registration_handler_t persist;  ///< Registration callback for the protected store.
      std::chrono::milliseconds timeout {};  ///< The discovery response window.
      bool automatic {};  ///< This reconnect was scheduled after a dropped native session.

      /** @brief Report the requested settings before connecting or reconnecting. */
      host_session_status_t connection_status() const {
        return {
          .state = operation == host_operation_e::connect ? host_session_state_e::connecting : host_session_state_e::reconnecting,
          .host_id = host.host_id,
          .quality = host.quality,
          .requested_media = host.media,
        };
      }

      /** @brief Clear credentials and pairing information after executing or canceling a command. */
      ~command_t() {
        clear_credentials(host.credentials);
        OPENSSL_cleanse(pairing.account_id.data(), pairing.account_id.size());
        OPENSSL_cleanse(pairing.pin.data(), pairing.pin.size());
      }
    };

    /** @brief Synchronize a native registration callback with its owning command. */
    struct registration_t {
      impl_t &owner;  ///< Adapter waiting for this callback.
      ChiakiRegist native {};  ///< The native registration thread.
      bool started {};  ///< Whether Chiaki owns resources and a running thread.
      std::optional<ChiakiRegistEventType> result;  ///< Terminal native result, held by the adapter mutex until join.
      host_credentials_t credentials;  ///< Private registration result.
      std::array<char, sizeof(ChiakiRegisteredHost::server_nickname)> nickname {};  ///< Console nickname sent with the registration.

      /** @brief Stop or join the native registration and erase temporary key material. */
      ~registration_t() {
        if (started) {
          chiaki_regist_stop(&native);
          chiaki_regist_fini(&native);
        }
        clear_credentials(credentials);
        OPENSSL_cleanse(&native.info, sizeof(native.info));
      }

      /** @brief Copy the result before the native registration callback returns. */
      static void on_result(ChiakiRegistEvent *event, void *user) {
        auto &self = *static_cast<registration_t *>(user);
        const std::scoped_lock lock {self.owner.mutex};
        self.result = event->type;
        if (event->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS && event->registered_host) {
          const auto &host = *event->registered_host;
          std::ranges::copy(host.rp_regist_key, self.credentials.registration_key.begin());
          std::ranges::copy(host.rp_key, self.credentials.session_key.begin());
          std::ranges::copy(host.server_mac, self.credentials.mac.begin());
          self.credentials.key_type = host.rp_key_type;
          std::ranges::copy(host.server_nickname, self.nickname.begin());
        }
        self.owner.wake_worker.notify_all();
      }
    };

    ChiakiLog log {};  ///< Private Chiaki log, with diagnostic payload dumps disabled.
    std::mutex probe_mutex;  ///< Serializes sending directed discovery probes.
    discovery_t probe;  ///< Receives replies without occupying the command worker.
    clock_t::time_point next_probe {};  ///< First time another round of directed probes can be sent.
    mutable std::mutex mutex;  ///< Synchronizes public snapshots, commands and Chiaki callbacks.
    std::condition_variable wake_worker;  ///< Wakes command and native operation waiters.
    bool closing {};  ///< The destructor requested cancellation and teardown.
    bool canceled {};  ///< Cooperative cancellation requested for the running command.
    bool cancellable {};  ///< The running command can still be canceled before committing its result.
    host_operation_id_t next_id {1};  ///< ID reserved for the next submitted operation.
    const command_t *current {};  ///< Running command borrowed from the worker while holding the mutex.
    std::unique_ptr<command_t> pending;  ///< At most one queued regular operation.
    std::unique_ptr<command_t> pending_disconnect;  ///< Stop request that must run before regular queued work.
    std::deque<host_operation_status_t> history;  ///< Recent non-secret operation snapshots.
    host_session_status_t session_status;  ///< Snapshot shared with API callers.
    std::optional<host_connection_t> remembered;  ///< Current or last connection request, modified by the worker under the mutex.
    media_activity_t media_activity;  ///< Receive state tied to the current native session.
    std::unique_ptr<session_t> active_session;  ///< Native session owned exclusively by the worker.
    bool connected_event {};  ///< Native connection callback arrived.
    std::optional<ChiakiQuitReason> quit_event;  ///< Native session callback reported exit.
    std::optional<std::array<std::uint8_t, 4>> login_pin;  ///< Passcode pending delivery on the command worker.
    bool downstream_connected {};  ///< Whether a Moonlight client is using the host session.
    std::chrono::seconds idle_timeout {1800};  ///< Idle retention interval, with zero disabling it.
    std::optional<clock_t::time_point> idle_since;  ///< Last loss of downstream demand or unobserved session start.
    std::optional<clock_t::time_point> connected_since;  ///< Start of the current connected period.
    std::optional<clock_t::time_point> retry_at;  ///< Next scheduled attempt after an unexpected exit.
    std::size_t retries {};  ///< Automatic attempts consumed since the last sustained connection.
    bool standby_requested {};  ///< An operator requested standby on the active session.
    std::mutex controller_mutex;  ///< Keeps gamepad updates independent of the command worker and session teardown.
    ChiakiSession *controller_session {};  ///< Input transport borrowed from the connected native session under controller_mutex.
    native_controller_t controller;  ///< Button, touch and motion state protected by controller_mutex.
    std::uint64_t next_generation {1};  ///< Generation assigned to the next connected input transport.
    std::atomic_uint64_t controller_generation {};  ///< Published token for the current input and feedback transport.
    std::mutex feedback_mutex;  ///< Protects callback replacement without holding the native input lock.
    host_controller_feedback_t controller_feedback;  ///< Callback supplying feedback to the input router.
    std::thread worker;  ///< Serializes the host commands and manages native session lifetime.

    /** @brief Start the executor after all callback state has been constructed. */
    impl_t() {
      chiaki_log_init(&log, 0, nullptr, nullptr);
      worker = std::thread {[this] {
        run();
      }};
    }

    /** @brief Interrupt native operations and join the executor. */
    ~impl_t() {
      {
        const std::scoped_lock lock {mutex};
        closing = true;
      }
      wake_worker.notify_all();
      worker.join();
    }

    /** @brief Read whether the operation was interrupted, while holding the mutex. */
    bool interrupted() const {
      return closing || canceled;
    }

    /** @brief Mark an irreversible command step, unless cancellation has already won. */
    bool commit() {
      const std::scoped_lock lock {mutex};
      if (interrupted()) {
        return false;
      }
      cancellable = false;
      return true;
    }

    /** @brief Return the time an active or reconnecting session should be released, under the mutex. */
    clock_t::time_point idle_deadline() const {
      if (idle_timeout.count() == 0 || !idle_since || session_status.state == host_session_state_e::disconnected || session_status.state == host_session_state_e::failed) {
        return clock_t::time_point::max();
      }
      return *idle_since + idle_timeout;
    }

    /** @brief Schedule another reconnect when the retry budget allows, under the mutex. */
    void schedule_retry() {
      if (!closing && !pending_disconnect && remembered && retries < retry_delays.size()) {
        retry_at = clock_t::now() + retry_delays[retries++];
        session_status.state = host_session_state_e::reconnecting;
      }
    }

    /** @brief Direct discovery to each active broadcast LAN on a multi-interface host. */
    static std::vector<sockaddr_in> discovery_targets(const std::string &host) {
      if (const auto address = ipv4_address(host)) {
        return {discovery_address(*address)};
      }
      std::vector<sockaddr_in> targets;
      ifaddrs *interfaces = nullptr;
      if (getifaddrs(&interfaces) == 0) {
        const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> guard(interfaces, freeifaddrs);
        for (auto *entry = interfaces; entry; entry = entry->ifa_next) {
          if ((entry->ifa_flags & (IFF_UP | IFF_BROADCAST)) != (IFF_UP | IFF_BROADCAST) || !entry->ifa_broadaddr || entry->ifa_broadaddr->sa_family != AF_INET) {
            continue;
          }
          const auto addr = reinterpret_cast<const sockaddr_in *>(entry->ifa_broadaddr)->sin_addr;
          if (addr.s_addr != INADDR_ANY && std::ranges::none_of(targets, [&](const auto &target) {
                return target.sin_addr.s_addr == addr.s_addr;
              })) {
            targets.push_back(discovery_address(addr));
          }
        }
      }
      if (targets.empty()) {
        targets.push_back(discovery_address(in_addr {INADDR_BROADCAST}));
      }
      return targets;
    }

    /** @brief Search an IPv4 LAN or a single address until the discovery window expires. */
    host_operation_status_t discover(const command_t &command) {
      discovery_t discovery;
      discovery.address = command.host.address;
      const auto targets = discovery_targets(command.host.address);
      if (!discovery.start(log)) {
        return {.error = "discovery_unavailable"};
      }

      const auto deadline = clock_t::now() + command.timeout;
      std::unique_lock lock {mutex};
      while (!interrupted() && clock_t::now() < deadline) {
        lock.unlock();
        bool sent = false;
        for (const auto &target : targets) {
          sent = discovery.send(target) || sent;
        }
        if (!sent) {
          return {.error = "discovery_send_failed"};
        }
        lock.lock();
        wake_worker.wait_until(lock, std::min(deadline, clock_t::now() + 500ms), [this] {
          return interrupted();
        });
      }
      lock.unlock();
      discovery.stop();
      return {.hosts = discovery.snapshot()};
    }

    /** @brief Perform PIN registration with a local PS5 and hand the result to its private store. */
    const char *pair(const command_t &command) {
      if (command.psn) {
        host_credentials_t keys {};
        auto cleanup = util::fail_guard([&] {
          clear_credentials(keys);
        });
        const auto error = run_psn_registration(*command.psn, keys, [&] {
          const std::lock_guard lock(mutex);
          return interrupted();
        });
        if (*error) {
          return error;
        }
        // When the LAN console answers, verify that the account-selected PS5 is the one at this address.
        const auto lan = discover(command);
        const auto registered_mac = util::hex_vec(keys.mac, true);
        if (!lan.hosts.empty() && std::ranges::none_of(lan.hosts, [&](const auto &host) {
              return boost::iequals(host.id, registered_mac);
            })) {
          return "psn_host_mismatch";
        }
        if (!commit()) {
          return "registration_canceled";
        }
        return command.persist(keys, {}) ? "" : "credential_store_failed";
      }
      registration_t registration {*this};
      ChiakiRegistInfo info {};
      info.target = CHIAKI_TARGET_PS5_1;
      info.host = command.pairing.address.c_str();
      std::ranges::copy(command.pairing.account_id, info.psn_account_id);
      std::from_chars(command.pairing.pin.data(), command.pairing.pin.data() + command.pairing.pin.size(), info.pin);
      registration.started = chiaki_regist_start(&registration.native, &log, &info, &registration_t::on_result, &registration) == CHIAKI_ERR_SUCCESS;
      OPENSSL_cleanse(&info, sizeof(info));
      if (!registration.started) {
        return "registration_unavailable";
      }

      std::unique_lock lock {mutex};
      if (!wake_worker.wait_for(lock, pairing_timeout, [&] {
            return interrupted() || registration.result.has_value();
          })) {
        return "registration_timeout";
      }
      if (interrupted() || registration.result == CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED) {
        canceled = true;
        return "";
      }
      if (registration.result != CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS || !valid_host_credentials(registration.credentials)) {
        return "registration_failed";
      }
      cancellable = false;
      lock.unlock();
      const auto nickname = host_label(std::string_view {registration.nickname.begin(), std::ranges::find(registration.nickname, '\0')});
      try {
        return command.persist(registration.credentials, nickname) ? "" : "credential_store_failed";
      } catch (...) {
        return "credential_store_failed";
      }
    }

    /** @brief Publish a native session callback without invoking Chiaki under the adapter mutex. */
    static void on_session(ChiakiEvent *event, void *user) {
      auto &self = *static_cast<impl_t *>(user);
      const auto generation = self.controller_generation.load();
      if (event->type == CHIAKI_EVENT_RUMBLE) {
        self.send_feedback(generation, platf::gamepad_feedback_msg_t::make_rumble(0, event->rumble.left * 257U, event->rumble.right * 257U));
        return;
      }
      if (event->type == CHIAKI_EVENT_LED_COLOR) {
        self.send_feedback(generation, platf::gamepad_feedback_msg_t::make_rgb_led(0, event->led_state[0], event->led_state[1], event->led_state[2]));
        return;
      }
      if (event->type == CHIAKI_EVENT_TRIGGER_EFFECTS) {
        self.send_feedback(generation, trigger_feedback(event->trigger_effects));
        return;
      }
      const std::scoped_lock lock {self.mutex};
      switch (event->type) {
        case CHIAKI_EVENT_CONNECTED:
          self.connected_event = true;
          break;
        case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
          self.session_status.login_pin_required = true;
          break;
        case CHIAKI_EVENT_QUIT:
          self.quit_event = event->quit.reason;
          self.session_status.login_pin_required = false;
          break;
        default:
          return;
      }
      self.wake_worker.notify_all();
    }

    /** @brief Check a native session generation while holding controller_mutex. */
    bool has_controller(std::uint64_t generation) const {
      return generation && controller_session && generation == controller_generation.load();
    }

    /** @brief Pass generated feedback to the router without holding any native session lock. */
    void send_feedback(std::uint64_t generation, const platf::gamepad_feedback_msg_t &message) {
      if (!generation) {
        return;
      }
      try {
        host_controller_feedback_t receiver;
        {
          const std::scoped_lock lock {feedback_mutex};
          receiver = controller_feedback;
        }
        if (receiver) {
          receiver(generation, message);
        }
      } catch (...) {
        // A feedback callback cannot unwind through a Chiaki worker.
      }
    }

    /** @brief Join the current session outside the adapter mutex, then clear its callback state. */
    void close_session() {
      std::uint64_t generation {};
      {
        const std::scoped_lock lock {controller_mutex};
        generation = controller_generation.exchange(0);
        if (controller_session) {
          controller.reset();
          chiaki_session_set_controller_state(controller_session, &controller.state);
          controller_session = nullptr;
        }
      }
      send_feedback(generation, platf::gamepad_feedback_msg_t::make_rumble(0, 0, 0));
      send_feedback(generation, trigger_feedback(ChiakiTriggerEffectsEvent {.type_left = 0x05, .type_right = 0x05, .left = {}, .right = {}}));
      active_session.reset();
      media_activity.video.store({}, std::memory_order_relaxed);
      media_activity.audio.store({}, std::memory_order_relaxed);
      const std::scoped_lock lock {mutex};
      connected_event = false;
      quit_event.reset();
      if (login_pin) {
        OPENSSL_cleanse(login_pin->data(), login_pin->size());
        login_pin.reset();
      }
      session_status.login_pin_required = false;
      session_status.generation = 0;
      session_status.media = false;
    }

    /** @brief Remove retained connection details on disconnect or adapter destruction. */
    void forget_connection() {
      if (remembered) {
        clear_credentials(remembered->credentials);
        remembered.reset();
      }
    }

    /** @brief Start the requested PS5 session mode using privately loaded registration keys. */
    const char *open_session(const host_connection_t &host) {
      auto native = std::make_unique<session_t>(media_activity);
      ChiakiConnectInfo info {};
      info.ps5 = true;
      info.host = host.address.c_str();
      std::ranges::copy(host.credentials.registration_key, info.regist_key);
      std::ranges::copy(host.credentials.session_key, info.morning);
      info.audio_video_disabled = host.media ? CHIAKI_NONE_DISABLED : CHIAKI_AUDIO_VIDEO_DISABLED;
      info.enable_dualsense = true;
      if (host.media) {
        const auto resolution = host.quality.height == 360 ? CHIAKI_VIDEO_RESOLUTION_PRESET_360p :
                                host.quality.height == 540 ? CHIAKI_VIDEO_RESOLUTION_PRESET_540p :
                                host.quality.height == 720 ? CHIAKI_VIDEO_RESOLUTION_PRESET_720p :
                                                             CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
        chiaki_connect_video_profile_preset(&info.video_profile, resolution, host.quality.fps == 30 ? CHIAKI_VIDEO_FPS_PRESET_30 : CHIAKI_VIDEO_FPS_PRESET_60);
        if (host.quality.bitrate_kbps) {
          info.video_profile.bitrate = host.quality.bitrate_kbps;
        }
        info.video_profile.codec = host.quality.codec == remote_codec_e::hevc ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
        info.video_profile_auto_downgrade = true;
        info.enable_idr_on_fec_failure = true;
      }
      native->initialized = chiaki_session_init(&native->session, &info, &log) == CHIAKI_ERR_SUCCESS;
      OPENSSL_cleanse(&info, sizeof(info));
      if (!native->initialized) {
        return "session_init_failed";
      }
      chiaki_session_set_event_cb(&native->session, &impl_t::on_session, this);
      ChiakiCtrlDisplaySink display {native.get(), &session_t::on_display};
      chiaki_session_ctrl_set_display_sink(&native->session, &display);
      if (host.media) {
        native->media = std::make_shared<remote_media_session_t>(host.host_id, host.quality.codec);
        chiaki_session_set_video_sample_cb(&native->session, &session_t::on_video, native.get());
        ChiakiAudioSink audio {native.get(), &session_t::on_audio_header, &session_t::on_audio_frame};
        chiaki_session_set_audio_sink(&native->session, &audio);
      }
      std::unique_lock lock {mutex};
      if (interrupted()) {
        return "";
      }
      native->started = chiaki_session_start(&native->session) == CHIAKI_ERR_SUCCESS;
      if (!native->started) {
        return "session_start_failed";
      }
      active_session = std::move(native);

      const auto deadline = clock_t::now() + connection_timeout;
      while (true) {
        if (interrupted()) {
          return "";
        }
        const auto now = clock_t::now();
        const auto idle = idle_deadline();
        if (now >= idle) {
          return "idle_timeout";
        }
        if (quit_event) {
          return session_error(*quit_event);
        }
        if (connected_event) {
          cancellable = false;
          session_status.state = host_session_state_e::connected;
          session_status.login_pin_required = false;
          session_status.media = static_cast<bool>(active_session->media);
          if (active_session->media) {
            activate_remote_media(active_session->media);
          }
          {
            const std::scoped_lock controller_lock {controller_mutex};
            controller_session = &active_session->session;
            session_status.generation = next_generation++;
            controller_generation.store(session_status.generation);
          }
          connected_since = now;
          if (!downstream_connected && !idle_since) {
            idle_since = now;
          }
          return "";
        }
        if (now >= deadline) {
          return "connection_timeout";
        }
        if (!login_pin) {
          wake_worker.wait_until(lock, std::min(deadline, idle));
          continue;
        }
        auto pin = *login_pin;
        OPENSSL_cleanse(login_pin->data(), login_pin->size());
        login_pin.reset();
        lock.unlock();
        const auto result = chiaki_session_set_login_pin(&active_session->session, pin.data(), pin.size());
        OPENSSL_cleanse(pin.data(), pin.size());
        if (result != CHIAKI_ERR_SUCCESS) {
          return "login_pin_failed";
        }
        lock.lock();
      }
    }

    /** @brief Open a new session or restart the retained connection without sending a standby request. */
    const char *connect(const command_t &command) {
      if (!command.automatic) {
        const std::scoped_lock lock {mutex};
        forget_connection();
        remembered = command.host;
      }
      close_session();
      const auto error = open_session(command.host);
      if (std::string_view {error} == "idle_timeout") {
        disconnect();
        return error;
      }
      {
        const std::scoped_lock lock {mutex};
        if (session_status.state == host_session_state_e::connected) {
          return error;
        }
      }
      close_session();
      const std::scoped_lock lock {mutex};
      if (interrupted()) {
        forget_connection();
        session_status = {};
        return "";
      }
      cancellable = false;
      session_status.state = host_session_state_e::failed;
      session_status.error = error;
      if (command.automatic && can_retry(error)) {
        schedule_retry();
      }
      return error;
    }

    /** @brief Close the selected session and discard its retained credentials. */
    void disconnect() {
      {
        const std::scoped_lock lock {mutex};
        session_status.state = host_session_state_e::stopping;
      }
      close_session();
      const std::scoped_lock lock {mutex};
      forget_connection();
      session_status = {};
      retry_at.reset();
      idle_since.reset();
      connected_since.reset();
      standby_requested = false;
      retries = 0;
    }

    /** @brief Record an unsolicited remote session exit without treating it as a power observation. */
    void handle_quit(ChiakiQuitReason reason) {
      close_session();
      const std::scoped_lock lock {mutex};
      if (connected_since && clock_t::now() - *connected_since >= stable_connection_time) {
        retries = 0;
      }
      connected_since.reset();
      if (chiaki_quit_reason_is_error(reason)) {
        session_status.state = host_session_state_e::failed;
        session_status.error = session_error(reason);
        if (!standby_requested && can_retry(session_status.error)) {
          schedule_retry();
        }
      } else {
        session_status = {};
        idle_since.reset();
        forget_connection();
      }
      standby_requested = false;
    }

    /** @brief Execute a command on the worker and return its non-secret result fields. */
    host_operation_status_t execute(const command_t &command) {
      if (command.operation != host_operation_e::disconnect && !chiaki_available()) {
        if (starts_session(command.operation)) {
          const std::scoped_lock lock {mutex};
          session_status.state = host_session_state_e::failed;
          session_status.error = "chiaki_unavailable";
        }
        return {.error = "chiaki_unavailable"};
      }
      switch (command.operation) {
        case host_operation_e::discover:
          return discover(command);
        case host_operation_e::pair:
          return {.error = pair(command)};
        case host_operation_e::wake:
          if (!commit()) {
            return {};
          }
          return {.error = chiaki_discovery_wakeup(&log, nullptr, command.host.address.c_str(), *wake_credential(command.host.credentials), true) == CHIAKI_ERR_SUCCESS ? "" : "wake_send_failed"};
        case host_operation_e::connect:
        case host_operation_e::reconnect:
          return {.error = connect(command)};
        case host_operation_e::disconnect:
          disconnect();
          return {};
        case host_operation_e::standby:
          if (!commit()) {
            return {};
          }
          if (!active_session || chiaki_session_goto_bed(&active_session->session) != CHIAKI_ERR_SUCCESS) {
            return {.error = "standby_send_failed"};
          }
          {
            const std::scoped_lock lock {mutex};
            standby_requested = true;
          }
          return {};
      }
      return {.error = "invalid_operation"};
    }

    /** @brief Run host commands serially and handle native session events while idle. */
    void run() {
      std::unique_lock lock {mutex};
      while (!closing) {
        if (!pending_disconnect && quit_event) {
          const auto reason = *quit_event;
          lock.unlock();
          handle_quit(reason);
          lock.lock();
          continue;
        }
        const auto idle = idle_deadline();
        if (!pending_disconnect && clock_t::now() >= idle) {
          lock.unlock();
          disconnect();
          lock.lock();
          continue;
        }
        if (!pending_disconnect && !pending) {
          const auto retry = retry_at.value_or(clock_t::time_point::max());
          if (clock_t::now() < retry) {
            auto next = std::min(idle, retry);
            if (active_session && active_session->media) {
              if (active_session->media->take_idr_request()) {
                lock.unlock();
                chiaki_session_request_idr(&active_session->session);
                lock.lock();
                continue;
              }
              next = std::min(next, clock_t::now() + 100ms);
            }
            if (next == clock_t::time_point::max()) {
              wake_worker.wait(lock);
            } else {
              wake_worker.wait_until(lock, next);
            }
            continue;
          }
          auto command = std::make_unique<command_t>();
          command->operation = host_operation_e::reconnect;
          command->host = *remembered;
          command->automatic = true;
          enqueue(std::move(command));
        }
        auto command = pending_disconnect ? std::move(pending_disconnect) : std::move(pending);
        std::ranges::find(history, command->id, &host_operation_status_t::id)->state = host_operation_state_e::running;
        if (starts_session(command->operation)) {
          session_status = command->connection_status();
          retry_at.reset();
          standby_requested = false;
          if (!command->automatic) {
            idle_since.reset();
            retries = 0;
          }
        }
        current = command.get();
        cancellable = command->operation != host_operation_e::disconnect;
        canceled = false;
        lock.unlock();
        host_operation_status_t result;
        try {
          result = execute(*command);
        } catch (...) {
          result.error = "internal_error";
          if (starts_session(command->operation)) {
            close_session();
            const std::scoped_lock status_lock {mutex};
            if (interrupted()) {
              forget_connection();
              session_status = {};
            } else {
              session_status.state = host_session_state_e::failed;
              session_status.error = result.error;
              cancellable = false;
            }
          }
        }
        lock.lock();
        auto &status = *std::ranges::find(history, command->id, &host_operation_status_t::id);
        if (interrupted() && cancellable) {
          status.state = host_operation_state_e::canceled;
        } else {
          status.state = result.error.empty() ? host_operation_state_e::succeeded : host_operation_state_e::failed;
          status.error = std::move(result.error);
          status.hosts = std::move(result.hosts);
        }
        current = nullptr;
        lock.unlock();
        command.reset();
        lock.lock();
      }
      lock.unlock();
      close_session();
      lock.lock();
      forget_connection();
    }

    /** @brief Cancel the queued operation while holding the mutex. */
    void cancel_pending() {
      std::ranges::find(history, pending->id, &host_operation_status_t::id)->state = host_operation_state_e::canceled;
      pending.reset();
    }

    /** @brief Retain a new operation while preserving queued and running entries. */
    host_operation_id_t record(host_operation_e operation, host_operation_state_e state) {
      const auto id = next_id++;
      history.push_back({id, operation, state});
      while (history.size() > operation_history) {
        const auto oldest = std::ranges::find_if(history, [](const auto &entry) {
          return entry.state != host_operation_state_e::queued && entry.state != host_operation_state_e::running;
        });
        history.erase(oldest);
      }
      return id;
    }

    /** @brief Queue the new operation and wake the worker while holding the mutex. */
    host_operation_id_t enqueue(std::unique_ptr<command_t> command) {
      const auto id = command->id = record(command->operation, host_operation_state_e::queued);
      auto &queue = command->operation == host_operation_e::disconnect ? pending_disconnect : pending;
      queue = std::move(command);
      wake_worker.notify_all();
      return id;
    }

    /** @brief Stop the selected session before running any regular queued work. */
    host_operation_id_t submit_disconnect(std::unique_ptr<command_t> command) {
      const auto &id = command->host.host_id;
      if (pending_disconnect && pending_disconnect->host.host_id == id) {
        return pending_disconnect->id;
      }
      if (current && current->operation == host_operation_e::disconnect && current->host.host_id == id) {
        return current->id;
      }
      const bool queued_connection = pending && starts_session(pending->operation) && pending->host.host_id == id;
      if (queued_connection || (pending && pending->operation == host_operation_e::standby && pending->host.host_id == id)) {
        cancel_pending();
      }
      if (session_status.host_id != id || session_status.state == host_session_state_e::disconnected || (session_status.state == host_session_state_e::failed && pending && starts_session(pending->operation))) {
        return record(host_operation_e::disconnect, host_operation_state_e::succeeded);
      }
      if (current && starts_session(current->operation) && current->host.host_id == id && cancellable) {
        canceled = true;
      }
      retry_at.reset();
      return enqueue(std::move(command));
    }

    /** @brief Accept a validated command when it is compatible with the active session. */
    host_operation_id_t submit(std::unique_ptr<command_t> command, bool *reused = nullptr) {
      const std::scoped_lock lock {mutex};
      const auto operation = command->operation;
      if (closing) {
        return 0;
      }
      if (operation == host_operation_e::disconnect) {
        return submit_disconnect(std::move(command));
      }
      if (starts_session(operation)) {
        if (pending_disconnect || (current && current->operation == host_operation_e::disconnect)) {
          return 0;
        }
        const auto *attempt = pending ? pending.get() : current;
        const bool connecting = attempt && starts_session(attempt->operation);
        if (connecting && (attempt == pending.get() || (!interrupted() && !quit_event)) && same_connection(attempt->host, command->host)) {
          if (reused) {
            *reused = true;
          }
          return attempt->id;
        }
        const bool ending_session = standby_requested || (attempt && attempt->operation == host_operation_e::standby);
        const bool connected = session_status.state == host_session_state_e::connected && controller_generation.load() && !quit_event;
        if (operation == host_operation_e::connect && !connecting && !ending_session && connected && remembered && same_connection(*remembered, command->host)) {
          if (reused) {
            *reused = true;
          }
          return record(operation, host_operation_state_e::succeeded);
        }
      }
      if (pending || pending_disconnect || current) {
        return 0;
      }
      if (operation == host_operation_e::connect && (session_status.state == host_session_state_e::connected || (session_status.state == host_session_state_e::reconnecting && session_status.host_id != command->host.host_id))) {
        return 0;
      }
      if ((operation == host_operation_e::reconnect || operation == host_operation_e::standby) && session_status.host_id != command->host.host_id) {
        return 0;
      }
      if (operation == host_operation_e::standby && (session_status.state != host_session_state_e::connected || quit_event)) {
        return 0;
      }
      return enqueue(std::move(command));
    }
  };

  chiaki_host_t::chiaki_host_t():
      impl {std::make_unique<impl_t>()} {
  }

  chiaki_host_t::~chiaki_host_t() = default;

  host_operation_id_t chiaki_host_t::discover(std::string address, std::chrono::milliseconds timeout) {
    if ((!address.empty() && !valid_host_address(address)) || timeout < 1ms || timeout > 10s) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::discover;
    command->host.address = std::move(address);
    command->timeout = timeout;
    return impl->submit(std::move(command));
  }

  std::vector<discovered_host_t> chiaki_host_t::observe(const std::vector<std::string> &addresses) {
    if (addresses.empty()) {
      return {};
    }
    const std::scoped_lock lock {impl->probe_mutex};
    const auto now = clock_t::now();
    if (now >= impl->next_probe) {
      impl->next_probe = now + probe_interval;
      if (chiaki_available() && impl->probe.start(impl->log)) {
        for (const auto &address : addresses) {
          if (const auto ip = ipv4_address(address); ip && valid_host_address(address)) {
            impl->probe.send(discovery_address(*ip));
          }
        }
      }
    }
    return impl->probe.snapshot();
  }

  host_operation_id_t chiaki_host_t::pair(host_pairing_t pairing, host_registration_handler_t save_credentials) {
    if (!valid_host_address(pairing.address) || !valid_pin(pairing.pin, 8) || std::ranges::all_of(pairing.account_id, [](auto byte) {
          return byte == 0;
        }) ||
        !save_credentials) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::pair;
    command->pairing = std::move(pairing);
    command->persist = std::move(save_credentials);
    return impl->submit(std::move(command));
  }

  host_operation_id_t chiaki_host_t::pair_psn(std::string address, std::unique_ptr<psn_account::registration_t> registration, host_registration_handler_t persist) {
    if (!valid_host_address(address) || !registration || registration->access_token.empty() || registration->access_token.size() > max_psn_token || !persist ||
        std::ranges::all_of(registration->device_uid, [](auto byte) {
          return byte == 0;
        }) ||
        std::ranges::all_of(registration->account_id, [](auto byte) {
          return byte == 0;
        })) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::pair;
    command->host.address = std::move(address);
    command->timeout = 1200ms;
    command->psn = std::move(registration);
    command->persist = std::move(persist);
    return impl->submit(std::move(command));
  }

  host_operation_id_t chiaki_host_t::wake(host_connection_t host) {
    if (host.host_id.empty() || !valid_host_address(host.address) || !valid_host_credentials(host.credentials)) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::wake;
    command->host = std::move(host);
    return impl->submit(std::move(command));
  }

  host_operation_id_t chiaki_host_t::connect(host_connection_t host, bool *reused) {
    if (reused) {
      *reused = false;
    }
    if (host.host_id.empty() || !valid_host_address(host.address) || !valid_host_credentials(host.credentials)) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::connect;
    command->host = std::move(host);
    return impl->submit(std::move(command), reused);
  }

  host_operation_id_t chiaki_host_t::disconnect(std::string host_id) {
    if (host_id.empty()) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::disconnect;
    command->host.host_id = std::move(host_id);
    return impl->submit(std::move(command));
  }

  host_operation_id_t chiaki_host_t::reconnect(host_connection_t host, bool *reused) {
    if (reused) {
      *reused = false;
    }
    if (host.host_id.empty() || !valid_host_address(host.address) || !valid_host_credentials(host.credentials)) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::reconnect;
    command->host = std::move(host);
    return impl->submit(std::move(command), reused);
  }

  host_operation_id_t chiaki_host_t::standby(std::string host_id) {
    if (host_id.empty()) {
      return 0;
    }
    auto command = std::make_unique<impl_t::command_t>();
    command->operation = host_operation_e::standby;
    command->host.host_id = std::move(host_id);
    return impl->submit(std::move(command));
  }

  bool chiaki_host_t::submit_login_pin(std::string_view host_id, std::string pin) {
    const std::scoped_lock lock {impl->mutex};
    if (!valid_pin(pin, 4) || impl->session_status.host_id != host_id || !impl->session_status.login_pin_required || impl->interrupted()) {
      return false;
    }
    auto &buffer = impl->login_pin.emplace();
    std::memcpy(buffer.data(), pin.data(), buffer.size());
    OPENSSL_cleanse(pin.data(), pin.size());
    impl->session_status.login_pin_required = false;
    impl->wake_worker.notify_all();
    return true;
  }

  bool chiaki_host_t::cancel(host_operation_id_t id) {
    if (!id) {
      return false;
    }
    const std::scoped_lock lock {impl->mutex};
    if (impl->pending && impl->pending->id == id) {
      impl->cancel_pending();
    } else if (impl->current && impl->current->id == id && impl->cancellable && !impl->canceled) {
      impl->canceled = true;
    } else {
      return false;
    }
    impl->wake_worker.notify_all();
    return true;
  }

  void chiaki_host_t::set_retention(bool downstream_connected, std::uint32_t idle_timeout_seconds) {
    const std::scoped_lock lock {impl->mutex};
    if (downstream_connected) {
      impl->idle_since.reset();
    } else if (impl->downstream_connected) {
      impl->idle_since = clock_t::now();
    }
    impl->downstream_connected = downstream_connected;
    impl->idle_timeout = std::chrono::seconds {idle_timeout_seconds};
    impl->wake_worker.notify_all();
  }

  bool chiaki_host_t::set_controller(std::uint64_t generation, const platf::gamepad_state_t &state) {
    const std::scoped_lock lock {impl->controller_mutex};
    if (!impl->has_controller(generation)) {
      return false;
    }
    update_controller_buttons(impl->controller.state, state);
    return chiaki_session_set_controller_state(impl->controller_session, &impl->controller.state) == CHIAKI_ERR_SUCCESS;
  }

  void chiaki_host_t::set_controller_touch(std::uint64_t generation, const platf::gamepad_touch_t &touch) {
    const std::scoped_lock lock {impl->controller_mutex};
    if (impl->has_controller(generation) && impl->controller.touch(touch)) {
      chiaki_session_set_controller_state(impl->controller_session, &impl->controller.state);
    }
  }

  void chiaki_host_t::set_controller_motion(std::uint64_t generation, const platf::gamepad_motion_t &motion) {
    const std::scoped_lock lock {impl->controller_mutex};
    if (impl->has_controller(generation) && impl->controller.motion(motion)) {
      chiaki_session_set_controller_state(impl->controller_session, &impl->controller.state);
    }
  }

  void chiaki_host_t::reset_controller(std::uint64_t generation) {
    const std::scoped_lock lock {impl->controller_mutex};
    if (impl->has_controller(generation)) {
      impl->controller.reset();
      chiaki_session_set_controller_state(impl->controller_session, &impl->controller.state);
    }
  }

  void chiaki_host_t::set_controller_feedback(host_controller_feedback_t receiver) {
    const std::scoped_lock lock {impl->feedback_mutex};
    impl->controller_feedback = std::move(receiver);
  }

  std::optional<host_operation_status_t> chiaki_host_t::operation(host_operation_id_t id) const {
    const std::scoped_lock lock {impl->mutex};
    auto status = std::ranges::find(impl->history, id, &host_operation_status_t::id);
    return status != impl->history.end() ? std::optional {*status} : std::nullopt;
  }

  host_session_status_t chiaki_host_t::session() const {
    return snapshot(0).first;
  }

  std::pair<host_session_status_t, std::optional<host_operation_status_t>> chiaki_host_t::snapshot(host_operation_id_t id) const {
    const std::scoped_lock lock {impl->mutex};
    auto status = impl->session_status;
    const bool native_ready = !impl->quit_event && impl->controller_generation.load();
    const auto *stop = impl->pending_disconnect.get();
    if (!stop && impl->current && impl->current->operation == host_operation_e::disconnect) {
      stop = impl->current;
    }
    if (stop || (status.state == host_session_state_e::connected && !native_ready)) {
      status.state = host_session_state_e::stopping;
      if (stop) {
        status.host_id = stop->host.host_id;
      }
      status.error.clear();
      status.login_pin_required = false;
      status.generation = 0;
    } else if (const auto *queued = impl->pending.get(); queued && starts_session(queued->operation)) {
      status = queued->connection_status();
    }
    if (native_ready && status.host_id == impl->session_status.host_id) {
      const auto now = clock_t::now();
      const auto video = impl->media_activity.video.load(std::memory_order_relaxed);
      const auto audio = impl->media_activity.audio.load(std::memory_order_relaxed);
      status.video_connected = video != clock_t::time_point {} && now - video <= media_lifetime;
      status.audio_connected = audio != clock_t::time_point {} && now - audio <= media_lifetime;
      status.controller_connected = true;
      status.media = impl->session_status.media;
    } else {
      status.media = false;
    }
    const auto operation = id ? std::ranges::find(impl->history, id, &host_operation_status_t::id) : impl->history.end();
    return {std::move(status), operation != impl->history.end() ? std::optional {*operation} : std::nullopt};
  }
}  // namespace console
