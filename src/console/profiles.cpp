/**
 * @file src/console/profiles.cpp
 * @brief Save Console profiles and switch the live route independently of the Moonlight stream.
 */
#include "profiles.h"

#include "host_manager.h"
#include "remote_media.h"
#include "settings.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/input.h"
#include "src/logging.h"
#include "src/platform/linux/console.h"
#include "src/platform/linux/console_alsa.h"
#include "src/uuid.h"
#include "src/video.h"

#include <array>
#include <condition_variable>
#include <fstream>
#include <thread>

namespace console {
  namespace {
    using json = nlohmann::json;
    using namespace std::chrono_literals;
    std::atomic<std::shared_ptr<const route_t>> live {std::make_shared<route_t>()};  ///< Media and input snapshot.
    std::atomic<std::shared_ptr<const profile_menu_t>> menu {std::make_shared<profile_menu_t>()};  ///< Published menu.
    std::mutex mutex;  ///< Protects profile edits and transition state.
    std::weak_ptr<const json> output_encoder;  ///< Expires when the active encode loop exits or reinitializes.
    std::condition_variable_any changed;  ///< Wakes the worker for activation or shutdown.
    std::filesystem::path settings;  ///< Private profile settings path.
    std::map<std::string, route_t> catalog;  ///< Saved, validated routes.
    std::string selected, active, error;  ///< Persisted selection, published selection and last transition error.
    profile_stage_e stage {};  ///< Current step of the profile worker.
    std::uint64_t revision = 0, completed = 0;  ///< Requested and processed switch numbers.
    bool load_failed = false;  ///< Protect unreadable settings from being overwritten.
    bool resume_blocked = false;  ///< A deliberate host disconnect requires a new explicit activation.
    bool retry_capture = false;  ///< Check already-selected sources again after a failed connection.
    bool edit_failed = false;  ///< The last error occurred while editing a route.
    std::string disconnect_host;  ///< Host selected by a pending WebUI disconnect.
    std::function<void()> refresh;  ///< Current downstream IDR request.
    std::jthread worker;  ///< Serializes switch operations and host preparation.

    /** @brief Keep the last working route while testing an unsaved live edit. */
    struct live_edit_t {
      route_t draft;  ///< Candidate settings to publish for validation.
      std::shared_ptr<const route_t> previous;  ///< Route to restore if the edit fails or is canceled.
    };

    std::optional<live_edit_t> live_edit;  ///< Candidate associated with the current revision.

    /** @brief Publish menu changes without holding a lock in a media callback. */
    void update_menu(std::string message = {}, host_operation_id_t operation = 0) {
      auto next = std::make_shared<profile_menu_t>();
      next->dashboard_operation = operation;
      next->selected_id = selected;
      next->active_id = active;
      next->stage = stage;
      next->status = message.empty() ? error : std::move(message);
      if (!selected.empty()) {
        next->target = live_edit ? live_edit->draft.name : catalog.at(selected).name;
      }
      for (const auto &[id, route] : catalog) {
        next->rows.push_back(route);
      }
      menu.store(next);
    }

    /** @brief Serialize the current step for the WebUI. */
    const char *stage_name() {
      constexpr std::array names {"none", "preparing", "waking", "waiting_for_host", "disconnecting", "connecting", "opening_capture", "ready", "failed"};
      return names.at(static_cast<std::size_t>(stage));
    }

    /** @brief Start a new worker revision. Caller holds mutex. */
    void schedule_switch(bool retry = false) {
      ++revision;
      error.clear();
      edit_failed = false;
      retry_capture = retry;
      stage = profile_stage_e::preparing;
      update_menu();
      changed.notify_all();
    }

    /** @brief Convert a stored profile into its public configuration representation. */
    json encode(const route_t &route) {
      return {
        {"id", route.id},
        {"name", route.name},
        {"host_id", route.host_id},
        {"control_host", route.control_host},
        {"wake", route.wake},
        {"video", route.media.video},
        {"audio", route.media.audio},
        {"mode", platf::console::video_mode_json(route.media.mode)},
        {"mode_default", route.mode_default},
        {"audio_rate", route.audio_rate},
        {"remote_quality", remote_quality_json(route.remote_quality)},
        {"remote_video", route.remote_video},
        {"remote_audio", route.remote_audio},
        {"source_hud", route.source_hud}
      };
    }

    /**
     * @brief Check whether the route needs a live Remote Play connection.
     * @param route Profile being activated.
     * @return Whether the route requires remote input, video or audio.
     */
    bool requires_session(const route_t &route) {
      return route.control_host || route.remote_video || route.remote_audio;
    }

    /**
     * @brief Check whether an existing connection can serve the route.
     * @param route Profile being activated.
     * @param session Current Remote Play session.
     * @return Whether the connected host and media settings match the route.
     */
    bool matches_session(const route_t &route, const host_session_status_t &session) {
      return session.state == host_session_state_e::connected && session.host_id == route.host_id &&
             session.media == (route.remote_video || route.remote_audio) && (!session.media || session.quality == route.remote_quality);
    }

    /** @brief Check whether an in-flight connection can serve the same profile requirements. */
    bool matches_connecting_session(const route_t &route, const host_session_status_t &session) {
      return (session.state == host_session_state_e::connecting || session.state == host_session_state_e::reconnecting) && session.host_id == route.host_id &&
             session.requested_media == (route.remote_video || route.remote_audio) && (!session.requested_media || session.quality == route.remote_quality);
    }

    /** @brief Compare settings that determine whether live capture, input or the host must be reopened. */
    bool same_route(const route_t &a, const route_t &b) {
      return a.id == b.id && a.manual == b.manual && a.host_id == b.host_id && a.control_host == b.control_host &&
             a.remote_video == b.remote_video && a.remote_audio == b.remote_audio && ((!a.remote_video && !a.remote_audio) || a.remote_quality == b.remote_quality) &&
             a.media.video == b.media.video && (a.media.video.empty() || (a.mode_default == b.mode_default && (a.mode_default || a.media.mode == b.media.mode))) &&
             a.media.audio == b.media.audio && (a.media.audio.empty() || a.audio_rate == b.audio_rate);
    }

    /** @brief Check whether these routes can use the same host and native media settings. */
    bool same_host_requirements(const route_t &a, const route_t &b) {
      const auto a_media = a.remote_video || a.remote_audio;
      const auto b_media = b.remote_video || b.remote_audio;
      return a.host_id == b.host_id && requires_session(a) == requires_session(b) && a_media == b_media && (!a_media || a.remote_quality == b.remote_quality);
    }

    /** @brief Decode one profile and validate its local and remote source bindings. */
    route_t decode(const json &item) {
      route_t route;
      route.manual = false;
      route.id = item.value("id", std::string {});
      route.name = item.at("name").get<std::string>();
      route.host_id = item.value("host_id", std::string {});
      route.control_host = item.value("control_host", false);
      route.wake = item.value("wake", false);
      route.source_hud = item.value("source_hud", false);
      route.media.video = item.value("video", std::string {});
      route.media.audio = item.value("audio", std::string {});
      route.media.mode = platf::console::parse_video_mode(item.value("mode", json::object()));
      route.mode_default = item.value("mode_default", false);
      route.remote_quality = parse_remote_quality(item.value("remote_quality", json::object()));
      const auto rate = item.value("audio_rate", json(0));
      if (!rate.is_number_integer() || (rate != 0 && rate != 44100 && rate != 48000 && rate != 96000)) {
        throw std::invalid_argument("Unsupported audio capture rate");
      }
      route.audio_rate = rate.get<unsigned>();
      route.remote_video = item.value("remote_video", false);
      route.remote_audio = item.value("remote_audio", false);
      const bool invalid_name = route.name.empty() || route.name.size() > 96 || std::ranges::any_of(route.name, [](unsigned char c) {
                                  return c < 32 || c == 127;
                                });
      const bool conflicting_sources = (route.remote_audio && !route.media.audio.empty()) || (route.remote_video && !route.media.video.empty());
      if (invalid_name || conflicting_sources || !platf::console::valid_video_path(route.media.video) || !platf::console::valid_audio_input(route.media.audio) ||
          (route.media.video.empty() && route.media.mode != platf::console::video_mode_t {}) ||
          ((route.wake || requires_session(route)) && route.host_id.empty())) {
        throw std::invalid_argument("Invalid profile sources, name or host binding");
      }
      return route;
    }

    /** @brief Persist a replacement catalog and its selected ID before publishing either. */
    void save(const std::map<std::string, route_t> &next, const std::string &id) {
      if (load_failed || settings.empty()) {
        throw std::invalid_argument("Console profiles are unavailable");
      }
      auto rows = json::array();
      for (const auto &[key, route] : next) {
        rows.push_back(encode(route));
      }
      const json data {{"schema_version", 1}, {"profiles", rows}, {"selected", id}};
      if (data.dump(2).size() >= 512 * 1024) {
        throw std::invalid_argument("Profile catalog exceeds 512 KiB");
      }
      write_private_settings(settings, data);
    }

    /** @brief Publish sources together and invalidate old controller and encoder state. Caller holds mutex. */
    void publish(route_t route) {
      route.generation = live.load()->generation + 1;
      active = route.id;
      set_remote_media_route(route.host_id, route.generation, route.remote_video, route.remote_audio);
      live.store(std::make_shared<route_t>(std::move(route)));
      input::release_console_controller();
      if (refresh) {
        refresh();
      }
    }

    /** @brief Open the Dashboard route without changing Moonlight's stream. Caller holds mutex. */
    void publish_dashboard() {
      route_t dashboard;
      dashboard.manual = false;
      publish(std::move(dashboard));
    }

    /** @brief Refuse to publish work from an older request. Caller holds mutex. */
    void ensure_current(std::stop_token stop, std::uint64_t ticket) {
      if (stop.stop_requested() || ticket != revision) {
        throw std::invalid_argument("Profile activation superseded");
      }
    }

    /** @brief Update the Dashboard and WebUI once the current worker reaches a new step. */
    void set_stage(profile_stage_e next, std::stop_token stop, std::uint64_t ticket) {
      const std::lock_guard lock(mutex);
      ensure_current(stop, ticket);
      stage = next;
      update_menu();
    }

    /** @brief Publish the result of the current revision. Caller holds mutex. */
    void finish_switch(std::uint64_t ticket, profile_stage_e result, std::string failure = {}) {
      edit_failed = live_edit.has_value() && !failure.empty();
      live_edit.reset();
      disconnect_host.clear();
      error = std::move(failure);
      completed = ticket;
      stage = result;
      update_menu();
    }

    /**
     * @brief Run a host command for the current switch, draining canceled work before the next switch.
     * @param command Host management command fields.
     * @param stop Worker shutdown token.
     * @param ticket Profile revision that requested the command.
     * @param opened_session Receives the generation of a newly connected session owned by this request, if any.
     * @param expected_session Restrict rollback disconnect to the session created by the failed edit.
     * @return Successful host operation result.
     */
    host_operation_status_t await_host(const json &command, std::stop_token stop, std::uint64_t ticket, std::uint64_t *opened_session = nullptr, std::uint64_t expected_session = 0) {
      auto &adapter = host_adapter();
      const auto is_current = [&] {
        const std::lock_guard lock(mutex);
        return !stop.stop_requested() && ticket == revision && (!expected_session || adapter.session().generation == expected_session);
      };
      const auto result = host_command(command, is_current);
      const auto id = result.at("operation").get<host_operation_id_t>();
      const auto reused = result.value("operation_reused", false);
      std::unique_lock lock(mutex);
      bool superseded = false;
      for (;;) {
        const bool stopping = stop.stop_requested();
        if (!superseded && (stopping || ticket != revision)) {
          superseded = true;
          if (!reused) {
            adapter.cancel(id);
          }
        }
        if (stopping || (superseded && reused)) {
          throw std::invalid_argument("Profile activation superseded");
        }
        const auto [session, operation] = opened_session && !reused ? adapter.snapshot(id) : std::pair {host_session_status_t {}, adapter.operation(id)};
        if (operation && (operation->state == host_operation_state_e::queued || operation->state == host_operation_state_e::running)) {
          changed.wait_for(lock, stop, 100ms, [&] {
            return !superseded && ticket != revision;
          });
          continue;
        }
        if (superseded) {
          throw std::invalid_argument("Profile activation superseded");
        }
        if (!operation || operation->state != host_operation_state_e::succeeded) {
          throw std::invalid_argument(operation && !operation->error.empty() ? operation->error : "Host operation ended");
        }
        if (opened_session && !reused && session.state == host_session_state_e::connected && command.at("id") == session.host_id) {
          *opened_session = session.generation;
        }
        return *operation;
      }
    }

    /** @brief Wait for a woken console to advertise readiness before starting its Remote Play connection. */
    void wait_until_awake(const std::string &id, std::stop_token stop, std::uint64_t ticket) {
      const auto hosts = host_status().at("hosts");
      const auto host = std::ranges::find_if(hosts, [&](const json &row) {
        return row.at("id") == id;
      });
      if (host == hosts.end()) {
        throw std::invalid_argument("Unknown host");
      }
      const auto address = host->at("address").get<std::string>();
      const auto deadline = std::chrono::steady_clock::now() + 35s;
      while (std::chrono::steady_clock::now() < deadline && !stop.stop_requested()) {
        const auto reply = await_host({{"action", "discover"}, {"address", address}}, stop, ticket);
        if (std::ranges::any_of(reply.hosts, [&](const auto &found) {
              return found.address == address && found.power == host_power_e::on;
            })) {
          return;
        }
      }
      throw std::invalid_argument("Timed out waiting for the PlayStation to wake");
    }

    /**
     * @brief Reuse a compatible Remote Play link, or prepare the requested replacement.
     * @param route Profile being prepared.
     * @param stop Worker shutdown token.
     * @param ticket Profile revision that requested the connection.
     * @param opened_session Track any new session while preserving existing links when the previous route had no Remote Play session.
     */
    void prepare_host(const route_t &route, std::stop_token stop, std::uint64_t ticket, std::uint64_t *opened_session = nullptr) {
      if (route.host_id.empty()) {
        return;
      }
      auto session = host_adapter().session();
      if (matches_session(route, session)) {
        return;
      }
      if (route.wake && !matches_connecting_session(route, session) && (session.host_id != route.host_id || session.state != host_session_state_e::connected)) {
        set_stage(profile_stage_e::waking, stop, ticket);
        await_host({{"action", "wake"}, {"id", route.host_id}}, stop, ticket);
        if (requires_session(route)) {
          set_stage(profile_stage_e::waiting_for_host, stop, ticket);
          wait_until_awake(route.host_id, stop, ticket);
        }
      }
      if (!requires_session(route)) {
        return;
      }
      session = host_adapter().session();
      if (matches_session(route, session)) {
        return;
      }
      if (!opened_session && !session.host_id.empty() && !matches_connecting_session(route, session)) {
        set_stage(profile_stage_e::disconnecting, stop, ticket);
        await_host({{"action", "disconnect"}, {"id", session.host_id}}, stop, ticket);
      }
      set_stage(profile_stage_e::connecting, stop, ticket);
      await_host({{"action", "connect"}, {"id", route.host_id}, {"media", route.remote_video || route.remote_audio}, {"remote_quality", remote_quality_json(route.remote_quality)}}, stop, ticket, opened_session);
    }

    /** @brief Wait for affected capture sources to produce media for the newly published generation. */
    void await_capture(const route_t &route, const route_t &previous, std::stop_token stop, std::uint64_t ticket) {
      const bool video = !route.media.video.empty() && (route.id != previous.id || route.media.video != previous.media.video ||
                                                        route.mode_default != previous.mode_default || route.media.mode != previous.media.mode);
      const bool audio = config::audio.stream && !route.media.audio.empty() && (route.id != previous.id || route.media.audio != previous.media.audio || route.audio_rate != previous.audio_rate);
      const bool remote_changed = route.host_id != previous.host_id || route.remote_quality != previous.remote_quality;
      const bool remote_video = route.remote_video && (remote_changed || !previous.remote_video);
      const bool remote_audio = route.remote_audio && (remote_changed || !previous.remote_audio);
      if ((!video && !audio && !remote_video && !remote_audio) || !console_stream_connected()) {
        return;
      }
      set_stage(profile_stage_e::opening_capture, stop, ticket);
      const auto deadline = std::chrono::steady_clock::now() + 12s;
      std::unique_lock lock(mutex);
      std::string capture_error;
      while (console_stream_connected()) {
        ensure_current(stop, ticket);
        bool video_ready = !video;
        if (video) {
          const auto status = platf::console::video_status();
          if (status.at("route_generation") == route.generation && status.at("path") == route.media.video) {
            video_ready = status.at("state") == "streaming";
            if (status.at("error").is_string()) {
              capture_error = status.at("error").get<std::string>();
            }
            if (status.at("state") == "open_failed") {
              throw std::invalid_argument(capture_error.empty() ? "Could not open the selected capture device" : capture_error);
            }
          }
        }
        const bool audio_ready = !audio || !platf::console::alsa_capture_t::status(route.generation).is_null();
        const auto remote = remote_video || remote_audio ? remote_media_status(route.host_id, route.generation) : json::object();
        if (video_ready && audio_ready && (!remote_video || remote.contains("width")) && (!remote_audio || remote.contains("sample_rate"))) {
          return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          throw std::invalid_argument(capture_error.empty() ? "Timed out waiting for the selected source to deliver media" : capture_error);
        }
        changed.wait_for(lock, stop, 100ms, [&] {
          return ticket != revision;
        });
      }
    }

    /** @brief Prepare the host outside the media and catalog locks, then commit or fall back to Dashboard. */
    void switch_routes(std::stop_token stop) {
      std::unique_lock lock(mutex);
      while (!stop.stop_requested()) {
        changed.wait(lock, stop, [] {
          return completed != revision;
        });
        if (stop.stop_requested()) {
          break;
        }
        const auto ticket = revision;
        const auto edit = live_edit;
        const auto previous = edit ? edit->previous : live.load();
        auto next = edit ? edit->draft : (selected.empty() ? route_t {} : catalog.at(selected));
        const auto host_to_disconnect = disconnect_host;
        const bool reconfigure = !same_route(next, *previous);
        const bool retry = retry_capture;
        const bool host_stopped = resume_blocked && next.host_id == previous->host_id;
        const bool host_changed = !same_host_requirements(next, *previous);
        if (!host_to_disconnect.empty() || (!edit && next.id != previous->id) ||
            (edit && requires_session(next) && host_changed)) {
          if (!live.load()->id.empty() || live.load()->manual) {
            publish_dashboard();
          }
        }
        lock.unlock();
        std::string failure;
        std::uint64_t opened_session = 0;
        try {
          if (!host_to_disconnect.empty()) {
            set_stage(profile_stage_e::disconnecting, stop, ticket);
            await_host({{"action", "disconnect"}, {"id", host_to_disconnect}}, stop, ticket);
          } else {
            if ((!edit || host_changed) && !host_stopped) {
              prepare_host(next, stop, ticket, edit && !requires_session(*previous) ? &opened_session : nullptr);
            }
            {
              const std::lock_guard guard(mutex);
              ensure_current(stop, ticket);
              if (reconfigure || !same_route(next, *live.load())) {
                publish(next);
              }
              next.generation = live.load()->generation;
            }
            if (reconfigure || retry) {
              auto sources = retry ? route_t {} : *previous;
              auto capture = next;
              if (host_stopped) {
                capture.remote_video = capture.remote_audio = false;
              }
              await_capture(capture, sources, stop, ticket);
            }
            if (edit) {
              const std::lock_guard guard(mutex);
              ensure_current(stop, ticket);
              auto updated = catalog;
              updated[next.id] = edit->draft;
              save(updated, selected);
              catalog = std::move(updated);
              live.store(std::make_shared<route_t>(next));
              if (next.host_id != previous->host_id) {
                resume_blocked = false;
              }
              finish_switch(ticket, profile_stage_e::ready);
            }
          }
        } catch (const std::exception &e) {
          failure = e.what();
        }
        if (edit && !failure.empty() && opened_session && host_adapter().session().generation == opened_session) {
          try {
            set_stage(profile_stage_e::disconnecting, stop, ticket);
            await_host({{"action", "disconnect"}, {"id", next.host_id}}, stop, ticket, nullptr, opened_session);
          } catch (const std::exception &e) {
            if (host_adapter().session().generation == opened_session) {
              failure += "; could not stop the temporary Remote Play session: ";
              failure += e.what();
            }
          }
        } else if (edit && !failure.empty() && host_changed && !host_stopped && requires_session(*previous)) {
          try {
            const auto session = host_adapter().session();
            if (!session.host_id.empty() && session.host_id != previous->host_id && session.host_id != next.host_id) {
              throw std::invalid_argument("A different PlayStation is now selected");
            }
            prepare_host(*previous, stop, ticket);
          } catch (const std::exception &e) {
            failure += "; could not restore the previous Remote Play session: ";
            failure += e.what();
          }
        }
        lock.lock();
        if (ticket == revision && ticket != completed && !stop.stop_requested()) {
          if (!failure.empty()) {
            if (edit && live.load() != previous) {
              publish(*previous);
            } else if (!edit && host_to_disconnect.empty() && (!active.empty() || live.load()->manual)) {
              publish_dashboard();
            }
          }
          const auto result = failure.empty() ? (host_to_disconnect.empty() ? profile_stage_e::ready : profile_stage_e::none) : profile_stage_e::failed;
          finish_switch(ticket, result, std::move(failure));
        }
      }
    }
  }  // namespace

  std::shared_ptr<const route_t> active_route() {
    return live.load();
  }

  std::shared_ptr<const platf::console::media_selection_t> route_media(const std::shared_ptr<const route_t> &route) {
    return route->manual ? platf::console::media_selection() : std::shared_ptr<const platf::console::media_selection_t>(route, &route->media);
  }

  std::shared_ptr<const profile_menu_t> profile_menu() {
    return menu.load();
  }

  void dashboard_profile_action(route_t profile, std::string action) {
    task_pool.push([profile = std::move(profile), action = std::move(action)] {
      std::string message;
      host_operation_id_t operation = 0;
      try {
        if (action == "activate") {
          profile_command({{"action", "activate"}, {"id", profile.id}});
          return;
        }
        const auto response = host_command({{"action", action}, {"id", profile.host_id}, {"media", profile.remote_video || profile.remote_audio}, {"remote_quality", remote_quality_json(profile.remote_quality)}, {"confirmed", action == "standby"}});
        operation = response.at("operation").get<host_operation_id_t>();
        message = action + " - " + profile.name;
      } catch (const std::exception &e) {
        message = e.what();
      }
      const std::lock_guard lock(mutex);
      update_menu(std::move(message), operation);
    });
  }

  void start_profiles(const std::filesystem::path &path) {
    const std::lock_guard lock(mutex);
    settings = path;
    catalog.clear();
    selected.clear();
    active.clear();
    error.clear();
    stage = profile_stage_e::none;
    revision = completed = 0;
    resume_blocked = false;
    retry_capture = false;
    edit_failed = false;
    disconnect_host.clear();
    live_edit.reset();
    live.store(std::make_shared<route_t>());
    load_failed = false;
    try {
      if (std::filesystem::exists(path)) {
        if (std::filesystem::file_size(path) > 512 * 1024) {
          throw std::invalid_argument("Profile catalog exceeds 512 KiB");
        }
        std::ifstream file(path);
        const auto data = json::parse(file);
        if (data.at("schema_version") != 1 || !data.at("profiles").is_array()) {
          throw std::invalid_argument("Invalid profile settings version");
        }
        for (const auto &item : data.at("profiles")) {
          const auto route = decode(item);
          if (route.id.empty() || !catalog.emplace(route.id, route).second) {
            throw std::invalid_argument("Invalid profile ID");
          }
        }
        selected = data.at("selected").get<std::string>();
        if (!selected.empty() && !catalog.contains(selected)) {
          throw std::invalid_argument("Unknown saved profile");
        }
      }
    } catch (const std::exception &) {
      catalog.clear();
      selected.clear();
      load_failed = true;
      error = "Unable to load Console profiles";
      stage = profile_stage_e::failed;
      BOOST_LOG(warning) << error;
    }
    if (!selected.empty()) {
      schedule_switch();
    } else {
      update_menu();
    }
    worker = std::jthread(switch_routes);
  }

  void stop_profiles() {
    if (worker.joinable()) {
      worker.request_stop();
      changed.notify_all();
      worker.join();
      const std::lock_guard lock(mutex);
      refresh = {};
      live.store(std::make_shared<route_t>());
      menu.store(std::make_shared<profile_menu_t>());
    }
  }

  void resume_profile() {
    const std::lock_guard lock(mutex);
    if (selected.empty() || revision != completed || resume_blocked || !worker.joinable()) {
      return;
    }
    const auto &route = catalog.at(selected);
    if (!requires_session(route) || matches_session(route, host_adapter().session())) {
      return;
    }
    schedule_switch();
  }

  void cancel_pending_profile_for_host(std::string_view host_id) {
    const std::lock_guard lock(mutex);
    if (selected.empty()) {
      return;
    }
    const auto &route = live_edit ? live_edit->draft : catalog.at(selected);
    if (route.host_id != host_id) {
      return;
    }
    if (resume_blocked && revision == completed) {
      return;
    }
    resume_blocked = catalog.at(selected).host_id == host_id;
    if (revision != completed && live_edit) {
      if (live.load() != live_edit->previous) {
        publish(*live_edit->previous);
      }
    }
    finish_switch(++revision, profile_stage_e::none);
    changed.notify_all();
  }

  bool profile_uses_host(const std::string &id) {
    const std::lock_guard lock(mutex);
    return (live_edit && live_edit->draft.host_id == id) || std::ranges::any_of(catalog, [&](const auto &entry) {
             return entry.second.host_id == id;
           });
  }

  void set_route_refresh(std::function<void()> callback) {
    const std::lock_guard lock(mutex);
    refresh = std::move(callback);
  }

  std::shared_ptr<const nlohmann::json> observe_output_encoder(const video::encoder_t &encoder, const video::config_t &config) {
    if (!config::video.console_mode()) {
      return {};
    }
    const auto fps = video::framerate_to_rational(config);
    const auto status = std::make_shared<const json>(json {
      {"backend", encoder.name},
      {"codec", encoder.codec_from_config(config).name},
      {"width", config.width},
      {"height", config.height},
      {"fps_num", fps.num},
      {"fps_den", fps.den}
    });
    const std::lock_guard lock(mutex);
    output_encoder = status;
    return status;
  }

  nlohmann::json profile_status() {
    const std::lock_guard lock(mutex);
    auto rows = json::array();
    for (const auto &[id, route] : catalog) {
      rows.push_back(encode(route));
    }
    const auto route = live.load();
    const auto encoder = output_encoder.lock();
    return {
      {"output_encoder", encoder ? *encoder : json(nullptr)},
      {"profiles", rows},
      {"active", active},
      {"selected", selected},
      {"generation", route->generation},
      {"revision", revision},
      {"switching", revision != completed},
      {"stage", stage_name()},
      {"error", error},
      {"edit_failed", edit_failed},
      {"reconfiguring", live_edit.has_value()},
      {"manual", route->manual},
      {"remote_play_media", true},
      {"downstream_connected", console_stream_connected()},
      {"remote_actual", remote_media_status(route->host_id, route->generation)},
      {"capture_audio", platf::console::alsa_capture_t::status(route->generation)}
    };
  }

  nlohmann::json profile_command(const nlohmann::json &body) {
    const std::lock_guard edit(catalog_edits());
    const auto action = body.at("action").get<std::string>();
    auto id = body.value("id", std::string {});
    std::optional<route_t> draft;
    if (action == "remove" && !id.empty() && std::filesystem::exists(config::stream.file_apps)) {
      std::ifstream file(config::stream.file_apps);
      const auto apps = json::parse(file).at("apps");
      if (std::ranges::any_of(apps, [&](const json &app) {
            return app.value("console-profile", std::string {}) == id;
          })) {
        throw std::invalid_argument("Remove this profile from its Moonlight application before deleting it");
      }
    }
    if (action == "save") {
      draft = decode(body);
      if (!draft->host_id.empty()) {
        const auto hosts = host_status().at("hosts");
        if (std::ranges::none_of(hosts, [&](const json &host) {
              return host.at("id") == draft->host_id && host.at("registered") == true;
            })) {
          throw std::invalid_argument("Choose a registered host");
        }
      }
    }
    const std::lock_guard lock(mutex);
    if (action == "dashboard" || action == "disconnect") {
      const bool disconnect = action == "disconnect";
      if (disconnect && (id.empty() || id != selected || body.at("revision") != revision)) {
        return {{"status", true}, {"id", id}};
      }
      std::string host_id;
      if (disconnect) {
        host_id = catalog.at(id).host_id;
        if (live_edit && host_adapter().session().host_id == live_edit->draft.host_id) {
          host_id = live_edit->draft.host_id;
        }
      }
      if (!selected.empty()) {
        save(catalog, {});
      }
      selected.clear();
      live_edit.reset();
      resume_blocked = false;
      disconnect_host = host_id;
      error.clear();
      edit_failed = false;
      if (!active.empty() || live.load()->manual) {
        publish_dashboard();
      }
      platf::console::open_dashboard();
      if (disconnect_host.empty()) {
        completed = ++revision;
        stage = profile_stage_e::none;
        update_menu();
        changed.notify_all();
      } else {
        schedule_switch();
      }
    } else if (action == "activate") {
      if (!id.empty() && !catalog.contains(id)) {
        throw std::invalid_argument("Unknown profile");
      }
      if (id == selected && disconnect_host.empty()) {
        if (revision != completed) {
          return {{"status", true}, {"id", id}};
        }
        const auto current = live.load();
        const bool ready = current->id == id && (!id.empty() || current->manual) && error.empty() &&
                           (!requires_session(*current) || matches_session(*current, host_adapter().session()));
        if (ready) {
          platf::console::show_profile_video();
          return {{"status", true}, {"id", id}};
        }
      }
      save(catalog, id);
      const bool retry = selected == id && !error.empty() && !edit_failed;
      selected = id;
      live_edit.reset();
      disconnect_host.clear();
      resume_blocked = false;
      platf::console::show_profile_video();
      schedule_switch(retry);
    } else {
      auto next = catalog;
      if (!id.empty() && !next.contains(id)) {
        throw std::invalid_argument("Unknown profile ID");
      }
      if (draft) {
        if (id.empty()) {
          id = uuid_util::uuid_t::generate().string();
        }
        draft->id = id;
        if (id == selected || id == active) {
          if (revision != completed) {
            throw std::invalid_argument("Wait for the profile change to finish before editing it");
          }
          const bool updated = encode(next.at(id)) != encode(*draft);
          if (updated || !error.empty()) {
            live_edit = live_edit_t {std::move(*draft), live.load()};
            if (active.empty()) {
              platf::console::show_profile_video();
            }
            schedule_switch(!updated && !edit_failed);
            return {{"status", true}, {"id", id}, {"revision", revision}, {"pending", true}};
          }
          return {{"status", true}, {"id", id}};
        }
        next[id] = std::move(*draft);
      } else if (action != "remove" || !next.erase(id)) {
        throw std::invalid_argument("Unknown profile command or ID");
      } else if (id == active || id == selected) {
        throw std::invalid_argument("Switch away from this profile before deleting it");
      }
      save(next, selected);
      catalog = std::move(next);
      update_menu();
    }
    return {{"status", true}, {"id", id}};
  }
}  // namespace console
