/**
 * @file src/console/host_store.cpp
 * @brief Persist Remote Play hosts and credentials independently of public Sunshine configuration.
 */
#include "host_store.h"

#include "settings.h"
#include "src/utility.h"
#include "src/uuid.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <openssl/evp.h>
#include <set>

namespace console {
  using json = nlohmann::json;

  namespace {
    /** @brief Read a fixed-size hex byte string without truncation or byte reversal. */
    template<std::size_t N>
    std::array<std::uint8_t, N> bytes(const json &field) {
      const auto &text = field.get_ref<const std::string &>();
      std::array<std::uint8_t, N> result {};
      if (text.size() != 2 * N) {
        throw std::invalid_argument("Incorrect Remote Play field length");
      }
      auto next = text.data();
      for (auto &byte : result) {
        const auto parsed = std::from_chars(next, next + 2, byte, 16);
        if (parsed.ec != std::errc {} || parsed.ptr != next + 2) {
          throw std::invalid_argument("Invalid Remote Play field encoding");
        }
        next += 2;
      }
      return result;
    }

    /** @brief Validate the public portion of a host record. */
    void validate(const saved_host_t &host) {
      if (host.id.empty() || host.id.size() > 64 || host.id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos ||
          host.name.empty() || host.name.size() > 96 || std::ranges::any_of(host.name, [](unsigned char c) {
            return c < 32 || c == 127;
          }) ||
          !valid_host_address(host.address)) {
        throw std::invalid_argument("Invalid host ID, name or LAN address");
      }
      if (!host.account_id.empty()) {
        decode_host_account_id(host.account_id);
      }
    }

    /** @brief Return fields safe to include in management responses. */
    json public_host(const saved_host_t &host) {
      return {{"id", host.id}, {"name", host.name}, {"address", host.address}, {"registered", host.credentials.has_value()}};
    }

    /** @brief Encode registration material for private storage and explicitly requested backups. */
    json private_keys(const host_credentials_t &keys) {
      return {{"registration_key", util::hex_vec(keys.registration_key, true)}, {"session_key", util::hex_vec(keys.session_key, true)}, {"mac", util::hex_vec(keys.mac, true)}, {"key_type", keys.key_type}};
    }
  }  // namespace

  std::array<std::uint8_t, 8> decode_host_account_id(std::string_view text) {
    std::array<unsigned char, 9> decoded {};
    if (text.size() != 12 || text.find('=') != 11 || EVP_DecodeBlock(decoded.data(), reinterpret_cast<const unsigned char *>(text.data()), 12) != 9) {
      throw std::invalid_argument("Expected an eight-byte base64 PSN account ID");
    }
    std::array<std::uint8_t, 8> id {};
    std::copy_n(decoded.begin(), id.size(), id.begin());
    return id;
  }

  std::string encode_host_account_id(const std::array<std::uint8_t, 8> &id) {
    std::array<unsigned char, 13> encoded {};
    const auto size = EVP_EncodeBlock(encoded.data(), id.data(), id.size());
    return std::string(reinterpret_cast<const char *>(encoded.data()), size);
  }

  host_credentials_t parse_credentials(const json &value) {
    const auto &type = value.at("key_type");
    if (!type.is_number_unsigned() || type.get<std::uint64_t>() > UINT32_MAX) {
      throw std::invalid_argument("Invalid Remote Play key type");
    }
    host_credentials_t result {bytes<16>(value.at("registration_key")), bytes<16>(value.at("session_key")), type.get<std::uint32_t>(), bytes<6>(value.at("mac"))};
    if (!valid_host_credentials(result)) {
      throw std::invalid_argument("Invalid registered PS5 credentials");
    }
    return result;
  }

  host_store_t::host_store_t(std::filesystem::path path):
      path(std::move(path)) {
    if (!std::filesystem::exists(this->path)) {
      return;
    }
    if (std::filesystem::file_size(this->path) > 512 * 1024) {
      throw std::invalid_argument("Host settings file exceeds 512 KiB");
    }
    std::ifstream stream(this->path);
    const auto data = json::parse(stream);
    if (data.at("schema_version") != 1 || !data.at("hosts").is_array()) {
      throw std::invalid_argument("Invalid host settings version or records");
    }
    std::set<std::string> addresses;
    std::set<std::array<std::uint8_t, 6>> identities;
    for (const auto &item : data.at("hosts")) {
      saved_host_t host {item.at("id"), item.at("name"), item.at("address"), {}, item.value("account_id", std::string {})};
      validate(host);
      if (item.contains("credentials")) {
        host.credentials = parse_credentials(item.at("credentials"));
      }
      if (!addresses.insert(host.address).second || (host.credentials && !identities.insert(host.credentials->mac).second) || !hosts.emplace(host.id, host).second) {
        throw std::invalid_argument("Duplicate saved host");
      }
    }
  }

  json host_store_t::list() const {
    const std::lock_guard lock(mutex);
    auto result = json::array();
    for (const auto &[id, host] : hosts) {
      auto entry = public_host(host);
      if (host.credentials) {
        entry["discovery_id"] = util::hex_vec(host.credentials->mac, true);
      }
      result.push_back(std::move(entry));
    }
    return result;
  }

  saved_host_t host_store_t::get(const std::string &id) const {
    const std::lock_guard lock(mutex);
    return hosts.at(id);
  }

  json host_store_t::export_registrations() const {
    const std::lock_guard lock(mutex);
    auto rows = json::array();
    for (const auto &[id, host] : hosts) {
      if (host.credentials) {
        rows.push_back({{"name", host.name}, {"address", host.address}, {"credentials", private_keys(*host.credentials)}});
      }
    }
    return rows;
  }

  std::string host_store_t::import_registrations(const json &rows, const std::string &active_id) {
    if (!rows.is_array() || rows.empty()) {
      throw std::invalid_argument("Select at least one registered PS5");
    }
    const std::lock_guard lock(mutex);
    auto next = hosts;
    std::set<std::string> imported;
    std::string first;
    for (const auto &row : rows) {
      const auto keys = parse_credentials(row.at("credentials"));
      const auto address = row.at("address").get<std::string>();
      // Resolve against the original catalog so two consoles may exchange DHCP addresses in one import.
      auto existing = std::ranges::find_if(hosts, [&](const auto &item) {
        return item.second.credentials && item.second.credentials->mac == keys.mac;
      });
      if (existing == hosts.end()) {
        existing = std::ranges::find_if(hosts, [&](const auto &item) {
          return !item.second.credentials && item.second.address == address;
        });
      }
      const auto id = existing == hosts.end() ? uuid_util::uuid_t::generate().string() : existing->first;
      if (id == active_id || !imported.insert(id).second) {
        throw std::invalid_argument("A selected console is active or appears more than once");
      }
      saved_host_t host {id, row.at("name"), address, keys, existing == hosts.end() ? std::string {} : existing->second.account_id};
      validate(host);
      next[id] = std::move(host);
      if (first.empty()) {
        first = id;
      }
    }
    commit(std::move(next));
    return first;
  }

  std::string host_store_t::save(std::string id, std::string name, std::string address, std::optional<std::string> account_id) {
    const std::lock_guard lock(mutex);
    auto next = hosts;
    if (id.empty()) {
      id = uuid_util::uuid_t::generate().string();
      next.emplace(id, saved_host_t {id, {}, {}, {}, {}});
    }
    auto &host = next.at(id);
    host.name = std::move(name);
    host.address = std::move(address);
    if (account_id) {
      host.account_id = std::move(*account_id);
    }
    validate(host);
    commit(std::move(next));
    return id;
  }

  void host_store_t::register_host(const std::string &id, const std::string &address, const host_credentials_t &credentials, std::optional<std::string> account_id) {
    const std::lock_guard lock(mutex);
    auto next = hosts;
    auto &host = next.at(id);
    if (host.address != address || !valid_host_credentials(credentials)) {
      throw std::invalid_argument("Registration no longer matches this host");
    }
    host.credentials = credentials;
    if (account_id) {
      host.account_id = std::move(*account_id);
      validate(host);
    }
    commit(std::move(next));
  }

  void host_store_t::remove(const std::string &id) {
    const std::lock_guard lock(mutex);
    auto next = hosts;
    if (!next.erase(id)) {
      throw std::invalid_argument("Unknown host");
    }
    commit(std::move(next));
  }

  void host_store_t::commit(hosts_t next) {
    auto records = json::array();
    std::set<std::array<std::uint8_t, 6>> identities;
    std::set<std::string> addresses;
    for (const auto &[id, host] : next) {
      if (!addresses.insert(host.address).second) {
        throw std::invalid_argument("A host already uses this address");
      }
      auto item = public_host(host);
      item.erase("registered");
      if (!host.account_id.empty()) {
        item["account_id"] = host.account_id;
      }
      if (const auto &c = host.credentials) {
        if (!identities.insert(c->mac).second) {
          throw std::invalid_argument("This console is already registered");
        }
        item["credentials"] = private_keys(*c);
      }
      records.push_back(std::move(item));
    }
    const json value {{"schema_version", 1}, {"hosts", records}};
    if (value.dump(2).size() >= 512 * 1024) {
      throw std::invalid_argument("Host settings exceed 512 KiB");
    }
    write_private_settings(path, value);
    hosts = std::move(next);
  }
}  // namespace console
