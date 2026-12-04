/**
 * @file src/console/psn_registration.cpp
 * @brief Run the PSN WebSocket transport separately from Sunshine's system curl and media threads.
 */
#include "psn_registration.h"

#include "src/utility.h"

#include <cerrno>
#include <filesystem>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace console {
  const char *run_psn_registration(const psn_account::registration_t &registration, host_credentials_t &keys, const std::function<bool()> &canceled, std::filesystem::path helper) {
    const auto &token = registration.access_token;
    if (token.empty() || token.size() > max_psn_token || token.find('\0') != std::string::npos) {
      return "invalid_psn_ticket";
    }
    if (helper.empty()) {
      helper = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "sunshine-psn-register";
    }
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0) {
      return "psn_helper_unavailable";
    }
    auto close_pair = util::fail_guard([&] {
      close(sockets[0]);
      if (sockets[1] >= 0) {
        close(sockets[1]);
      }
    });
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
      return "psn_helper_unavailable";
    }
    auto free_actions = util::fail_guard([&] {
      posix_spawn_file_actions_destroy(&actions);
    });
    if (posix_spawn_file_actions_addclose(&actions, sockets[0]) != 0 || posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO) != 0) {
      return "psn_helper_unavailable";
    }
    char name[] = "sunshine-psn-register";
    char *args[] = {name, nullptr};
    pid_t pid;
    if (posix_spawn(&pid, helper.c_str(), &actions, nullptr, args, environ) != 0) {
      return "psn_helper_unavailable";
    }
    close(sockets[1]);
    sockets[1] = -1;
    auto reap = util::fail_guard([&] {
      shutdown(sockets[0], SHUT_RDWR);
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    });
    psn_target_t target {registration.account_id, registration.device_uid};
    iovec fields[] = {{&target, sizeof(target)}, {const_cast<char *>(token.data()), token.size()}};
    msghdr packet {};
    packet.msg_iov = fields;
    packet.msg_iovlen = 2;
    if (sendmsg(sockets[0], &packet, MSG_NOSIGNAL) < 0) {
      return "psn_helper_unavailable";
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!canceled() && std::chrono::steady_clock::now() < deadline) {
      pollfd fd {sockets[0], POLLIN, 0};
      const int ready = poll(&fd, 1, 100);
      if (ready < 0 && errno != EINTR) {
        return "psn_registration_failed";
      }
      if (ready > 0) {
        iovec values[] = {{keys.registration_key.data(), keys.registration_key.size()}, {keys.session_key.data(), keys.session_key.size()}, {&keys.key_type, sizeof(keys.key_type)}, {keys.mac.data(), keys.mac.size()}};
        msghdr result {};
        result.msg_iov = values;
        result.msg_iovlen = std::size(values);
        const auto count = recvmsg(fd.fd, &result, MSG_TRUNC);
        const auto expected = keys.registration_key.size() + keys.session_key.size() + sizeof(keys.key_type) + keys.mac.size();
        if (count == static_cast<ssize_t>(expected) && valid_host_credentials(keys)) {
          return "";
        }
        return "psn_registration_failed";
      }
    }
    return canceled() ? "registration_canceled" : "psn_registration_timeout";
  }
}  // namespace console
