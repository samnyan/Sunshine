/**
 * @file src/console/host_manager.cpp
 * @brief Dispatch host management through one adapter and keep credentials out of status responses.
 */
#include "host_manager.h"

#include "profiles.h"
#include "psn_account.h"
#include "remote_media.h"
#include "settings.h"
#include "src/platform/common.h"

#include <algorithm>
#include <boost/algorithm/string/predicate.hpp>
#include <fstream>

namespace console {
  namespace {
    using json = nlohmann::json;
    std::mutex commands;  ///< Serialize Dashboard and WebUI changes.

    /** @brief Open the private store on first use, including after a recoverable read failure. */
    std::shared_ptr<host_store_t> store() {
      static auto instance = std::make_shared<host_store_t>(platf::appdata() / "console-hosts.json");
      return instance;
    }

    bool downstream_connected = false;  ///< Protected by the command lock.

    /** @brief Read the idle policy once before processing session lifecycle changes. */
    unsigned &idle_timeout() {
      static unsigned seconds = []() -> unsigned {
        std::ifstream file(platf::appdata() / "console-retention.json");
        if (file) {
          const auto data = json::parse(file, nullptr, false);
          if (data.is_object() && data.value("schema_version", json()) == 1 && data.contains("idle_seconds") && data["idle_seconds"].is_number_unsigned() && data["idle_seconds"] <= UINT32_MAX) {
            return data["idle_seconds"].get<unsigned>();
          }
        }
        return 1800;
      }();
      return seconds;
    }

    /** @brief Represent an operation accepted by the serial adapter worker. */
    json accepted(host_operation_id_t id, bool reused = false) {
      if (!id) {
        throw std::invalid_argument("Host is busy or the action is unavailable");
      }
      json response {{"status", true}, {"operation", id}};
      if (reused) {
        response["operation_reused"] = true;
      }
      return response;
    }

    /** @brief Return the host whose settings are required by a live session or connection attempt. */
    std::string_view active_host(const host_session_status_t &session) {
      return session.state == host_session_state_e::disconnected || session.state == host_session_state_e::failed ? std::string_view {} : session.host_id;
    }

    /** @brief Match a real power observation to the configured address and paired hardware identity. */
    const char *power_status(const json &host, const host_session_status_t &session, const std::vector<discovered_host_t> &observations) {
      if (session.controller_connected && host["id"] == session.host_id) {
        return "on";
      }
      const auto &address = host["address"].get_ref<const std::string &>();
      const auto identity = host.value("discovery_id", std::string {});
      const auto observation = std::ranges::find_if(observations, [&](const auto &reply) {
        return reply.address == address && (identity.empty() || boost::iequals(reply.id, identity));
      });
      constexpr std::array power {"unknown", "standby", "on"};
      return power.at(static_cast<std::size_t>(observation == observations.end() ? host_power_e::unknown : observation->power));
    }
  }  // namespace

  remote_quality_t parse_remote_quality(const json &value) {
    if (!value.is_object()) {
      throw std::invalid_argument("Expected a Remote Play quality object");
    }
    const remote_quality_t defaults;
    const auto height = value.value("height", json(defaults.height));
    const auto fps = value.value("fps", json(defaults.fps));
    const auto bitrate = value.value("bitrate_kbps", json(defaults.bitrate_kbps));
    if (!height.is_number_integer() || (height != 360 && height != 540 && height != 720 && height != 1080) ||
        !fps.is_number_integer() || (fps != 30 && fps != 60) ||
        !bitrate.is_number_integer() || (bitrate != 0 && (bitrate < 1000 || bitrate > 100000))) {
      throw std::invalid_argument("Unsupported Remote Play quality");
    }
    const auto codec = value.value("codec", json("hevc"));
    if (codec != "hevc" && codec != "h264") {
      throw std::invalid_argument("Unsupported Remote Play video codec");
    }
    return {height.get<int>(), fps.get<int>(), bitrate.get<int>(), codec == "hevc" ? remote_codec_e::hevc : remote_codec_e::h264};
  }

  nlohmann::json remote_quality_json(const remote_quality_t &quality) {
    return {{"height", quality.height}, {"fps", quality.fps}, {"bitrate_kbps", quality.bitrate_kbps}, {"codec", quality.codec == remote_codec_e::hevc ? "hevc" : "h264"}};
  }

  std::mutex &catalog_edits() {
    static std::mutex mutex;
    return mutex;
  }

  chiaki_host_t &host_adapter() {
    static chiaki_host_t instance;
    return instance;
  }

  void host_downstream(bool connected) {
    const std::lock_guard lock(commands);
    downstream_connected = connected;
    set_remote_media_downstream(connected);
    host_adapter().set_retention(connected, idle_timeout());
  }

  host_operation_id_t register_psn_host(const std::string &id, std::unique_ptr<psn_account::registration_t> registration) {
    if (!registration) {
      return 0;
    }
    const std::lock_guard lock(commands);
    const auto hosts = store();
    const auto host = hosts->get(id);
    const auto session = host_adapter().session();
    if (active_host(session) == id) {
      throw std::invalid_argument("Disconnect this host before registering it");
    }
    const auto identity = host.credentials ? std::optional(host.credentials->mac) : std::nullopt;
    const auto account_id = encode_host_account_id(registration->account_id);
    return host_adapter().pair_psn(host.address, std::move(registration), [hosts, id, address = host.address, identity, account_id](const host_credentials_t &keys, std::string_view) {
      if (identity && *identity != keys.mac) {
        return false;
      }
      hosts->register_host(id, address, keys, account_id);
      return true;
    });
  }

  nlohmann::json host_status(host_operation_id_t operation) {
    const std::lock_guard lock(commands);
    auto hosts = store()->list();
    auto &adapter = host_adapter();
    const auto [session, op] = adapter.snapshot(operation);
    constexpr std::array states {"disconnected", "connecting", "connected", "reconnecting", "stopping", "failed"};
    std::vector<std::string> addresses;
    addresses.reserve(hosts.size());
    for (const auto &host : hosts) {
      addresses.push_back(host["address"].get<std::string>());
    }
    const auto observations = adapter.observe(addresses);
    for (auto &host : hosts) {
      host["power"] = power_status(host, session, observations);
    }
    json out {{"hosts", std::move(hosts)}, {"session", {{"state", states.at(static_cast<std::size_t>(session.state))}, {"host_id", session.host_id}, {"error", session.error}, {"login_pin_required", session.login_pin_required}}}};
    if (operation) {
      if (!op) {
        throw std::invalid_argument("Unknown or expired host operation");
      }
      constexpr std::array progress {"queued", "running", "succeeded", "failed", "canceled"};
      constexpr std::array power {"unknown", "standby", "on"};
      auto found = json::array();
      for (const auto &host : op->hosts) {
        found.push_back({{"address", host.address}, {"name", host.name}, {"id", host.id}, {"power", power.at(static_cast<std::size_t>(host.power))}});
      }
      out["operation"] = {{"id", op->id}, {"state", progress.at(static_cast<std::size_t>(op->state))}, {"error", op->error}, {"found", std::move(found)}};
    }
    out["idle_seconds"] = idle_timeout();
    out["session"]["media"] = session.media;
    out["session"]["video_connected"] = session.video_connected;
    out["session"]["audio_connected"] = session.audio_connected;
    out["session"]["controller_connected"] = session.controller_connected;
    return out;
  }

  nlohmann::json host_command(const nlohmann::json &body, const std::function<bool()> &is_current) {
    const std::lock_guard edit(catalog_edits());
    if (is_current && !is_current()) {
      throw std::invalid_argument("Profile activation superseded");
    }
    const std::lock_guard lock(commands);
    const auto hosts = store();
    auto &adapter = host_adapter();
    const auto action = body.at("action").get<std::string>();
    const auto id = body.value("id", std::string {});
    if (action == "retention") {
      const auto &seconds = body.at("idle_seconds");
      if (!seconds.is_number_unsigned() || seconds > UINT32_MAX) {
        throw std::invalid_argument("Invalid idle timeout");
      }
      write_private_settings(platf::appdata() / "console-retention.json", {{"schema_version", 1}, {"idle_seconds", seconds}});
      idle_timeout() = seconds.get<unsigned>();
      adapter.set_retention(downstream_connected, idle_timeout());
      return {{"status", true}};
    }
    const auto session = adapter.session();
    if (action == "export_registrations") {
      return {{"status", true}, {"hosts", hosts->export_registrations()}};
    }
    if (action == "import_registrations") {
      return {{"status", true}, {"id", hosts->import_registrations(body.at("hosts"), std::string {active_host(session)})}};
    }
    const bool in_use = !id.empty() && active_host(session) == id;
    if (action == "save" && !in_use) {
      const auto account_id = body.contains("account_id") ? std::optional(body.at("account_id").get<std::string>()) : std::nullopt;
      return {{"status", true}, {"id", hosts->save(id, body.at("name"), body.at("address"), account_id)}};
    }
    if (action == "remove" && !in_use) {
      if (profile_uses_host(id)) {
        throw std::invalid_argument("Remove this host from its profiles first");
      }
      hosts->remove(id);
      return {{"status", true}};
    }
    if (action == "discover") {
      return accepted(adapter.discover(body.value("address", std::string {})));
    }
    if (action == "cancel" && adapter.cancel(body.at("operation").get<host_operation_id_t>())) {
      return {{"status", true}};
    }
    const auto host = hosts->get(id);
    if (action == "details") {
      return {{"status", true}, {"account_id", host.account_id}};
    }
    if (action == "import" && !in_use) {
      hosts->register_host(id, host.address, parse_credentials(body.at("credentials")));
      return {{"status", true}};
    }
    if (action == "pair" && !in_use) {
      const auto address = host.address;
      const auto account_id = body.at("account_id").get<std::string>();
      return accepted(adapter.pair({address, decode_host_account_id(account_id), body.at("pin")}, [hosts, id, address, account_id](const host_credentials_t &keys, std::string_view) {
        try {
          hosts->register_host(id, address, keys, account_id);
          return true;
        } catch (const std::exception &) {
          return false;
        }
      }));
    }
    if (action == "disconnect") {
      auto result = accepted(adapter.disconnect(id));
      if (!is_current) {
        cancel_pending_profile_for_host(id);
      }
      return result;
    }
    if (action == "reconnect" && host.credentials) {
      bool reused = false;
      const auto operation = adapter.reconnect({id, host.address, *host.credentials, body.value("media", session.requested_media), body.contains("remote_quality") ? parse_remote_quality(body.at("remote_quality")) : session.quality}, &reused);
      return accepted(operation, reused);
    }
    if (action == "standby" && body.value("confirmed", false)) {
      return accepted(adapter.standby(id));
    }
    if (action == "login_pin" && adapter.submit_login_pin(id, body.at("pin"))) {
      return {{"status", true}};
    }
    if ((action == "wake" || action == "connect") && host.credentials) {
      adapter.set_retention(downstream_connected, idle_timeout());
      host_connection_t connection {id, host.address, *host.credentials, body.value("media", false), parse_remote_quality(body.value("remote_quality", json::object()))};
      if (action == "wake") {
        return accepted(adapter.wake(connection));
      }
      bool reused = false;
      const auto operation = adapter.connect(connection, &reused);
      return accepted(operation, reused);
    }
    throw std::invalid_argument("Action unavailable for this host");
  }
}  // namespace console
