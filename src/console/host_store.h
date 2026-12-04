/**
 * @file src/console/host_store.h
 * @brief Private storage for registered PlayStation hosts.
 */
#pragma once

#include "chiaki_host.h"

#include <filesystem>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>

namespace console {
  /** @brief Saved LAN host with optional keys from Remote Play registration. */
  struct saved_host_t {
    std::string id;  ///< Stable profile reference.
    std::string name;  ///< User-visible label.
    std::string address;  ///< Numeric LAN address.
    std::optional<host_credentials_t> credentials;  ///< Private registration material.
    std::string account_id;  ///< Optional base64 PSN account ID, separate from the registration keys.
  };

  /** @brief Decode the eight-byte base64 PSN account ID used for LAN registration. */
  std::array<std::uint8_t, 8> decode_host_account_id(std::string_view text);
  /** @brief Encode the PSN account ID in the form accepted by the edit dialog. */
  std::string encode_host_account_id(const std::array<std::uint8_t, 8> &id);

  /** @brief Decode exactly the key fields exported by the Chiaki import UI. */
  host_credentials_t parse_credentials(const nlohmann::json &value);

  /** @brief Serialize host edits and publish them only after the private file is replaced. */
  class host_store_t {
  public:
    /** @brief Load a private host file; an absent file starts with an empty host list. */
    explicit host_store_t(std::filesystem::path path);
    /** @brief Return host labels, addresses and registration status for the WebUI. */
    nlohmann::json list() const;
    /** @brief Copy registered PS5s and their private keys for an explicit administrator backup. */
    nlohmann::json export_registrations() const;
    /** @brief Import a batch in one write, retaining saved IDs used by apps and profiles. */
    std::string import_registrations(const nlohmann::json &rows, const std::string &active_id);
    /** @brief Copy one private record for a local adapter operation. */
    saved_host_t get(const std::string &id) const;
    /**
     * @brief Create or edit a host by its stable ID.
     * @param id Saved ID, or empty to create a host.
     * @param name User-visible label.
     * @param address Numeric LAN address.
     * @param account_id Optional change to the base64 PSN Account ID, empty text to clear.
     * @return Saved host ID.
     */
    std::string save(std::string id, std::string name, std::string address, std::optional<std::string> account_id = std::nullopt);
    /**
     * @brief Install registered keys only if the pairing target is still current.
     * @param id Saved ID.
     * @param address Numeric LAN address captured when pairing started.
     * @param credentials Newly registered keys.
     * @param account_id Optional PSN account ID used to pair.
     */
    void register_host(const std::string &id, const std::string &address, const host_credentials_t &credentials, std::optional<std::string> account_id = std::nullopt);
    /** @brief Delete the host and its locally stored credentials. */
    void remove(const std::string &id);

  private:
    using hosts_t = std::map<std::string, saved_host_t>;  ///< Records indexed by persistent ID.
    /** @brief Validate and commit a complete replacement while holding the store lock. */
    void commit(hosts_t next);
    std::filesystem::path path;  ///< Private settings file.
    mutable std::mutex mutex;  ///< Guards in-memory and on-disk changes.
    hosts_t hosts;  ///< Last committed collection.
  };
}  // namespace console
