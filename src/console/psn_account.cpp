/**
 * @file src/console/psn_account.cpp
 * @brief Exchange the PlayStation Remote Play OAuth code for a LAN registration account ID.
 */
#include "psn_account.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <charconv>
#include <chiaki/remote/holepunch.h>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <curl/curl.h>
#include <future>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <optional>
#include <Simple-Web-Server/utility.hpp>
#include <thread>

namespace console::psn_account {
  namespace {
    using namespace std::chrono_literals;
    using clock_t = std::chrono::steady_clock;

    // Remote Play desktop OAuth client and endpoints from chiaki-ng v1.10.1, gui/include/psnaccountid.h.
    constexpr auto client_id = "ba495a24-818c-472b-b12d-ff231c1b5745";
    constexpr auto client_secret = "mvaiZkRsAsI1IBkY";
    constexpr auto authorize_url = "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize";
    constexpr auto token_url = "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token";
    constexpr auto redirect_uri = "https://remoteplay.dl.playstation.net/remoteplay/redirect";
    constexpr auto scope = "psn:clientapp referenceDataService:countryConfig.read pushNotification:webSocket.desktop.connect sessionManager:remotePlaySession.system.update";
    constexpr auto lifetime = 10min;
    constexpr auto registration_lifetime = 3min;
    constexpr std::size_t max_attempts = 16;
    constexpr std::size_t max_callback = 4096;
    constexpr std::size_t max_response = 32 * 1024;

    /** @brief Clear a request-local string before it leaves scope. */
    struct clear_on_exit_t {
      std::string &value;  ///< Temporary credential or response body.

      ~clear_on_exit_t() {
        OPENSSL_cleanse(value.data(), value.size());
      }
    };

    /** @brief Values read from the fixed Sony redirect URL. */
    struct callback_t {
      std::string code;  ///< Authorization code, when granted.
      std::string state;  ///< OAuth state echoed by Sony.
      bool denied {};  ///< Sony returned an OAuth error instead of a code.
    };

    /** @brief Decode a URL query field without treating a literal plus sign as a space. */
    std::optional<std::string> decode_query(std::string_view text) {
      std::string value;
      value.reserve(text.size());
      for (std::size_t index = 0; index < text.size(); ++index) {
        auto character = static_cast<unsigned char>(text[index]);
        if (character == '%') {
          if (text.size() - index < 3) {
            return std::nullopt;
          }
          const auto end = text.data() + index + 3;
          const auto parsed = std::from_chars(text.data() + index + 1, end, character, 16);
          if (parsed.ec != std::errc {} || parsed.ptr != end) {
            return std::nullopt;
          }
          index += 2;
        }
        if (character < 0x21 || character > 0x7e) {
          return std::nullopt;
        }
        value += static_cast<char>(character);
      }
      return value;
    }

    /** @brief Accept only the exact redirect origin and path, with unambiguous OAuth fields. */
    std::optional<callback_t> parse_callback(std::string_view url) {
      const std::string_view redirect = redirect_uri;
      if (url.size() > max_callback || !url.starts_with(redirect) || url.size() <= redirect.size() || url[redirect.size()] != '?' || url.contains('#')) {
        return std::nullopt;
      }
      url.remove_prefix(redirect.size() + 1);
      callback_t callback;
      while (!url.empty()) {
        const auto separator = url.find('&');
        const auto field = url.substr(0, separator);
        url.remove_prefix(separator == std::string_view::npos ? url.size() : separator + 1);
        const auto equals = field.find('=');
        const auto key = decode_query(field.substr(0, equals));
        if (!key) {
          return std::nullopt;
        }
        if (*key != "code" && *key != "state" && *key != "error") {
          continue;
        }
        if (equals == std::string_view::npos) {
          return std::nullopt;
        }
        auto value = decode_query(field.substr(equals + 1));
        if (!value || value->empty()) {
          return std::nullopt;
        }
        if (*key == "error") {
          if (callback.denied) {
            return std::nullopt;
          }
          callback.denied = true;
        } else {
          auto &target = *key == "code" ? callback.code : callback.state;
          if (!target.empty()) {
            return std::nullopt;
          }
          target = std::move(*value);
        }
      }
      if (callback.state.empty() || callback.code.empty() != callback.denied) {
        return std::nullopt;
      }
      return callback;
    }

    /** @brief Generate a cryptographically random state or registration ticket. */
    std::string random_id() {
      std::array<unsigned char, 32> entropy;
      if (RAND_bytes(entropy.data(), entropy.size()) != 1) {
        return {};
      }
      std::string value;
      value.reserve(entropy.size() * 2);
      constexpr auto digits = "0123456789abcdef";
      for (const auto byte : entropy) {
        value += digits[byte >> 4];
        value += digits[byte & 0xf];
      }
      return value;
    }

    /** @brief Generate the state and device identifier used by this sign-in. */
    login_t make_login() {
      auto state = random_id();
      std::array<char, CHIAKI_DUID_STR_SIZE> duid {};
      std::size_t size = duid.size();
      if (state.empty() || chiaki_holepunch_generate_client_device_uid(duid.data(), &size) != CHIAKI_ERR_SUCCESS) {
        return {};
      }
      const auto fields = SimpleWeb::QueryString::create({
        {"service_entity", "urn:service-entity:psn"},
        {"response_type", "code"},
        {"client_id", client_id},
        {"redirect_uri", redirect_uri},
        {"scope", scope},
        {"request_locale", "en_US"},
        {"ui", "pr"},
        {"service_logo", "ps"},
        {"layout_type", "popup"},
        {"smcid", "remoteplay"},
        {"prompt", "always"},
        {"PlatformPrivacyWs1", "minimal"},
        {"duid", duid.data()},
        {"state", state},
      });
      return {std::move(state), std::string {authorize_url} + '?' + fields};
    }

    /** @brief Append only a bounded response from the provider. */
    std::size_t write_response(char *bytes, std::size_t size, std::size_t count, void *context) noexcept {
      auto &response = *static_cast<std::string *>(context);
      if (!size || count > (max_response - response.size()) / size) {
        return 0;
      }
      try {
        response.append(bytes, size * count);
        return size * count;
      } catch (...) {
        return 0;
      }
    }

    /** @brief Send an HTTPS request to Sony with bounded time, no redirects, and no credential logging. */
    std::string request_sony(const std::string &url, const std::string &body) {
      const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl {curl_easy_init(), curl_easy_cleanup};
      if (!curl) {
        return {};
      }
      std::string response;
      auto *handle = curl.get();
      curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
      curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "https");
      curl_easy_setopt(handle, CURLOPT_PATH_AS_IS, 1L);
      curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
      curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L);
      curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L);
      curl_easy_setopt(handle, CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_BASIC));
      curl_easy_setopt(handle, CURLOPT_USERNAME, client_id);
      curl_easy_setopt(handle, CURLOPT_PASSWORD, client_secret);
      curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 4L);
      curl_easy_setopt(handle, CURLOPT_TIMEOUT, 10L);
      curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, write_response);
      curl_easy_setopt(handle, CURLOPT_WRITEDATA, &response);
      if (!body.empty()) {
        // libcurl uses application/x-www-form-urlencoded for POSTFIELDS.
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
      }
      long status = 0;
      if (curl_easy_perform(handle) != CURLE_OK || curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK || status != 200L) {
        const clear_on_exit_t clear {response};
        return {};
      }
      return response;
    }

    /** @brief List Remote Play-enabled PS5s via Chiaki's fixed Sony endpoint. */
    std::optional<std::vector<device_t>> list_devices(const std::string &token) {
      ChiakiLog log;
      chiaki_log_init(&log, 0, nullptr, nullptr);
      ChiakiHolepunchDeviceInfo *devices = nullptr;
      std::size_t count = 0;
      const auto error = chiaki_holepunch_list_devices(token.c_str(), CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5, &devices, &count, &log);
      const auto free_devices = [](ChiakiHolepunchDeviceInfo *ptr) {
        chiaki_holepunch_free_device_list(&ptr);
      };
      const std::unique_ptr<ChiakiHolepunchDeviceInfo, decltype(free_devices)> storage {devices, free_devices};
      if (error != CHIAKI_ERR_SUCCESS) {
        return std::nullopt;
      }
      std::vector<device_t> available;
      for (std::size_t i = 0; i < count; ++i) {
        if (const auto &entry = devices[i]; entry.remoteplay_enabled) {
          device_t device;
          device.name.assign(std::begin(entry.device_name), std::ranges::find(entry.device_name, '\0'));
          std::ranges::copy(entry.device_uid, device.uid.begin());
          available.push_back(std::move(device));
        }
      }
      return available;
    }

    /** @brief Convert Sony's decimal user_id to little-endian registration bytes. */
    std::optional<std::array<std::uint8_t, 8>> read_account(std::string_view decimal) {
      std::uint64_t id = 0;
      const auto end = decimal.data() + decimal.size();
      const auto parsed = std::from_chars(decimal.data(), end, id);
      if (parsed.ec != std::errc {} || parsed.ptr != end) {
        return std::nullopt;
      }
      std::array<unsigned char, 8> bytes;
      for (auto &byte : bytes) {
        byte = static_cast<unsigned char>(id);
        id >>= 8;
      }
      return bytes;
    }

    /** @brief Encode registration bytes for the manual registration form. */
    std::string encode_account(const std::array<std::uint8_t, 8> &bytes) {
      std::array<unsigned char, 13> encoded {};
      const auto count = EVP_EncodeBlock(encoded.data(), bytes.data(), bytes.size());
      return {reinterpret_cast<const char *>(encoded.data()), static_cast<std::size_t>(count)};
    }

    /** @brief Credentials and eligible devices retrieved by the background exchange. */
    struct lookup_t {
      std::unique_ptr<registration_t> registration;  ///< Account ID and the temporary OAuth token.
      std::optional<std::vector<device_t>> devices;  ///< Eligible PS5s, or an unavailable list.
    };

    /** @brief Use the token to get the account and enumerate eligible PS5s. */
    lookup_t fetch_account(const login_service_t::request_t &request, const login_service_t::list_t &list, std::string code) {
      const clear_on_exit_t clear_code {code};
      try {
        const auto escape = [](const std::string &field) {
          return SimpleWeb::Percent::encode(field);
        };
        std::string form = "grant_type=authorization_code&code=" + escape(code) + "&scope=" + escape(scope) + "&redirect_uri=" + escape(redirect_uri);
        const clear_on_exit_t clear_form {form};
        auto token_response = request(token_url, form);
        const clear_on_exit_t clear_token_response {token_response};
        auto tokens = nlohmann::json::parse(token_response, nullptr, false);
        for (const auto *key : {"refresh_token", "id_token"}) {
          if (auto field = tokens.find(key); field != tokens.end() && field->is_string()) {
            const clear_on_exit_t clear {field->get_ref<std::string &>()};
          }
        }
        auto access_token = tokens.find("access_token");
        if (access_token == tokens.end() || !access_token->is_string()) {
          return {};
        }
        auto &token = access_token->get_ref<std::string &>();
        const clear_on_exit_t clear_token {token};
        if (token.empty() || token.size() > max_callback || token == "." || token == ".." || !std::ranges::all_of(token, [](unsigned char c) {
              return c >= 0x21 && c <= 0x7e;
            })) {
          return {};
        }
        std::string info_url = std::string {token_url} + '/' + escape(token);
        const clear_on_exit_t clear_url {info_url};
        auto account_response = request(info_url, {});
        const clear_on_exit_t clear_account_response {account_response};
        const auto account = nlohmann::json::parse(account_response, nullptr, false);
        const auto id = account.find("user_id");
        if (id == account.end() || !id->is_string()) {
          return {};
        }
        const auto bytes = read_account(id->get_ref<const std::string &>());
        if (!bytes) {
          return {};
        }
        auto devices = list(token);
        auto registration = std::make_unique<registration_t>();
        registration->account_id = *bytes;
        if (devices && !devices->empty()) {
          registration->access_token = token;
        }
        return {std::move(registration), std::move(devices)};
      } catch (const std::exception &) {
        return {};
      }
    }
  }  // namespace

  registration_t::~registration_t() {
    OPENSSL_cleanse(access_token.data(), access_token.size());
  }

  struct login_service_t::impl_t {
    /** @brief In-memory challenge and optional background exchange. */
    struct attempt_t {
      std::string client;  ///< Authenticated WebUI client that started the sign-in.
      std::string host;  ///< Saved local host selected by that client.
      clock_t::time_point expires;  ///< End of the sign-in window.
      std::future<lookup_t> result;  ///< Exchange result, once the callback is consumed.
    };

    /** @brief A completed lookup awaiting a single, explicit PS5 selection. */
    struct ticket_t {
      std::string client;  ///< Authenticated client that completed sign-in.
      std::string host;  ///< Saved local host bound to the registration.
      clock_t::time_point expires;  ///< End of the device selection window.
      std::unique_ptr<registration_t> registration;  ///< Credentials erased on expiration or moved to native registration.
      std::vector<device_t> devices;  ///< Available device identifiers indexed by the WebUI.
    };

    request_t request;  ///< HTTPS transport or test fixture.
    list_t list;  ///< PS5 listing transport or test fixture.
    std::mutex mutex;  ///< Protects ownership, one-time consumption and polling.
    std::map<std::string, attempt_t, std::less<>> attempts;  ///< At most max_attempts short-lived challenges.
    std::map<std::string, ticket_t, std::less<>> tickets;  ///< Completed lookups awaiting a selected PS5.
    std::condition_variable_any wake;  ///< Allows shutdown to interrupt cleanup waits.
    std::jthread reaper;  ///< Clears expired credentials even if the WebUI leaves the page.

    /** @brief Test whether an attempt currently uses the one outbound exchange slot. */
    static bool running(const attempt_t &attempt) {
      return attempt.result.valid() && attempt.result.wait_for(0s) == std::future_status::timeout;
    }

    /** @brief Drop expired challenges and completed results without blocking on work. */
    void expire() {
      const auto now = clock_t::now();
      std::erase_if(attempts, [now](const auto &entry) {
        return entry.second.expires <= now && !running(entry.second);
      });
      std::erase_if(tickets, [now](const auto &entry) {
        return entry.second.expires <= now;
      });
    }
  };

  login_service_t::login_service_t():
      login_service_t(request_sony, list_devices) {}

  login_service_t::login_service_t(request_t request, list_t list):
      impl_ {std::make_unique<impl_t>()} {
    impl_->request = std::move(request);
    impl_->list = std::move(list);
    impl_->reaper = std::jthread([impl = impl_.get()](std::stop_token stop) {
      std::unique_lock lock {impl->mutex};
      while (!stop.stop_requested()) {
        impl->wake.wait_for(lock, stop, 5s, [] {
          return false;
        });
        impl->expire();
      }
    });
  }

  login_service_t::~login_service_t() = default;

  login_t login_service_t::begin(std::string_view client, std::string_view host) {
    auto login = make_login();
    if (login.state.empty()) {
      return {};
    }
    const std::scoped_lock lock {impl_->mutex};
    impl_->expire();
    if (impl_->attempts.size() + impl_->tickets.size() >= max_attempts) {
      return {};
    }
    impl_->attempts.emplace(login.state, impl_t::attempt_t {std::string {client}, std::string {host}, clock_t::now() + lifetime, {}});
    return login;
  }

  result_t login_service_t::exchange(std::string_view client, std::string_view state, std::string_view callback) {
    auto parsed = parse_callback(callback);
    if (!parsed) {
      return {status_e::invalid_callback, {}};
    }
    const clear_on_exit_t clear_code {parsed->code};
    if (parsed->state != state) {
      return {status_e::invalid_callback, {}};
    }
    const std::scoped_lock lock {impl_->mutex};
    impl_->expire();
    const auto attempt = impl_->attempts.find(state);
    if (attempt == impl_->attempts.end() || attempt->second.client != client || attempt->second.expires <= clock_t::now() || attempt->second.result.valid()) {
      return {status_e::expired, {}};
    }
    if (parsed->denied) {
      impl_->attempts.erase(attempt);
      return {status_e::denied, {}};
    }
    if (std::ranges::any_of(impl_->attempts, [](const auto &entry) {
          return impl_t::running(entry.second);
        })) {
      return {status_e::busy, {}};
    }
    attempt->second.result = std::async(std::launch::async, fetch_account, impl_->request, impl_->list, std::move(parsed->code));
    return {status_e::pending, {}};
  }

  result_t login_service_t::poll(std::string_view client, std::string_view state) {
    const std::scoped_lock lock {impl_->mutex};
    impl_->expire();
    const auto attempt = impl_->attempts.find(state);
    if (attempt == impl_->attempts.end() || attempt->second.client != client || attempt->second.expires <= clock_t::now() || !attempt->second.result.valid()) {
      return {status_e::expired, {}};
    }
    if (impl_t::running(attempt->second)) {
      return {status_e::pending, {}};
    }
    auto lookup = attempt->second.result.get();
    auto host = std::move(attempt->second.host);
    impl_->attempts.erase(attempt);
    if (!lookup.registration) {
      return {status_e::failed, {}};
    }
    result_t result {status_e::complete, encode_account(lookup.registration->account_id)};
    if (lookup.devices) {
      result.devices.emplace();
      for (const auto &device : *lookup.devices) {
        result.devices->push_back(device.name);
      }
      if (!result.devices->empty()) {
        result.ticket = random_id();
        if (!result.ticket.empty()) {
          impl_->tickets.emplace(result.ticket, impl_t::ticket_t {
                                                  std::string {client},
                                                  std::move(host),
                                                  clock_t::now() + registration_lifetime,
                                                  std::move(lookup.registration),
                                                  std::move(*lookup.devices),
                                                });
        }
      }
    }
    return result;
  }

  std::unique_ptr<registration_t> login_service_t::consume(std::string_view client, std::string_view host, std::string_view ticket, std::size_t device) {
    const std::scoped_lock lock {impl_->mutex};
    impl_->expire();
    const auto entry = impl_->tickets.find(ticket);
    if (entry == impl_->tickets.end() || entry->second.client != client || entry->second.host != host || device >= entry->second.devices.size()) {
      return {};
    }
    auto registration = std::move(entry->second.registration);
    registration->device_uid = entry->second.devices[device].uid;
    impl_->tickets.erase(entry);
    return registration;
  }
}  // namespace console::psn_account
