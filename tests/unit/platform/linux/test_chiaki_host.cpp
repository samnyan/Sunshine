/**
 * @file tests/unit/platform/linux/test_chiaki_host.cpp
 * @brief Exercise the PS5 host adapter against loopback protocol peers.
 */
#include <gtest/gtest.h>

#if defined(SUNSHINE_ENABLE_CONSOLE)
  #include "src/console/chiaki_host.h"

  #include <algorithm>
  #include <arpa/inet.h>
  #include <chiaki/discovery.h>
  #include <chiaki/rpcrypt.h>
  #include <chrono>
  #include <poll.h>
  #include <string_view>
  #include <thread>
  #include <unistd.h>

namespace {
  using namespace std::chrono_literals;
  using namespace std::string_view_literals;
  using namespace console;

  constexpr int session_port = 9295;  ///< Native LAN registration and session request port.

  /** @brief Close a socket when a loopback test exits. */
  struct socket_t {
    int fd {-1};  ///< Owned file descriptor.

    /** @brief Release the descriptor when valid. */
    ~socket_t() {
      if (fd >= 0) {
        close(fd);
      }
    }
  };

  /** @brief Open a test peer on the loopback interface. */
  bool bind_loopback(socket_t &peer, int type, int port) {
    peer.fd = socket(AF_INET, type, 0);
    if (peer.fd < 0) {
      return false;
    }
    const int reuse = 1;
    setsockopt(peer.fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return bind(peer.fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0;
  }

  /** @brief Wait for input without risking an unbounded test. */
  bool readable(int fd, std::chrono::milliseconds timeout = 2500ms) {
    pollfd ready {fd, POLLIN, 0};
    return poll(&ready, 1, timeout.count()) == 1 && (ready.revents & POLLIN);
  }

  /** @brief Read a UDP datagram from a simulated PS5 client. */
  std::string receive(int fd, sockaddr_in &source) {
    std::array<char, 512> buffer {};
    socklen_t source_size = sizeof(source);
    const auto size = recvfrom(fd, buffer.data(), buffer.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&source), &source_size);
    return size > 0 ? std::string {buffer.data(), static_cast<std::size_t>(size)} : std::string {};
  }

  /** @brief Read the test client's HTTP request including any registration body. */
  std::string read_request(int fd) {
    std::string request;
    std::array<char, 1024> buffer {};
    while (readable(fd)) {
      const auto count = recv(fd, buffer.data(), buffer.size(), 0);
      if (count <= 0) {
        break;
      }
      request.append(buffer.data(), count);
      const auto split = request.find("\r\n\r\n");
      if (split != request.npos) {
        const auto length = request.find("Content-Length: ");
        const auto body_size = length == request.npos ? 0 : std::stoul(request.substr(length + sizeof("Content-Length: ") - 1));
        if (request.size() >= split + 4 + body_size) {
          break;
        }
      }
    }
    return request;
  }

  /** @brief Wait for an adapter operation to complete. */
  std::optional<host_operation_status_t> finish(const chiaki_host_t &host, host_operation_id_t id) {
    const auto deadline = std::chrono::steady_clock::now() + 2500ms;
    do {
      const auto snapshot = host.operation(id);
      if (!snapshot || (snapshot->state != host_operation_state_e::queued && snapshot->state != host_operation_state_e::running)) {
        return snapshot;
      }
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    ADD_FAILURE() << "Host operation did not finish: " << id;
    return std::nullopt;
  }

  /** @brief Provide dummy credentials scoped to loopback protocol tests. */
  host_connection_t fake_host() {
    host_connection_t value {.host_id = "fake-ps5", .address = "127.0.0.1"};
    std::ranges::copy("1234abcd"sv, value.credentials.registration_key.begin());
    value.credentials.session_key.fill(42);
    return value;
  }

  /** @brief Provide a test account ID and a PIN that starts with leading zeroes. */
  host_pairing_t fake_pairing() {
    return {.address = "127.0.0.1", .account_id = {1, 2, 3, 4, 5, 6, 7, 8}, .pin = "00000042"};
  }

  /** @brief Read and answer the registration probe on the loopback test socket. */
  void request_registration(int udp) {
    sockaddr_in source {};
    ASSERT_TRUE(readable(udp));
    EXPECT_TRUE(receive(udp, source).starts_with("SRC3"));
    EXPECT_EQ(sendto(udp, "RES3", 4, 0, reinterpret_cast<const sockaddr *>(&source), sizeof(source)), 4);
  }

  /** @brief Generate the encrypted test registration response for the client's synthetic PIN. */
  std::string registration_reply(const std::string &request) {
    const auto split = request.find("\r\n\r\n");
    if (split == request.npos || request.size() <= split + 4 + 0x1e0) {
      return {};
    }
    const auto body = reinterpret_cast<const std::uint8_t *>(request.data() + split + 4);
    std::array<std::uint8_t, CHIAKI_RPCRYPT_KEY_SIZE> ambassador {};
    std::array<std::uint8_t, CHIAKI_RPCRYPT_KEY_SIZE> zero_encoded {};
    const auto target = CHIAKI_TARGET_PS5_1;
    EXPECT_EQ(chiaki_rpcrypt_aeropause(target, body[0] >> 3, zero_encoded.data(), ambassador.data()), CHIAKI_ERR_SUCCESS);
    // The LAN request splits its registration challenge across two eight-byte fields.
    for (std::size_t i = 0; i < ambassador.size(); ++i) {
      const auto encoded = body[i < 8 ? 0x191 + i : 0xc7 + i - 8];
      const auto offset = static_cast<int>(i) - 0x2d;
      ambassador[i] = static_cast<std::uint8_t>(encoded - offset) ^ static_cast<std::uint8_t>(zero_encoded[i] - offset);
    }
    ChiakiRPCrypt crypt {};
    EXPECT_EQ(chiaki_rpcrypt_init_regist(&crypt, target, ambassador.data(), body[0x18d] & 0x1f, 42), CHIAKI_ERR_SUCCESS);
    std::string decoded(request.size() - split - 4 - 0x1e0, '\0');
    EXPECT_EQ(chiaki_rpcrypt_decrypt(&crypt, 0, body + 0x1e0, reinterpret_cast<std::uint8_t *>(decoded.data()), decoded.size()), CHIAKI_ERR_SUCCESS);
    EXPECT_NE(decoded.find("AQIDBAUGBwg="), decoded.npos);

    std::string payload = "PS5-Nickname: Fake PS5\r\nPS5-RegistKey: 3132333461626364\r\nRP-KeyType: 7\r\nRP-Key: 2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a\r\nPS5-Mac: 010203040506\r\n";
    auto payload_bytes = reinterpret_cast<std::uint8_t *>(payload.data());
    EXPECT_EQ(chiaki_rpcrypt_encrypt(&crypt, 0, payload_bytes, payload_bytes, payload.size()), CHIAKI_ERR_SUCCESS);
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload;
  }
}  // namespace

/** @brief Reject invalid host addresses, key material and unrelated session commands. */
TEST(ChiakiHost, ValidatesConsoleCommands) {
  EXPECT_TRUE(valid_host_address("127.0.0.1"));
  EXPECT_FALSE(valid_host_address("127.0.0.1:9295"));
  EXPECT_FALSE(valid_host_address("localhost"));
  EXPECT_FALSE(valid_host_address("127.0.0.1\0extra"sv));
  EXPECT_FALSE(valid_host_address("0.0.0.0"));
  EXPECT_FALSE(valid_host_address("224.0.0.1"));
  EXPECT_FALSE(valid_host_address("255.255.255.255"));
  EXPECT_FALSE(valid_host_credentials({}));
  auto credentials = fake_host().credentials;
  EXPECT_TRUE(valid_host_credentials(credentials));
  credentials.registration_key.back() = 'a';
  EXPECT_FALSE(valid_host_credentials(credentials));

  chiaki_host_t host;
  EXPECT_EQ(host.session().state, host_session_state_e::disconnected);
  EXPECT_FALSE(host.session().video_connected);
  EXPECT_FALSE(host.session().audio_connected);
  EXPECT_FALSE(host.session().controller_connected);
  EXPECT_EQ(host.connect({}), 0);
  EXPECT_EQ(host.disconnect(""), 0);
  EXPECT_EQ(host.standby("fake-ps5"), 0);
  EXPECT_EQ(host.reconnect(fake_host()), 0);
  EXPECT_EQ(host.wake({}), 0);
  EXPECT_EQ(host.pair(fake_pairing(), {}), 0);
  EXPECT_EQ(host.discover("localhost"), 0);
  EXPECT_EQ(host.discover("127.0.0.1", 0ms), 0);
  EXPECT_FALSE(host.submit_login_pin("fake-ps5", "0042"));
  EXPECT_FALSE(host.cancel(0));
  EXPECT_FALSE(host.operation(100));
}

/** @brief Treat repeated disconnects of an already stopped host as successful. */
TEST(ChiakiHost, DisconnectsAnIdleHostWithoutQueuingWork) {
  chiaki_host_t host;
  const auto discovery = host.discover("127.0.0.1", 10s);
  ASSERT_NE(discovery, 0);
  for (int i = 0; i < 40; ++i) {
    const auto stop = host.disconnect("fake-ps5");
    ASSERT_NE(stop, 0);
    const auto [session, operation] = host.snapshot(stop);
    EXPECT_EQ(session.state, host_session_state_e::disconnected);
    ASSERT_TRUE(operation);
    EXPECT_EQ(operation->state, host_operation_state_e::succeeded);
  }
  ASSERT_TRUE(host.cancel(discovery));
  const auto result = finish(host, discovery);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->state, host_operation_state_e::canceled);
}

/** @brief Discover a standby PS5 and send its wake request without opening a Remote Play session. */
TEST(ChiakiHost, DiscoversAndWakesALoopbackConsole) {
  socket_t udp;
  ASSERT_TRUE(bind_loopback(udp, SOCK_DGRAM, CHIAKI_DISCOVERY_PORT_PS5));
  chiaki_host_t host;
  const auto discover = host.discover("127.0.0.1", 350ms);
  ASSERT_NE(discover, 0);
  sockaddr_in source {};
  ASSERT_TRUE(readable(udp.fd));
  EXPECT_TRUE(receive(udp.fd, source).starts_with("SRCH * HTTP/1.1"));
  constexpr auto reply = "HTTP/1.1 620 Server Standby\r\ndevice-discovery-protocol-version:00030010\r\nhost-id:0123456789ab\r\nhost-name:Fake PS5\r\n\r\n"sv;
  ASSERT_EQ(sendto(udp.fd, reply.data(), reply.size(), 0, reinterpret_cast<const sockaddr *>(&source), sizeof(source)), reply.size());
  const auto result = finish(host, discover);
  ASSERT_TRUE(result);
  ASSERT_EQ(result->state, host_operation_state_e::succeeded);
  ASSERT_EQ(result->hosts.size(), 1);
  EXPECT_EQ(result->hosts.front().power, host_power_e::standby);
  EXPECT_EQ(result->hosts.front().address, "127.0.0.1");
  EXPECT_EQ(result->hosts.front().name, "Fake PS5");

  const auto wake = host.wake(fake_host());
  ASSERT_NE(wake, 0);
  ASSERT_TRUE(readable(udp.fd));
  const auto packet = receive(udp.fd, source);
  EXPECT_TRUE(packet.starts_with("WAKEUP * HTTP/1.1"));
  EXPECT_NE(packet.find("user-credential:305441741"), packet.npos);
  const auto sent = finish(host, wake);
  ASSERT_TRUE(sent);
  EXPECT_EQ(sent->state, host_operation_state_e::succeeded);
  EXPECT_EQ(host.session().state, host_session_state_e::disconnected);
}

/** @brief Keep directed power probes independent of user-issued commands and use only actual replies. */
TEST(ChiakiHost, ObservesPowerWithoutOccupyingTheCommandWorker) {
  socket_t udp;
  ASSERT_TRUE(bind_loopback(udp, SOCK_DGRAM, CHIAKI_DISCOVERY_PORT_PS5));
  chiaki_host_t host;
  EXPECT_TRUE(host.observe({}).empty());
  EXPECT_TRUE(host.observe({"127.0.0.1"}).empty());
  sockaddr_in source {};
  ASSERT_TRUE(readable(udp.fd));
  EXPECT_TRUE(receive(udp.fd, source).starts_with("SRCH * HTTP/1.1"));

  auto respond = [&](std::string_view body, host_power_e power) {
    ASSERT_EQ(sendto(udp.fd, body.data(), body.size(), 0, reinterpret_cast<const sockaddr *>(&source), sizeof(source)), body.size());
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    do {
      const auto observed = host.observe({"127.0.0.1"});
      if (observed.size() == 1 && observed.front().power == power) {
        EXPECT_EQ(observed.front().id, "0123456789ab");
        EXPECT_EQ(observed.front().address, "127.0.0.1");
        return;
      }
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    ADD_FAILURE() << "Expected a power state from the discovery reply";
  };
  respond("HTTP/1.1 620 Server Standby\r\ndevice-discovery-protocol-version:00030010\r\nhost-id:0123456789ab\r\n\r\n"sv, host_power_e::standby);

  const auto wake = host.wake(fake_host());
  ASSERT_NE(wake, 0);
  ASSERT_TRUE(readable(udp.fd));
  sockaddr_in wake_source {};
  EXPECT_TRUE(receive(udp.fd, wake_source).starts_with("WAKEUP * HTTP/1.1"));
  ASSERT_TRUE(finish(host, wake));
  respond("HTTP/1.1 200 Ok\r\ndevice-discovery-protocol-version:00030010\r\nhost-id:0123456789ab\r\n\r\n"sv, host_power_e::on);
}

/** @brief Cancel a search and reuse the same adapter for another command. */
TEST(ChiakiHost, CancelsDiscoveryAndReusesTheWorker) {
  chiaki_host_t host;
  const auto discover = host.discover("127.0.0.1", 10s);
  ASSERT_NE(discover, 0);
  EXPECT_EQ(host.wake(fake_host()), 0);
  ASSERT_TRUE(host.cancel(discover));
  const auto canceled = finish(host, discover);
  ASSERT_TRUE(canceled);
  EXPECT_EQ(canceled->state, host_operation_state_e::canceled);
  EXPECT_FALSE(host.cancel(discover));
  const auto next = host.discover("127.0.0.1", 10ms);
  ASSERT_NE(next, 0);
  const auto done = finish(host, next);
  ASSERT_TRUE(done);
  EXPECT_EQ(done->state, host_operation_state_e::succeeded);
}

/** @brief Pass a successful official PIN registration directly to the private store. */
TEST(ChiakiHost, RegistersThroughTheConsolePinAndAccountId) {
  socket_t udp, listener;
  ASSERT_TRUE(bind_loopback(udp, SOCK_DGRAM, session_port));
  ASSERT_TRUE(bind_loopback(listener, SOCK_STREAM, session_port));
  ASSERT_EQ(listen(listener.fd, 1), 0);
  chiaki_host_t host;
  std::optional<host_credentials_t> stored;
  std::string nickname;
  const auto id = host.pair(fake_pairing(), [&](const host_credentials_t &credentials, std::string_view name) {
    stored = credentials;
    nickname = name;
    return true;
  });
  ASSERT_NE(id, 0);
  ASSERT_NO_FATAL_FAILURE(request_registration(udp.fd));
  ASSERT_TRUE(readable(listener.fd));
  socket_t peer {accept(listener.fd, nullptr, nullptr)};
  ASSERT_GE(peer.fd, 0);
  const auto request = read_request(peer.fd);
  ASSERT_TRUE(request.starts_with("POST /sie/ps5/rp/sess/rgst HTTP/1.1"));
  const auto reply = registration_reply(request);
  ASSERT_FALSE(reply.empty());
  ASSERT_EQ(send(peer.fd, reply.data(), reply.size(), MSG_NOSIGNAL), reply.size());
  const auto result = finish(host, id);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->state, host_operation_state_e::succeeded);
  EXPECT_TRUE(result->error.empty());
  EXPECT_TRUE(result->hosts.empty());
  ASSERT_TRUE(stored);
  EXPECT_EQ(stored->registration_key, fake_host().credentials.registration_key);
  EXPECT_EQ(stored->session_key, fake_host().credentials.session_key);
  EXPECT_EQ(stored->key_type, 7);
  EXPECT_EQ(nickname, "Fake PS5");
}

/** @brief Stop native registration without writing credentials when the user cancels. */
TEST(ChiakiHost, CancelsOutstandingRegistration) {
  socket_t udp;
  ASSERT_TRUE(bind_loopback(udp, SOCK_DGRAM, session_port));
  chiaki_host_t host;
  const auto id = host.pair(fake_pairing(), [](const host_credentials_t &, std::string_view) {
    ADD_FAILURE() << "Canceled registration called the credential store";
    return false;
  });
  ASSERT_NE(id, 0);
  ASSERT_TRUE(readable(udp.fd));
  ASSERT_TRUE(host.cancel(id));
  const auto result = finish(host, id);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->state, host_operation_state_e::canceled);
}

/** @brief Retry a failed native session and interrupt the second attempt with explicit disconnect. */
TEST(ChiakiHost, RetriesAndDisconnectsTheSelectedSession) {
  socket_t listener;
  ASSERT_TRUE(bind_loopback(listener, SOCK_STREAM, session_port));
  ASSERT_EQ(listen(listener.fd, 1), 0);
  chiaki_host_t host;
  const auto connect = host.connect(fake_host());
  ASSERT_NE(connect, 0);
  {
    ASSERT_TRUE(readable(listener.fd));
    socket_t peer {accept(listener.fd, nullptr, nullptr)};
    ASSERT_GE(peer.fd, 0);
    EXPECT_TRUE(read_request(peer.fd).starts_with("GET /sie/ps5/rp/sess/init HTTP/1.1"));
  }
  const auto failed = finish(host, connect);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->state, host_operation_state_e::failed);
  EXPECT_EQ(host.session().state, host_session_state_e::failed);

  auto updated = fake_host();
  updated.credentials.registration_key.front() = 'a';
  const auto retry = host.reconnect(updated);
  ASSERT_NE(retry, 0);
  ASSERT_TRUE(readable(listener.fd));
  socket_t peer {accept(listener.fd, nullptr, nullptr)};
  ASSERT_GE(peer.fd, 0);
  const auto request = read_request(peer.fd);
  EXPECT_TRUE(request.starts_with("GET /sie/ps5/rp/sess/init HTTP/1.1"));
  EXPECT_NE(request.find("RP-Registkey: 6132333461626364"), request.npos);
  EXPECT_EQ(host.session().state, host_session_state_e::reconnecting);
  const auto unrelated = host.disconnect("another-ps5");
  ASSERT_NE(unrelated, 0);
  const auto unrelated_result = host.operation(unrelated);
  ASSERT_TRUE(unrelated_result);
  EXPECT_EQ(unrelated_result->state, host_operation_state_e::succeeded);
  EXPECT_EQ(host.session().state, host_session_state_e::reconnecting);
  EXPECT_EQ(host.standby("fake-ps5"), 0);
  bool reused = false;
  EXPECT_EQ(host.reconnect(updated, &reused), retry);
  EXPECT_TRUE(reused);
  EXPECT_EQ(host.connect(updated, &reused), retry);
  EXPECT_TRUE(reused);
  EXPECT_EQ(host.connect(fake_host(), &reused), 0);
  EXPECT_FALSE(reused);
  const auto disconnect = host.disconnect("fake-ps5");
  ASSERT_NE(disconnect, 0);
  EXPECT_FALSE(host.cancel(disconnect));
  const auto interrupted = finish(host, retry);
  ASSERT_TRUE(interrupted);
  EXPECT_EQ(interrupted->state, host_operation_state_e::canceled);
  const auto stopped = finish(host, disconnect);
  ASSERT_TRUE(stopped);
  EXPECT_EQ(stopped->state, host_operation_state_e::succeeded);
  EXPECT_EQ(host.session().state, host_session_state_e::disconnected);
  EXPECT_TRUE(host.session().host_id.empty());
  EXPECT_EQ(host.reconnect(fake_host()), 0);
  EXPECT_FALSE(readable(listener.fd, 1100ms));
}

/** @brief Preserve requested media and coalesce a duplicate connection without opening another socket. */
TEST(ChiakiHost, ReusesOnlyCompatibleConnectionAttempts) {
  socket_t listener;
  ASSERT_TRUE(bind_loopback(listener, SOCK_STREAM, session_port));
  ASSERT_EQ(listen(listener.fd, 1), 0);
  chiaki_host_t host;
  auto request = fake_host();
  request.media = true;
  request.quality.height = 720;
  const auto first = host.connect(request);
  ASSERT_NE(first, 0);
  ASSERT_TRUE(readable(listener.fd));
  socket_t peer {accept(listener.fd, nullptr, nullptr)};
  ASSERT_GE(peer.fd, 0);
  ASSERT_FALSE(read_request(peer.fd).empty());

  bool reused = false;
  EXPECT_EQ(host.connect(request, &reused), first);
  EXPECT_TRUE(reused);
  const auto [session, operation] = host.snapshot(first);
  EXPECT_EQ(session.state, host_session_state_e::connecting);
  EXPECT_TRUE(session.requested_media);
  EXPECT_EQ(session.quality.height, 720);
  EXPECT_FALSE(session.media);
  ASSERT_TRUE(operation);
  EXPECT_EQ(operation->state, host_operation_state_e::running);

  request.quality.height = 1080;
  EXPECT_EQ(host.connect(request, &reused), 0);
  EXPECT_FALSE(reused);
  ASSERT_TRUE(host.cancel(first));
  const auto canceled = finish(host, first);
  ASSERT_TRUE(canceled);
  EXPECT_EQ(canceled->state, host_operation_state_e::canceled);
  EXPECT_EQ(host.session().state, host_session_state_e::disconnected);
  EXPECT_FALSE(readable(listener.fd, 50ms));
}

/** @brief Queue one visible stop while discovery occupies the worker. */
TEST(ChiakiHost, CoalescesPendingDisconnectsAndBlocksNewConnections) {
  socket_t listener, udp;
  ASSERT_TRUE(bind_loopback(listener, SOCK_STREAM, session_port));
  ASSERT_EQ(listen(listener.fd, 1), 0);
  ASSERT_TRUE(bind_loopback(udp, SOCK_DGRAM, CHIAKI_DISCOVERY_PORT_PS5));
  chiaki_host_t host;
  const auto connection = host.connect(fake_host());
  ASSERT_NE(connection, 0);
  {
    ASSERT_TRUE(readable(listener.fd));
    socket_t peer {accept(listener.fd, nullptr, nullptr)};
    ASSERT_GE(peer.fd, 0);
    ASSERT_FALSE(read_request(peer.fd).empty());
  }
  const auto failure = finish(host, connection);
  ASSERT_TRUE(failure);
  ASSERT_EQ(failure->state, host_operation_state_e::failed);

  const auto discovery = host.discover("127.0.0.1", 10s);
  ASSERT_NE(discovery, 0);
  ASSERT_TRUE(readable(udp.fd));
  sockaddr_in source {};
  ASSERT_TRUE(receive(udp.fd, source).starts_with("SRCH * HTTP/1.1"));
  const auto stop = host.disconnect("fake-ps5");
  ASSERT_NE(stop, 0);
  EXPECT_EQ(host.disconnect("fake-ps5"), stop);
  EXPECT_EQ(host.connect(fake_host()), 0);
  EXPECT_EQ(host.reconnect(fake_host()), 0);
  EXPECT_FALSE(host.cancel(stop));
  const auto [session, operation] = host.snapshot(stop);
  ASSERT_TRUE(operation);
  EXPECT_EQ(operation->state, host_operation_state_e::queued);
  EXPECT_EQ(session.state, host_session_state_e::stopping);
  EXPECT_EQ(session.host_id, "fake-ps5");
  EXPECT_TRUE(session.error.empty());

  ASSERT_TRUE(host.cancel(discovery));
  const auto stopped = finish(host, stop);
  ASSERT_TRUE(stopped);
  EXPECT_EQ(stopped->state, host_operation_state_e::succeeded);
  EXPECT_EQ(host.session().state, host_session_state_e::disconnected);
}

/** @brief Release an idle Remote Play connection attempt when its retention timer becomes enabled. */
TEST(ChiakiHost, ReleasesIdleSessionUsingRetentionPolicy) {
  socket_t listener;
  ASSERT_TRUE(bind_loopback(listener, SOCK_STREAM, session_port));
  ASSERT_EQ(listen(listener.fd, 1), 0);
  chiaki_host_t host;
  host.set_retention(true, 1);
  const auto connect = host.connect(fake_host());
  ASSERT_NE(connect, 0);
  ASSERT_TRUE(readable(listener.fd));
  socket_t peer {accept(listener.fd, nullptr, nullptr)};
  ASSERT_GE(peer.fd, 0);
  ASSERT_FALSE(read_request(peer.fd).empty());
  host.set_retention(false, 0);
  std::this_thread::sleep_for(1050ms);
  ASSERT_EQ(host.session().state, host_session_state_e::connecting);

  host.set_retention(false, 1);
  const auto result = finish(host, connect);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->state, host_operation_state_e::failed);
  EXPECT_EQ(result->error, "idle_timeout");
  EXPECT_EQ(host.session().state, host_session_state_e::disconnected);
  EXPECT_EQ(host.reconnect(fake_host()), 0);
}
#endif
