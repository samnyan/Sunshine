/**
 * @file src/platform/linux/console_alsa.h
 * @brief Nonblocking ALSA stereo capture for Console streams.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct _snd_pcm;

namespace platf::console {
  /**
   * @brief Check that a PCM selection is a named endpoint, hardware selector, or persistent card alias.
   *
   * @param name Configured ALSA input, or an empty string for silence.
   * @return True if the selection can be passed to ALSA as a capture endpoint.
   */
  bool valid_audio_input(std::string_view name);

  /**
   * @brief List ALSA capture devices and named PCMs that allow input without opening capture streams.
   *
   * @return Pairs of PCM identifiers and descriptions, preferring persistent aliases for hardware cards.
   */
  std::vector<std::pair<std::string, std::string>> list_audio_inputs();

#ifdef SUNSHINE_TESTS
  namespace testing {
    /**
     * @brief Inspect the selected persistent aliases in a controlled ALSA device tree.
     * @param devices ALSA device directory.
     * @return Stable selector prefixes keyed by current card number.
     */
    std::map<int, std::string> persistent_audio_cards(const std::filesystem::path &devices);
  }  // namespace testing
#endif

  /**
   * @brief Read interleaved stereo on the audio producer thread after ALSA conversion.
   */
  class alsa_capture_t {
  public:
    static constexpr unsigned int channels = 2;  ///< Stereo channels exposed to the audio encoder.

    /**
     * @brief Select the capture PCM and its output sample rate.
     *
     * @param device ALSA PCM name, or an empty name for silence.
     * @param sample_rate Required output sample rate in hertz.
     * @param input_rate Preferred ALSA capture PCM rate, before conversion to encoder rate.
     * @param generation Active profile revision used to identify live measurements.
     * @param packet_period Audio packet duration used to size the ALSA buffer.
     */
    alsa_capture_t(std::string device, unsigned int sample_rate, std::chrono::milliseconds packet_period, unsigned int input_rate = 0, std::uint64_t generation = 0);

    /**
     * @brief Read immediately available frames and write silence into any unfilled samples.
     *
     * @param samples Interleaved stereo output buffer.
     * @return Number of PCM frames actually read, excluding silence padding.
     */
    std::size_t read(std::span<float> samples);

    /** @brief Report the active capture PCM only after receiving audio for the requested route. */
    static nlohmann::json status(std::uint64_t generation);

  private:
    /** @brief Close an ALSA capture handle when its owner releases it. */
    struct pcm_closer_t {
      /**
       * @brief Close the given ALSA capture handle.
       *
       * @param pcm PCM handle to release.
       */
      void operator()(_snd_pcm *pcm) const;
    };

    /** @brief Monotonic clock used for retry and no-data deadlines. */
    using clock_t = std::chrono::steady_clock;

    /**
     * @brief Open and start the PCM in nonblocking mode.
     *
     * @return True if the PCM opened with the requested output format.
     */
    bool open();

    /**
     * @brief Close a failed PCM and delay the next attempt.
     *
     * @param error ALSA error that caused the transition to silence.
     */
    void retry(int error);

    /** @brief Measured activity owned by one live capture endpoint. */
    struct activity_t {
      std::string device;  ///< User-selected PCM before resolving aliases.
      std::uint64_t generation;  ///< Route which owns the capture.
      unsigned rate;  ///< Configured PCM rate before conversion to the encoder rate.
      std::atomic<clock_t::rep> last_frame {0};  ///< Time of the latest delivered stereo frame.
    };

    static std::weak_ptr<activity_t> current_;  ///< Latest open input; expiry follows the producer's lifetime.
    std::shared_ptr<activity_t> activity_;  ///< Activity for this input, including retry periods.
    unsigned input_rate_;  ///< Optional explicit rate for the capture endpoint.
    std::string device_;  ///< Configured ALSA capture endpoint.
    unsigned int sample_rate_;  ///< ALSA output sample rate requested by the encoder.
    unsigned int buffer_time_us_;  ///< Minimum requested ALSA buffer time in microseconds.
    std::unique_ptr<_snd_pcm, pcm_closer_t> pcm_;  ///< Active PCM, owned by the producer thread.
    clock_t::time_point retry_at_ {};  ///< Earliest time for the next open.
    clock_t::time_point last_read_ {};  ///< Most recent open or successful read.
    std::chrono::milliseconds retry_delay_ {100};  ///< Delay used after the next failed open or read.
    bool receiving_ {};  ///< Whether PCM data has arrived since opening the endpoint.
    bool reported_loss_ {};  ///< Whether the current outage has already been logged.
  };
}  // namespace platf::console
