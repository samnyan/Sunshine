/**
 * @file src/console/settings.cpp
 * @brief Write private Console settings before publishing them to readers.
 */
#include "settings.h"

#include "src/utility.h"

#include <cerrno>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <system_error>
#include <unistd.h>

namespace console {
  void write_private_settings(const std::filesystem::path &path, const nlohmann::json &value) {
    const auto data = value.dump(2) + '\n';
    auto temp = path.string() + ".XXXXXX";
    const int fd = mkstemp(temp.data());
    if (fd < 0) {
      throw std::system_error(errno, std::generic_category(), "Create private Console settings");
    }
    auto cleanup = util::fail_guard([&]() {
      close(fd);
      unlink(temp.c_str());
    });
    for (std::size_t offset = 0; offset < data.size();) {
      const auto n = write(fd, data.data() + offset, data.size() - offset);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        throw std::system_error(n < 0 ? errno : EIO, std::generic_category(), "Write private Console settings");
      }
      offset += static_cast<std::size_t>(n);
    }
    if (fsync(fd) < 0) {
      throw std::system_error(errno, std::generic_category(), "Flush private Console settings");
    }
    std::filesystem::rename(temp, path);
    close(fd);
    cleanup.disable();
  }
}  // namespace console
