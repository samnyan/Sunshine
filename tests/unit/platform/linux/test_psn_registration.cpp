/**
 * @file tests/unit/platform/linux/test_psn_registration.cpp
 * @brief Verify private registration IPC, cancellation and rejection of incomplete results.
 */
#ifdef SUNSHINE_ENABLE_CONSOLE
  #include "src/console/psn_registration.h"
  #include "src/utility.h"
  #include "src/uuid.h"

  #include <fstream>
  #include <gtest/gtest.h>

namespace {
  /** @brief Use a local peer that speaks the real socket format without contacting a PS5. */
  class PsnRegistrationTest: public testing::Test {
  protected:
    std::filesystem::path helper = std::filesystem::temp_directory_path() / uuid_util::uuid_t::generate().string();  ///< Private peer executable.
    console::psn_account::registration_t ticket;  ///< Synthetic account ticket.
    console::host_credentials_t keys;  ///< Registration reply.

    void SetUp() override {
      ticket.account_id.fill(1);
      ticket.device_uid.fill(2);
      ticket.access_token = "fixture";
    }

    void TearDown() override {
      std::filesystem::remove(helper);
    }

    /** @brief Write the temporary helper using the same message boundaries as the production executable. */
    void peer(std::string_view action) const {
      std::ofstream(helper) << "#!/usr/bin/python3\nimport socket,struct,sys\ns=socket.socket(fileno=0)\nassert len(sys.argv)==1\nassert s.recv(9000)==b'\\1'*8+b'\\2'*32+b'fixture'\n"
                            << action << '\n';
      std::filesystem::permissions(helper, std::filesystem::perms::owner_all);
    }
  };
}  // namespace

TEST_F(PsnRegistrationTest, ReceivesExactPrivateRecord) {
  peer("s.send(struct.pack('=16s16sI6s',b'deadbeef',bytes(range(16)),9,b'ABCDEF'))");
  EXPECT_STREQ(console::run_psn_registration(ticket, keys, [] {
                 return false;
               },
                                             helper),
               "");
  EXPECT_EQ(keys.key_type, 9u);
  EXPECT_EQ(keys.session_key.back(), 15);
  EXPECT_EQ(keys.mac.front(), 'A');
}

TEST_F(PsnRegistrationTest, RejectsMalformedRepliesAndInvalidTickets) {
  EXPECT_STREQ(console::run_psn_registration(ticket, keys, [] {
                 return false;
               },
                                             helper),
               "psn_helper_unavailable");
  peer("s.send(b'x'*43)");
  EXPECT_STREQ(console::run_psn_registration(ticket, keys, [] {
                 return false;
               },
                                             helper),
               "psn_registration_failed");
  peer("s.send(bytes(42))");
  EXPECT_STREQ(console::run_psn_registration(ticket, keys, [] {
                 return false;
               },
                                             helper),
               "psn_registration_failed");
  ticket.access_token.clear();
  EXPECT_STREQ(console::run_psn_registration(ticket, keys, [] {
                 return false;
               },
                                             helper),
               "invalid_psn_ticket");
}

TEST_F(PsnRegistrationTest, CancelsAWaitingPeerWithoutPersistingAResult) {
  peer("assert s.recv(1)==b''");
  EXPECT_STREQ(console::run_psn_registration(ticket, keys, [] {
                 return true;
               },
                                             helper),
               "registration_canceled");
}
#endif
