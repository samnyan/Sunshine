/**
 * @file tests/unit/platform/linux/test_console_psn_account.cpp
 * @brief Verify PlayStation sign-in callbacks, account encoding and one-time registration tickets.
 */
#ifdef SUNSHINE_ENABLE_CONSOLE
  #include "src/console/psn_account.h"

  #include <atomic>
  #include <chrono>
  #include <future>
  #include <gtest/gtest.h>
  #include <thread>

namespace {
  using namespace console::psn_account;
  using namespace std::chrono_literals;

  constexpr std::string_view redirect = "https://remoteplay.dl.playstation.net/remoteplay/redirect?";
  constexpr auto token_url = "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token";
  constexpr auto access_token = "test/access+token=";

  /** @brief Build a test callback using a known state and an encoded authorization code. */
  std::string callback(std::string_view state) {
    return std::string(redirect) + "code=code%2Bpart%26extra%3Dtrue&state=" + std::string(state);
  }

  /** @brief Return fixture data from the two fixed PSN account endpoints. */
  std::string request_fixture(const std::string &, const std::string &body) {
    return body.empty() ? R"({"user_id":"72623859790382856"})" : R"({"access_token":"test/access+token=","refresh_token":"discard-me"})";
  }

  /** @brief Supply an empty, successful device listing. */
  std::optional<std::vector<device_t>> no_devices(const std::string &) {
    return std::vector<device_t> {};
  }

  /** @brief Wait up to two seconds for the fixture to complete without timing-dependent assertions. */
  result_t wait_for_result(login_service_t &service, std::string_view state) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    auto result = service.poll("admin", state);
    while (result.status == status_e::pending && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
      result = service.poll("admin", state);
    }
    return result;
  }
}  // namespace

TEST(ConsolePsnAccountTest, RequestsFixedEndpointsAndConsumesOnlyTheSelectedPs5) {
  device_t first {"Bedroom", {0x01}};
  device_t second {"Living room", {0x02}};
  login_service_t service(
    [](const std::string &url, const std::string &body) {
      if (body.empty()) {
        EXPECT_EQ(url, std::string(token_url) + "/test%2Faccess%2Btoken%3D");
      } else {
        EXPECT_EQ(url, token_url);
        EXPECT_TRUE(body.starts_with("grant_type=authorization_code&code=code%2Bpart%26extra%3Dtrue&scope="));
        EXPECT_TRUE(body.ends_with("&redirect_uri=https%3A%2F%2Fremoteplay.dl.playstation.net%2Fremoteplay%2Fredirect"));
      }
      return request_fixture(url, body);
    },
    [&](const std::string &token) {
      EXPECT_EQ(token, access_token);
      return std::vector {first, second};
    }
  );
  const auto login = service.begin("admin", "saved-host");
  ASSERT_EQ(login.state.size(), 64u);
  EXPECT_TRUE(login.url.starts_with("https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?"));
  EXPECT_TRUE(login.url.contains("state=" + login.state));
  EXPECT_TRUE(login.url.contains("duid=0000000700410080"));
  EXPECT_EQ(service.poll("admin", login.state).status, status_e::expired);
  EXPECT_EQ(service.exchange("other", login.state, callback(login.state)).status, status_e::expired);
  ASSERT_EQ(service.exchange("admin", login.state, callback(login.state)).status, status_e::pending);
  EXPECT_EQ(service.poll("other", login.state).status, status_e::expired);
  EXPECT_EQ(service.exchange("admin", login.state, callback(login.state)).status, status_e::expired);
  const auto result = wait_for_result(service, login.state);
  ASSERT_EQ(result.status, status_e::complete);
  EXPECT_EQ(result.account_id, "CAcGBQQDAgE=");
  ASSERT_TRUE(result.devices);
  EXPECT_EQ(*result.devices, (std::vector<std::string> {"Bedroom", "Living room"}));
  EXPECT_EQ(result.ticket.size(), 64u);
  EXPECT_NE(result.ticket, login.state);
  EXPECT_EQ(service.poll("admin", login.state).status, status_e::expired);
  EXPECT_FALSE(service.consume("other", "saved-host", result.ticket, 1));
  EXPECT_FALSE(service.consume("admin", "another-host", result.ticket, 1));
  EXPECT_FALSE(service.consume("admin", "saved-host", login.state, 1));
  EXPECT_FALSE(service.consume("admin", "saved-host", result.ticket, 2));
  auto registration = service.consume("admin", "saved-host", result.ticket, 1);
  ASSERT_TRUE(registration);
  EXPECT_EQ(registration->access_token, access_token);
  EXPECT_EQ(registration->account_id, (std::array<std::uint8_t, 8> {8, 7, 6, 5, 4, 3, 2, 1}));
  EXPECT_EQ(registration->device_uid, second.uid);
  EXPECT_FALSE(service.consume("admin", "saved-host", result.ticket, 1));
}

TEST(ConsolePsnAccountTest, RejectsAmbiguousCallbacksAndConsumesSonyDenial) {
  std::atomic<unsigned> requests = 0;
  login_service_t service([&](const std::string &url, const std::string &body) {
    ++requests;
    return request_fixture(url, body);
  },
                          no_devices);
  const auto login = service.begin("admin", "saved-host");
  const auto state = "&state=" + login.state;
  for (const auto &url : {
         std::string(redirect) + "code=code",
         std::string(redirect) + "code=code&state=wrong",
         callback(login.state) + state,
         callback(login.state) + "&%63ode=second",
         callback(login.state) + "&error=access_denied",
         callback(login.state) + "#ignored",
         std::string(redirect) + "code=%x0" + state,
         std::string(redirect) + "code=%00" + state,
         std::string(redirect) + "code=%" + state,
         "https://remoteplay.dl.playstation.net.example.com/remoteplay/redirect?code=code" + state,
         "https://remoteplay.dl.playstation.net/remoteplay/redirect/other?code=code" + state,
         "http://remoteplay.dl.playstation.net/remoteplay/redirect?code=code" + state,
       }) {
    EXPECT_EQ(service.exchange("admin", login.state, url).status, status_e::invalid_callback) << url;
  }
  EXPECT_EQ(service.exchange("admin", login.state, std::string(redirect) + "error=access_denied" + state).status, status_e::denied);
  EXPECT_EQ(service.exchange("admin", login.state, callback(login.state)).status, status_e::expired);
  EXPECT_EQ(requests, 0u);
}

TEST(ConsolePsnAccountTest, PreservesManualPairingWhenNoDevicesCanBeListed) {
  login_service_t service(request_fixture, [](const std::string &) -> std::optional<std::vector<device_t>> {
    return std::nullopt;
  });
  const auto login = service.begin("admin", "saved-host");
  ASSERT_EQ(service.exchange("admin", login.state, callback(login.state)).status, status_e::pending);
  const auto result = wait_for_result(service, login.state);
  EXPECT_EQ(result.status, status_e::complete);
  EXPECT_EQ(result.account_id, "CAcGBQQDAgE=");
  EXPECT_FALSE(result.devices);
  EXPECT_TRUE(result.ticket.empty());
  EXPECT_FALSE(service.consume("admin", "saved-host", "", 0));
}

TEST(ConsolePsnAccountTest, RejectsMalformedProviderResponses) {
  for (const auto *response : {
         "bad json",
         R"({"user_id":123})",
         R"({"user_id":"18446744073709551616"})",
         R"({"user_id":"123x"})",
       }) {
    login_service_t service([&](const std::string &url, const std::string &body) {
      return body.empty() ? response : request_fixture(url, body);
    },
                            no_devices);
    const auto login = service.begin("admin", "saved-host");
    ASSERT_EQ(service.exchange("admin", login.state, callback(login.state)).status, status_e::pending);
    const auto result = wait_for_result(service, login.state);
    EXPECT_EQ(result.status, status_e::failed);
    EXPECT_TRUE(result.account_id.empty());
    EXPECT_TRUE(result.ticket.empty());
  }
}

TEST(ConsolePsnAccountTest, BusyExchangeCanRetryWithoutReusingTheFirstCode) {
  std::promise<void> release;
  auto guard = release.get_future().share();
  login_service_t service([guard](const std::string &url, const std::string &body) {
    guard.wait_for(2s);
    return request_fixture(url, body);
  },
                          no_devices);
  const auto first = service.begin("admin", "saved-host");
  const auto second = service.begin("admin", "saved-host");
  ASSERT_EQ(service.exchange("admin", first.state, callback(first.state)).status, status_e::pending);
  EXPECT_EQ(service.exchange("admin", second.state, callback(second.state)).status, status_e::busy);
  release.set_value();
  EXPECT_EQ(wait_for_result(service, first.state).status, status_e::complete);
  ASSERT_EQ(service.exchange("admin", second.state, callback(second.state)).status, status_e::pending);
  const auto result = wait_for_result(service, second.state);
  EXPECT_EQ(result.status, status_e::complete);
  ASSERT_TRUE(result.devices);
  EXPECT_TRUE(result.devices->empty());
  EXPECT_TRUE(result.ticket.empty());
}
#endif
