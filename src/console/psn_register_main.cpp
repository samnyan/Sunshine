/**
 * @file src/console/psn_register_main.cpp
 * @brief Register a PS5 with Sony's authorized Remote Play session, returning keys only to the local parent.
 */
#include "psn_registration.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chiaki/remote/holepunch.h>
#include <chiaki/session.h>
#include <curl/curl.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
  /** @brief Check the protocols actually offered by the helper's linked curl at runtime. */
  bool supports_wss() {
    for (const char *const *p = curl_version_info(CURLVERSION_NOW)->protocols; p && *p; ++p) {
      if (std::string_view(*p) == "wss") {
        return true;
      }
    }
    return false;
  }

  /** @brief Copy keys only when libchiaki reports a successful Remote Play registration. */
  void registration_event(ChiakiEvent *event, void *user) {
    if (event->type != CHIAKI_EVENT_REGIST) {
      return;
    }
    auto &keys = *static_cast<std::optional<console::host_credentials_t> *>(user);
    auto &output = keys.emplace();
    std::ranges::copy(event->host.rp_regist_key, output.registration_key.begin());
    std::ranges::copy(event->host.rp_key, output.session_key.begin());
    std::ranges::copy(event->host.server_mac, output.mac.begin());
    output.key_type = event->host.rp_key_type;
  }

  /** @brief Use the same PSN control-channel negotiation and auto_regist event as chiaki-ng. */
  bool register_device(const console::psn_target_t &target, const char *token, std::optional<console::host_credentials_t> &keys) {
    ChiakiLog log {};
    chiaki_log_init(&log, 0, nullptr, nullptr);
    ChiakiConnectInfo info {};
    info.ps5 = true;
    info.auto_regist = true;
    std::ranges::copy(target.account, info.psn_account_id);
    auto hp = chiaki_holepunch_session_init(token, &log);
    if (!hp) {
      return false;
    }
    info.holepunch_session = hp;
    ChiakiSession session {};
    // Once initialized, ChiakiSession owns and finalizes the holepunch transport even on failure.
    if (chiaki_session_init(&session, &info, &log) != CHIAKI_ERR_SUCCESS) {
      return false;
    }
    chiaki_session_set_event_cb(&session, registration_event, &keys);
    const bool started = chiaki_holepunch_upnp_discover(hp) == CHIAKI_ERR_SUCCESS &&
                         chiaki_holepunch_session_create(hp) == CHIAKI_ERR_SUCCESS &&
                         holepunch_session_create_offer(hp) == CHIAKI_ERR_SUCCESS &&
                         chiaki_holepunch_session_start(hp, target.device.data(), CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5) == CHIAKI_ERR_SUCCESS &&
                         chiaki_holepunch_session_punch_hole(hp, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL) == CHIAKI_ERR_SUCCESS &&
                         chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS;
    if (started) {
      chiaki_session_join(&session);
    }
    chiaki_session_fini(&session);
    return started && keys.has_value();
  }
}  // namespace

/** @brief Accept a single registration over an inherited private socket, never over arguments or the environment. */
int main(int argc, char **argv) {
  if (!supports_wss()) {
    return 1;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--check-wss") {
    return 0;
  }
  if (argc != 1) {
    return 1;
  }
  console::psn_target_t target {};
  std::array<char, console::max_psn_token + 1> token {};
  iovec fields[] = {{&target, sizeof(target)}, {token.data(), token.size() - 1}};
  msghdr request {};
  request.msg_iov = fields;
  request.msg_iovlen = 2;
  const auto n = recvmsg(STDIN_FILENO, &request, 0);
  if (n <= static_cast<ssize_t>(sizeof(target)) || (request.msg_flags & MSG_TRUNC) || chiaki_lib_init() != CHIAKI_ERR_SUCCESS) {
    return 1;
  }
  // A blocked network library call must never keep the server waiting after a cancel, shutdown or crash.
  std::jthread peer([](std::stop_token stop) {
    while (!stop.stop_requested()) {
      pollfd fd {STDIN_FILENO, POLLIN, 0};
      if (poll(&fd, 1, 100) > 0) {
        std::_Exit(1);
      }
    }
  });
  std::optional<console::host_credentials_t> keys;
  if (!register_device(target, token.data(), keys)) {
    return 1;
  }
  iovec values[] = {{keys->registration_key.data(), keys->registration_key.size()}, {keys->session_key.data(), keys->session_key.size()}, {&keys->key_type, sizeof(keys->key_type)}, {keys->mac.data(), keys->mac.size()}};
  msghdr result {};
  result.msg_iov = values;
  result.msg_iovlen = std::size(values);
  return sendmsg(STDIN_FILENO, &result, MSG_NOSIGNAL) > 0 ? 0 : 1;
}
