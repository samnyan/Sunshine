/**
 * @file src/platform/linux/console_alsa.cpp
 * @brief Read audio from a selected ALSA input for the Console encoder.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

// lib includes
#include <alsa/asoundlib.h>

// local includes
#include "console_alsa.h"
#include "src/logging.h"

namespace platf::console {
  using namespace std::chrono_literals;
  using namespace std::string_view_literals;

  namespace {
    namespace fs = std::filesystem;

    const fs::path sound_devices {"/dev/snd"};  ///< Native ALSA control nodes and udev aliases.
    constexpr std::array persistent_audio_dirs {"by-id"sv, "by-path"sv};  ///< Card aliases in preference order.
    constexpr auto pcm_device_separator = ",DEV="sv;  ///< Separates a persistent card ID from its PCM device number.

    /** @brief An ALSA PCM device number at a persistent hardware card alias. */
    struct persistent_audio_t {
      std::string_view directory;  ///< udev alias directory, by-id or by-path.
      std::string_view card;  ///< Alias basename used to find the control node.
      int device;  ///< Capture PCM index on that card.
    };

    /**
     * @brief Read a nonnegative ALSA device or card index.
     * @param value Decimal representation of the index.
     * @return Index when all characters are consumed and the value fits in an int.
     */
    std::optional<int> audio_index(std::string_view value) {
      if (value.empty() || value.find_first_not_of("0123456789") != value.npos) {
        return std::nullopt;
      }
      int index {};
      const auto result = std::from_chars(value.data(), value.data() + value.size(), index);
      return result.ec == std::errc {} ? std::optional {index} : std::nullopt;
    }

    /**
     * @brief Parse an audio selection that identifies a card by its udev alias.
     * @param name Configured selection, such as by-path:pci-0000:00:1f.3,DEV=0.
     * @return Card alias and PCM device number when the selector is valid.
     */
    std::optional<persistent_audio_t> persistent_audio_input(std::string_view name) {
      const auto colon = name.find(':');
      const auto separator = name.rfind(pcm_device_separator);
      const auto directory = name.substr(0, colon);
      if (colon == name.npos || separator == name.npos || separator <= colon || std::ranges::find(persistent_audio_dirs, directory) == persistent_audio_dirs.end()) {
        return std::nullopt;
      }
      const auto card = name.substr(colon + 1, separator - colon - 1);
      const auto device = audio_index(name.substr(separator + pcm_device_separator.size()));
      if (!device || card.empty() || card == "."sv || card == ".."sv || card.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:+@-") != card.npos) {
        return std::nullopt;
      }
      return persistent_audio_t {directory, card, *device};
    }

    /**
     * @brief Find the current ALSA card index referenced by a persistent control-device alias.
     * @param alias Path of an entry in the sound device alias directory.
     * @return The index of a live control node in the corresponding sound device root.
     */
    std::optional<int> audio_card_index(const fs::path &alias) {
      std::error_code error;
      const auto target = fs::canonical(alias, error);
      constexpr auto prefix = "controlC"sv;
      if (error) {
        return std::nullopt;
      }
      const auto root = fs::canonical(alias.parent_path().parent_path(), error);
      const auto filename = target.filename().string();
      if (error || target.parent_path() != root || !filename.starts_with(prefix)) {
        return std::nullopt;
      }
      return audio_index(std::string_view {filename}.substr(prefix.size()));
    }

    /**
     * @brief Find the most stable alias offered for each currently visible card.
     * @param devices ALSA device directory.
     * @return Persistent selector prefixes keyed by the current ALSA card number.
     */
    std::map<int, std::string> persistent_audio_cards(const fs::path &devices) {
      std::map<int, std::string> cards;
      for (const auto directory : persistent_audio_dirs) {
        std::vector<fs::path> aliases;
        std::error_code error;
        for (fs::directory_iterator it {devices / directory, error}; !error && it != fs::directory_iterator {}; it.increment(error)) {
          aliases.push_back(it->path());
        }
        std::ranges::sort(aliases);
        for (const auto &alias : aliases) {
          const auto id = std::format("{}:{}", directory, alias.filename().string());
          if (const auto card = audio_card_index(alias); card && valid_audio_input(id + ",DEV=0")) {
            cards.try_emplace(*card, id);
          }
        }
      }
      return cards;
    }
  }  // namespace

  bool valid_audio_input(std::string_view name) {
    constexpr auto identifier_chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-"sv;
    constexpr auto argument_chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-,="sv;
    const auto colon = name.find(':');
    const auto identifier = name.substr(0, colon);
    if (name.empty()) {
      return true;
    }
    if (name.size() > 255 || identifier.empty() || identifier.find_first_not_of(identifier_chars) != name.npos || identifier == "file"sv || identifier == "tee"sv) {
      return false;
    }
    if (colon == name.npos) {
      return true;
    }
    if (persistent_audio_input(name)) {
      return true;
    }
    // Only standard capture selectors take inline arguments. Other inputs use a local ALSA alias.
    const auto arguments = name.substr(colon + 1);
    return (identifier == "hw"sv || identifier == "plughw"sv || identifier == "sysdefault"sv || identifier == "dsnoop"sv) && !arguments.empty() && arguments.find_first_not_of(argument_chars) == name.npos;
  }

  std::vector<std::pair<std::string, std::string>> list_audio_inputs() {
    std::map<std::string, std::string> devices;
    const auto persistent = persistent_audio_cards(sound_devices);
    snd_ctl_card_info_t *card_info = nullptr;
    snd_pcm_info_t *pcm_info = nullptr;
    snd_ctl_card_info_alloca(&card_info);
    snd_pcm_info_alloca(&pcm_info);
    for (int card = -1; snd_card_next(&card) == 0 && card >= 0;) {
      snd_ctl_t *handle = nullptr;
      if (snd_ctl_open(&handle, std::format("hw:{}", card).c_str(), SND_CTL_NONBLOCK) < 0) {
        continue;
      }
      const std::unique_ptr<snd_ctl_t, decltype(&snd_ctl_close)> control {handle, snd_ctl_close};
      if (snd_ctl_card_info(handle, card_info) < 0) {
        continue;
      }
      for (int device = -1; snd_ctl_pcm_next_device(handle, &device) == 0 && device >= 0;) {
        snd_pcm_info_set_device(pcm_info, device);
        snd_pcm_info_set_subdevice(pcm_info, 0);
        snd_pcm_info_set_stream(pcm_info, SND_PCM_STREAM_CAPTURE);
        if (snd_ctl_pcm_info(handle, pcm_info) == 0) {
          const auto alias = persistent.find(card);
          auto name = alias != persistent.end() ? std::format("{},DEV={}", alias->second, device) : std::format("plughw:CARD={},DEV={}", snd_ctl_card_info_get_id(card_info), device);
          auto description = std::format("{} / {}", snd_ctl_card_info_get_name(card_info), snd_pcm_info_get_name(pcm_info));
          devices.try_emplace(std::move(name), std::move(description));
        }
      }
    }

    void **hints = nullptr;
    if (snd_device_name_hint(-1, "pcm", &hints) == 0 && hints) {
      const std::unique_ptr<void *, decltype(&snd_device_name_free_hint)> names {hints, snd_device_name_free_hint};
      for (auto item = names.get(); *item; ++item) {
        const std::unique_ptr<char, decltype(&std::free)> direction {snd_device_name_get_hint(*item, "IOID"), std::free};
        if (direction && std::string_view {direction.get()} != "Input"sv) {
          continue;
        }
        const std::unique_ptr<char, decltype(&std::free)> name {snd_device_name_get_hint(*item, "NAME"), std::free};
        const std::unique_ptr<char, decltype(&std::free)> description {snd_device_name_get_hint(*item, "DESC"), std::free};
        if (name && *name.get() && valid_audio_input(name.get())) {
          std::string label = description ? description.get() : name.get();
          std::ranges::replace(label, '\n', ' ');
          std::ranges::replace(label, '\r', ' ');
          devices.try_emplace(name.get(), std::move(label));
        }
      }
    }
    return {devices.begin(), devices.end()};
  }

  namespace {
    std::mutex activity_mutex;  ///< Serializes replacement and inspection of the active PCM observer.

    /** @brief Let ALSA convert samples from a fixed-rate slave PCM into encoder-rate float stereo. */
    int open_capture_pcm(snd_pcm_t **pcm, const std::string &device, unsigned input_rate) {
      if (!input_rate) {
        return snd_pcm_open(pcm, device.c_str(), SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
      }
      snd_config_t *global = nullptr;
      if (const int error = snd_config_update_ref(&global); error < 0) {
        return error;
      }
      const std::unique_ptr<snd_config_t, decltype(&snd_config_unref)> global_ref {global, snd_config_unref};
      snd_config_t *copy = nullptr;
      if (const int error = snd_config_copy(&copy, global); error < 0) {
        return error;
      }
      const std::unique_ptr<snd_config_t, decltype(&snd_config_delete)> config {copy, snd_config_delete};
      // The caller has validated this identifier against the capture selector allowlist.
      const auto definition = std::format("pcm.sunshine_profile_input {{ type plug slave {{ pcm \"{}\" rate {} }} }}", device.starts_with("plughw:") ? device.substr(4) : device, input_rate);
      snd_input_t *input = nullptr;
      if (const int error = snd_input_buffer_open(&input, definition.data(), definition.size()); error < 0) {
        return error;
      }
      const std::unique_ptr<snd_input_t, decltype(&snd_input_close)> buffer {input, snd_input_close};
      if (const int error = snd_config_load(copy, input); error < 0) {
        return error;
      }
      return snd_pcm_open_lconf(pcm, "sunshine_profile_input", SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK, copy);
    }
  }  // namespace

  std::weak_ptr<alsa_capture_t::activity_t> alsa_capture_t::current_;

  nlohmann::json alsa_capture_t::status(std::uint64_t generation) {
    const std::scoped_lock lock(activity_mutex);
    const auto current = current_.lock();
    if (current && current->generation == generation) {
      const auto last = current->last_frame.load();
      if (last && clock_t::now() - clock_t::time_point {clock_t::duration {last}} < 1s) {
        return {{"device", current->device}, {"sample_rate", current->rate}};
      }
    }
    return nullptr;
  }

  alsa_capture_t::alsa_capture_t(std::string device, unsigned int sample_rate, std::chrono::milliseconds packet_period, unsigned int input_rate, std::uint64_t generation):
      activity_ {std::shared_ptr<activity_t>(new activity_t {device, generation, input_rate ? input_rate : sample_rate})},
      input_rate_ {input_rate},
      device_ {std::move(device)},
      sample_rate_ {sample_rate},
      buffer_time_us_ {static_cast<unsigned int>(std::chrono::microseconds {std::max(40ms, packet_period * 3)}.count())} {
    // Let ALSA adapt the hardware's native sample format, rate and channel count.
    if (device_.starts_with("hw:")) {
      device_.insert(0, "plug");
    }
  }

  void alsa_capture_t::pcm_closer_t::operator()(_snd_pcm *pcm) const {
    snd_pcm_close(pcm);
  }

  bool alsa_capture_t::open() {
    if (!valid_audio_input(device_)) {
      retry(-EINVAL);
      return false;
    }

    std::string resolved;
    const auto persistent = persistent_audio_input(device_);
    if (persistent) {
      const auto card = audio_card_index(sound_devices / persistent->directory / persistent->card);
      if (!card) {
        retry(-ENODEV);
        return false;
      }
      resolved = std::format("plughw:CARD={},DEV={}", *card, persistent->device);
    }
    snd_pcm_t *pcm = nullptr;
    if (const auto error = open_capture_pcm(&pcm, persistent ? resolved : device_, input_rate_); error < 0) {
      retry(error);
      return false;
    }

    pcm_.reset(pcm);
    if (const auto error = snd_pcm_set_params(pcm, SND_PCM_FORMAT_FLOAT, SND_PCM_ACCESS_RW_INTERLEAVED, channels, sample_rate_, 1, buffer_time_us_); error < 0) {
      retry(error);
      return false;
    }

    // A short Opus packet can be smaller than a period on the ALSA device.
    snd_pcm_sw_params_t *params = nullptr;
    snd_pcm_sw_params_alloca(&params);
    int error = snd_pcm_sw_params_current(pcm, params);
    if (error >= 0) {
      error = snd_pcm_sw_params_set_avail_min(pcm, params, 1);
    }
    if (error >= 0) {
      error = snd_pcm_sw_params(pcm, params);
    }
    if (error < 0) {
      retry(error);
      return false;
    }
    if (const auto error = snd_pcm_start(pcm); error < 0) {
      retry(error);
      return false;
    }

    last_read_ = clock_t::now();
    const std::scoped_lock lock(activity_mutex);
    current_ = activity_;
    return true;
  }

  void alsa_capture_t::retry(int error) {
    pcm_.reset();
    receiving_ = false;
    activity_->last_frame.store(0);
    retry_at_ = clock_t::now() + retry_delay_;
    retry_delay_ = std::min(retry_delay_ * 2, 2000ms);
    if (!reported_loss_) {
      BOOST_LOG(warning) << "Console ALSA capture ["sv << device_ << "]: "sv << snd_strerror(error) << "; filling with silence"sv;
      reported_loss_ = true;
    }
  }

  std::size_t alsa_capture_t::read(std::span<float> samples) {
    std::ranges::fill(samples, 0.0f);
    if (device_.empty() || samples.size() < channels || (!pcm_ && (clock_t::now() < retry_at_ || !open()))) {
      return 0;
    }

    constexpr auto no_data_timeout = 750ms;
    constexpr int reads_per_packet = 4;
    const auto requested_frames = samples.size() / channels;
    std::size_t received_frames = 0;
    for (int attempt = 0; attempt < reads_per_packet && received_frames < requested_frames; ++attempt) {
      const auto frames = snd_pcm_readi(pcm_.get(), samples.data() + received_frames * channels, requested_frames - received_frames);
      if (frames > 0) {
        received_frames += static_cast<std::size_t>(frames);
        last_read_ = clock_t::now();
        activity_->last_frame.store(last_read_.time_since_epoch().count());
        if (!receiving_) {
          BOOST_LOG(info) << "Console ALSA capture ["sv << device_ << "] delivering "sv << sample_rate_ << " Hz stereo PCM to the encoder"sv;
          receiving_ = true;
          reported_loss_ = false;
          retry_delay_ = 100ms;
        }
        continue;
      }

      if (frames == -EINTR) {
        continue;
      }
      if (frames == -EAGAIN || frames == 0) {
        if (clock_t::now() - last_read_ >= no_data_timeout) {
          retry(-ETIMEDOUT);
        }
        break;
      }

      if (frames == -EPIPE && clock_t::now() - last_read_ < no_data_timeout) {
        const auto prepared = snd_pcm_prepare(pcm_.get());
        const auto started = prepared < 0 ? prepared : snd_pcm_start(pcm_.get());
        if (started >= 0) {
          BOOST_LOG(debug) << "Console ALSA capture recovered from an overrun"sv;
          break;
        }
        retry(started);
      } else {
        retry(static_cast<int>(frames));
      }
      break;
    }
    // Some ALSA plugins can write to the destination before reporting a short read or error.
    std::ranges::fill(samples.subspan(received_frames * channels), 0.0f);
    return received_frames;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    std::map<int, std::string> persistent_audio_cards(const fs::path &devices) {
      return platf::console::persistent_audio_cards(devices);
    }
  }  // namespace testing
#endif
}  // namespace platf::console
