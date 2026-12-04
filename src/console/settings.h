/**
 * @file src/console/settings.h
 * @brief Persist Console settings in the Sunshine configuration directory.
 */
#pragma once

#include <filesystem>
#include <nlohmann/json_fwd.hpp>

namespace console {
  /**
   * @brief Atomically replace a settings file with a user-only JSON file.
   * @param path Destination in an existing configuration directory.
   * @param value Complete settings to publish.
   */
  void write_private_settings(const std::filesystem::path &path, const nlohmann::json &value);
}  // namespace console
