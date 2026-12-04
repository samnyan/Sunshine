/**
 * @file tests/unit/platform/linux/test_console_host_store.cpp
 * @brief Exercise persisted registrations and redaction across edits and restart.
 */
#include "../../../tests_common.h"

#ifdef SUNSHINE_ENABLE_CONSOLE
  #include "src/console/host_store.h"
  #include "src/uuid.h"

  #include <fstream>
  #include <numeric>
  #include <sys/stat.h>

namespace {
  /** @brief Isolate each registration store in an empty temporary directory. */
  class ConsoleHostStoreTest: public testing::Test {
  protected:
    void SetUp() override {
      std::filesystem::create_directory(path.parent_path());
    }

    void TearDown() override {
      std::filesystem::remove_all(path.parent_path());
    }

    std::filesystem::path path = std::filesystem::temp_directory_path() / uuid_util::uuid_t::generate().string() / "hosts.json";  ///< Isolated private file.
  };
}  // namespace

TEST_F(ConsoleHostStoreTest, PrivateRegistrationSurvivesRestartAndCannotBeBoundTwice) {
  console::host_store_t hosts(path);
  const auto id = hosts.save({}, "Living room", "192.0.2.1");
  const auto other = hosts.save({}, "Bedroom", "192.0.2.2");
  console::host_credentials_t keys {};
  std::copy_n("deadbeef", 8, keys.registration_key.begin());
  std::iota(keys.session_key.begin(), keys.session_key.end(), 1);
  keys.mac[0] = 2;
  hosts.register_host(id, "192.0.2.1", keys);
  EXPECT_THROW(hosts.register_host(other, "192.0.2.2", keys), std::invalid_argument);
  EXPECT_THROW(hosts.register_host(id, "192.0.2.3", keys), std::invalid_argument);
  console::host_store_t restored(path);
  ASSERT_TRUE(restored.get(id).credentials);
  EXPECT_EQ(restored.get(id).credentials->session_key, keys.session_key);
  EXPECT_EQ(restored.get(id).credentials->registration_key, keys.registration_key);
  EXPECT_FALSE(restored.get(other).credentials);
  for (const auto &host : restored.list()) {
    EXPECT_EQ(host.size(), host.at("registered").get<bool>() ? 5 : 4);
    EXPECT_TRUE(host.contains("registered"));
    EXPECT_FALSE(host.contains("credentials"));
  }
  struct stat info {};
  ASSERT_EQ(stat(path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0600);
  restored.remove(id);
  EXPECT_EQ(console::host_store_t(path).list().size(), 1);
}

TEST_F(ConsoleHostStoreTest, RejectsBadInputsAndPreservesLastGoodRecord) {
  console::host_store_t hosts(path);
  const auto id = hosts.save({}, "PS5", "127.0.0.1");
  EXPECT_THROW(hosts.save(id, "PS5", "invalid"), std::invalid_argument);
  EXPECT_THROW(hosts.save({}, "Duplicate", "127.0.0.1"), std::invalid_argument);
  EXPECT_EQ(hosts.list().size(), 1);
  EXPECT_EQ(hosts.get(id).address, "127.0.0.1");
  std::ofstream(path) << R"({"schema_version":999})";
  EXPECT_THROW({ console::host_store_t invalid(path); }, std::invalid_argument);
}

/** @brief Keep an editable PSN account ID in private storage and carry it through key updates. */
TEST_F(ConsoleHostStoreTest, StoresAccountIdIndependentlyFromRegistrationKeys) {
  console::host_store_t store(path);
  constexpr auto account = "AQIDBAUGBwg=";
  const auto bytes = console::decode_host_account_id(account);
  EXPECT_EQ(console::encode_host_account_id(bytes), account);
  EXPECT_THROW(console::decode_host_account_id("AQIDBAUGBw=="), std::invalid_argument);
  EXPECT_THROW(console::decode_host_account_id("AQIDBAUGB-g="), std::invalid_argument);
  const auto id = store.save({}, "Room", "192.0.2.1", account);
  EXPECT_EQ(store.get(id).account_id, account);
  EXPECT_FALSE(store.list().front().contains("account_id"));
  EXPECT_THROW(store.save(id, "New name", "192.0.2.1", "invalid"), std::invalid_argument);
  EXPECT_EQ(store.get(id).name, "Room");

  console::host_credentials_t keys {};
  std::copy_n("deadbeef", 8, keys.registration_key.begin());
  keys.session_key.fill(1);
  keys.mac[0] = 2;
  constexpr auto updated_account = "AAAAAAAAAAE=";
  store.register_host(id, "192.0.2.1", keys, updated_account);
  EXPECT_FALSE(store.export_registrations().front().contains("account_id"));
  console::host_store_t restored(path);
  EXPECT_EQ(restored.get(id).account_id, updated_account);
  EXPECT_EQ(restored.save(id, "New name", "192.0.2.2"), id);
  EXPECT_EQ(restored.get(id).account_id, updated_account);
  EXPECT_EQ(restored.save(id, "New name", "192.0.2.2", ""), id);
  EXPECT_TRUE(console::host_store_t(path).get(id).account_id.empty());
}

/** @brief Keep registered host IDs and private account details when importing Chiaki registrations. */
TEST_F(ConsoleHostStoreTest, ImportsRegistrationsAtomicallyAndPreservesStableReferences) {
  console::host_store_t store(path);
  const auto original = store.save({}, "Original", "192.0.2.1", "AQIDBAUGBwg=");
  const nlohmann::json keys {{"mac", "010203040506"}, {"registration_key", "64656164626565660000000000000000"}, {"session_key", "000102030405060708090a0b0c0d0e0f"}, {"key_type", 2u}};
  nlohmann::json row {{"name", "Room"}, {"address", "192.0.2.1"}, {"credentials", keys}};
  auto another = row;
  another["name"] = "Other";
  another["address"] = "192.0.2.2";
  another["credentials"]["mac"] = "010203040507";
  ASSERT_EQ(store.import_registrations({row, another}, ""), original);
  row["address"] = "192.0.2.2";
  another["address"] = "192.0.2.1";
  EXPECT_THROW(store.import_registrations({row, another}, original), std::invalid_argument);
  EXPECT_EQ(store.get(original).address, "192.0.2.1");
  EXPECT_THROW(store.import_registrations({row}, ""), std::invalid_argument);
  ASSERT_EQ(store.import_registrations({row, another}, ""), original);
  EXPECT_EQ(store.get(original).address, "192.0.2.2");
  EXPECT_EQ(store.get(original).account_id, "AQIDBAUGBwg=");
  EXPECT_EQ(store.export_registrations().size(), 2);
  EXPECT_EQ(console::host_store_t(path).export_registrations(), store.export_registrations());
  EXPECT_THROW(store.import_registrations({row, row}, ""), std::invalid_argument);
  EXPECT_THROW(store.import_registrations(nlohmann::json::array(), ""), std::invalid_argument);
}
#endif
