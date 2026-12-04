/**
 * @file src/console/psn_registration.h
 * @brief Private local socket contract for the short-lived Sony registration helper.
 */
#pragma once

#include "chiaki_host.h"
#include "psn_account.h"

#include <filesystem>

namespace console {
  /** @brief Fixed-size prefix of the private socket request, followed by the OAuth access token. */
  struct psn_target_t {
    std::array<std::uint8_t, 8> account;  ///< Sony account ID in Chiaki byte order.
    std::array<std::uint8_t, 32> device;  ///< Selected PS5 device UID from Sony.
  };

  constexpr std::size_t max_psn_token = 8192;  ///< Maximum OAuth token length accepted by the helper.

  /** @brief Retrieve real registration keys from the authorized PS5, stopping on cancellation or timeout. */
  const char *run_psn_registration(const psn_account::registration_t &registration, host_credentials_t &keys, const std::function<bool()> &canceled, std::filesystem::path helper = {});
}  // namespace console
