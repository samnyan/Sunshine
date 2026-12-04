/**
 * @file src/console/psn_account.h
 * @brief One-time PlayStation sign-in for retrieving a LAN registration account ID.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace console::psn_account {
  /** @brief Browser challenge and the Sony sign-in URL carrying that challenge. */
  struct login_t {
    std::string state;  ///< One-time OAuth state.
    std::string url;  ///< Sony authorization URL.
  };

  /** @brief Result of starting or polling one account lookup. */
  enum class status_e {
    pending,
    complete,
    invalid_callback,
    expired,
    busy,
    denied,
    failed
  };

  /** @brief A PS5 listed by Sony as available for Remote Play. */
  struct device_t {
    std::string name;  ///< Display name returned by Sony.
    std::array<std::uint8_t, 32> uid;  ///< Sony device identifier, kept server-side.
  };

  /** @brief In-memory credentials for one native PSN registration. */
  struct registration_t {
    registration_t() = default;
    registration_t(const registration_t &) = delete;
    registration_t &operator=(const registration_t &) = delete;
    ~registration_t();

    std::string access_token;  ///< Short-lived OAuth credential used by Chiaki.
    std::array<std::uint8_t, 8> account_id {};  ///< Sony account ID in little-endian order.
    std::array<std::uint8_t, 32> device_uid {};  ///< PS5 selected from the provider's list.
  };

  /** @brief Lookup status and the registration options, when ready. */
  struct result_t {
    status_e status;  ///< Current state of the lookup.
    std::string account_id;  ///< Eight-byte little-endian account ID encoded in base64.
    std::string ticket {};  ///< One-time identifier for the listed PS5s.
    std::optional<std::vector<std::string>> devices {};  ///< PS5 names, or null if listing failed.
  };

  /** @brief Own bounded sign-in challenges and exchange codes off the WebUI thread. */
  class login_service_t {
  public:
    /** @brief Transport for the fixed Sony requests, with an empty body for GET. */
    using request_t = std::function<std::string(const std::string &url, const std::string &body)>;
    /** @brief Query the PS5s available to the account associated with a Sony token. */
    using list_t = std::function<std::optional<std::vector<device_t>>(const std::string &token)>;

    /** @brief Use the production TLS transport. */
    login_service_t();
    /** @brief Initialize a service using a supplied transport for tests. */
    login_service_t(request_t request, list_t list);
    ~login_service_t();

    /** @brief Make a short-lived, single-use login challenge for the authenticated client. */
    login_t begin(std::string_view client, std::string_view host);
    /** @brief Validate and consume a Sony callback, then start the authorized exchange. */
    result_t exchange(std::string_view client, std::string_view state, std::string_view callback);
    /** @brief Poll the exchange and return a finished result once. */
    result_t poll(std::string_view client, std::string_view state);
    /** @brief Take a registration token for the authenticated client and the selected saved host and PS5. */
    std::unique_ptr<registration_t> consume(std::string_view client, std::string_view host, std::string_view ticket, std::size_t device);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;  ///< Challenges and the current exchange.
  };
}  // namespace console::psn_account
