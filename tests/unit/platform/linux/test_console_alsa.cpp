/**
 * @file tests/unit/platform/linux/test_console_alsa.cpp
 * @brief Exercise ALSA input enumeration and PCM-to-Opus capture without hardware.
 */

#ifdef SUNSHINE_ENABLE_CONSOLE
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <array>
  #include <chrono>
  #include <cmath>
  #include <cstdint>
  #include <cstdlib>
  #include <filesystem>
  #include <fstream>
  #include <numbers>
  #include <optional>
  #include <string>
  #include <thread>
  #include <utility>

  // lib includes
  #include <lizardbyte/common/env.h>
  #include <opus/opus_multistream.h>

  // local includes
  #include "src/audio.h"
  #include "src/config.h"
  #include "src/platform/linux/console_alsa.h"
  #include "src/platform/linux/console_media.h"
  #include "src/utility.h"

namespace {
  using namespace std::chrono_literals;

  /** @brief Set up a real ALSA PCM that reads a raw file through the plug converter. */
  class ConsoleAlsaTest: public ::testing::Test {
  protected:
    /** @brief Save ambient state and install a private ALSA configuration for the test. */
    void SetUp() override {
      capture_ = std::exchange(config::video.capture, "console");
      client_audio_ = std::exchange(config::audio.stream, true);
      media_ = platf::console::media_selection();
      platf::console::set_media_selection({}, {});
      if (const auto *previous = std::getenv("ALSA_CONFIG_PATH")) {
        alsa_config_ = previous;
      }

      auto directory = (std::filesystem::temp_directory_path() / "sunshine-alsa-XXXXXX").string();
      ASSERT_NE(mkdtemp(directory.data()), nullptr);
      directory_ = std::move(directory);
      pcm_file_ = directory_ / "capture.pcm";
      mono_file_ = directory_ / "mono.pcm";
      const auto path = directory_ / "alsa.conf";
      std::ofstream file(path);
      file << "pcm.console_test_null { type null }\n"
           << "pcm.console_test_file { type file slave.pcm console_test_null file \"/dev/null\" infile \"" << pcm_file_.string() << "\" format raw }\n"
           << "pcm.console_test_input { type plug slave { pcm console_test_file rate 44100 format S16_LE channels 2 } }\n"
           << "pcm.console_test_alias { type plug slave.pcm console_test_input }\n"
           << "pcm.console_test_mono_file { type file slave.pcm console_test_null file \"/dev/null\" infile \"" << mono_file_.string() << "\" format raw }\n"
           << "pcm.console_test_mono { type plug slave { pcm console_test_mono_file rate 44100 format S16_LE channels 1 } }\n"
           << "namehint.pcm {\n"
           << "  audio_input \"console_test_input|Capture source|IOIDInput\"\n"
           << "  named_input \"console_test_alias|Custom input\"\n"
           << "  playback \"console_test_output|Playback sink|IOIDOutput\"\n"
           << "  unsafe \"file:/tmp/unused|File plugin|IOIDInput\"\n"
           << "}\n";
      file.close();
      ASSERT_TRUE(file);
      ASSERT_EQ(lizardbyte::common::set_env("ALSA_CONFIG_PATH", path.string()), 0);
    }

    /** @brief Restore the original selection and environment and clean up test files. */
    void TearDown() override {
      platf::console::set_media_selection(media_->video, media_->audio);
      config::audio.stream = client_audio_;
      config::video.capture = std::move(capture_);
      if (alsa_config_) {
        lizardbyte::common::set_env("ALSA_CONFIG_PATH", *alsa_config_);
      } else {
        lizardbyte::common::unset_env("ALSA_CONFIG_PATH");
      }
      if (!directory_.empty()) {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
      }
    }

    /**
     * @brief Make a 44.1 kHz fixture visible to ALSA in one rename.
     *
     * @param mono Write one channel for the microphone fixture or two for the stereo fixture.
     */
    void make_pcm_available(bool mono = false) const {
      constexpr int sample_rate = 44100;
      const auto pending = directory_ / "pending.pcm";
      std::ofstream file(pending, std::ios::binary);
      for (int frame = 0; frame < 4 * sample_rate; ++frame) {
        const auto phase = 2 * std::numbers::pi * frame / sample_rate;
        const std::array<std::int16_t, 2> samples {
          util::endian::little(static_cast<std::int16_t>(16000 * std::sin(997 * phase))),
          util::endian::little(static_cast<std::int16_t>(9000 * std::sin(461 * phase))),
        };
        const auto channels = mono ? 1 : samples.size();
        file.write(reinterpret_cast<const char *>(samples.data()), channels * sizeof(samples.front()));
      }
      file.close();
      ASSERT_TRUE(file);
      std::filesystem::rename(pending, mono ? mono_file_ : pcm_file_);
    }

    std::filesystem::path directory_;  ///< Private test directory.
    std::filesystem::path pcm_file_;  ///< PCM file referenced by the ALSA fixture.

  private:
    std::filesystem::path mono_file_;  ///< PCM file referenced by the mono ALSA fixture.
    std::optional<std::string> alsa_config_;  ///< Original ALSA configuration override.
    std::string capture_;  ///< Original capture backend.
    bool client_audio_ {};  ///< Original stream audio setting.
    std::shared_ptr<const platf::console::media_selection_t> media_;  ///< Original media selections.
  };

  TEST_F(ConsoleAlsaTest, SelectedPcmRateFeedsTheEncoderAndReportsOnlyTheLiveGeneration) {
    make_pcm_available();
    using platf::console::alsa_capture_t;
    {
      alsa_capture_t input {"console_test_input", 48000, std::chrono::milliseconds(10), 44100, 37};
      std::array<float, 960> samples {};
      ASSERT_GT(input.read(samples), 0U);
      EXPECT_EQ(alsa_capture_t::status(37).at("device"), "console_test_input");
      EXPECT_EQ(alsa_capture_t::status(37).at("sample_rate"), 44100);
      EXPECT_TRUE(alsa_capture_t::status(38).is_null());
    }
    EXPECT_TRUE(alsa_capture_t::status(37).is_null());
  }

  TEST_F(ConsoleAlsaTest, ListsCaptureHintsAndRejectsInlineFilePlugins) {
    using platf::console::valid_audio_input;
    const auto devices = platf::console::list_audio_inputs();
    EXPECT_NE(std::ranges::find(devices, std::pair {std::string {"console_test_input"}, std::string {"Capture source"}}), devices.end());
    EXPECT_NE(std::ranges::find(devices, std::pair {std::string {"console_test_alias"}, std::string {"Custom input"}}), devices.end());
    EXPECT_TRUE(std::ranges::none_of(devices, [](const auto &device) {
      return device.first == "console_test_output" || device.first.starts_with("file:");
    }));
    EXPECT_TRUE(valid_audio_input(""));
    EXPECT_TRUE(valid_audio_input("usb_mic.local"));
    EXPECT_TRUE(valid_audio_input("hw:2,0"));
    EXPECT_TRUE(valid_audio_input("plughw:CARD=USB,DEV=0"));
    EXPECT_FALSE(valid_audio_input("file:out.pcm"));
    EXPECT_FALSE(valid_audio_input("plug:file:out.pcm"));
    EXPECT_FALSE(valid_audio_input("hw:|invalid"));
    EXPECT_FALSE(valid_audio_input("hw:USB\n"));
    EXPECT_FALSE(valid_audio_input(std::string_view {"test\0name", 9}));
  }

  /** @brief Allow persistent ALSA card aliases and validate their PCM device index. */
  TEST(ConsoleAlsa, ValidatesPersistentCardSelectors) {
    using platf::console::valid_audio_input;
    EXPECT_TRUE(valid_audio_input("by-id:usb-Sound_Card-00,DEV=0"));
    EXPECT_TRUE(valid_audio_input("by-path:pci-0000:00:1f.3-usb-0:5:1.0,DEV=11"));
    EXPECT_FALSE(valid_audio_input("by-id:../controlC0,DEV=0"));
    EXPECT_FALSE(valid_audio_input("by-id:..,DEV=0"));
    EXPECT_FALSE(valid_audio_input("by-path:pci-a,DEV="));
    EXPECT_FALSE(valid_audio_input("by-path:pci-a,DEV=-1"));
    EXPECT_FALSE(valid_audio_input("by-path:pci-a,DEV=9999999999999"));
    EXPECT_FALSE(valid_audio_input("by-id:usb-card,DEV=0,DEV=1"));
    EXPECT_FALSE(valid_audio_input("by-id:usb-card"));
  }

  /** @brief Prefer a card's stable identifier and follow it when the kernel renumbers the card. */
  TEST_F(ConsoleAlsaTest, FollowsPersistentAliasesInMountedSoundDirectory) {
    namespace fs = std::filesystem;
    const auto host = directory_ / "host-snd";
    const auto local = directory_ / "snd";
    fs::create_directories(host / "by-id");
    fs::create_directories(host / "by-path");
    fs::create_directory_symlink(host, local);
    std::ofstream(host / "controlC0");
    std::ofstream(host / "controlC1");
    fs::create_symlink("../controlC0", host / "by-id/usb-first");
    fs::create_symlink("../controlC0", host / "by-path/pci-first");
    fs::create_symlink("../controlC1", host / "by-path/pci-second");
    fs::create_symlink("../controlC2", host / "by-id/usb-unplugged");

    using platf::console::testing::persistent_audio_cards;
    const std::map<int, std::string> first {{0, "by-id:usb-first"}, {1, "by-path:pci-second"}};
    EXPECT_EQ(persistent_audio_cards(local), first);

    fs::rename(host / "controlC0", host / "controlC6");
    fs::remove(host / "by-id/usb-first");
    fs::create_symlink("../controlC6", host / "by-id/usb-first");
    const std::map<int, std::string> reconnected {{1, "by-path:pci-second"}, {6, "by-id:usb-first"}};
    EXPECT_EQ(persistent_audio_cards(local), reconnected);
  }

  TEST_F(ConsoleAlsaTest, RecoversAndSwitchesAnActiveSurroundStream) {
    constexpr auto &layout = audio::stream_configs[audio::SURROUND51];
    constexpr int frames_per_packet = 240;
    audio::config_t config {};
    config.channels = layout.channelCount;
    config.packetDuration = 5;

    int error = OPUS_OK;
    util::safe_ptr<OpusMSDecoder, opus_multistream_decoder_destroy> decoder {opus_multistream_decoder_create(
      layout.sampleRate,
      layout.channelCount,
      layout.streams,
      layout.coupledStreams,
      layout.mapping,
      &error
    )};
    ASSERT_EQ(error, OPUS_OK);
    ASSERT_TRUE(decoder);

    auto mail = std::make_shared<safe::mail_raw_t>();
    auto shutdown = mail->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);
    std::jthread capture {audio::capture, mail, config, nullptr};
    auto stop_capture = util::fail_guard([&] {
      shutdown->raise(true);
    });

    /** @brief Decoded levels used to distinguish stereo, duplicated mono and silence. */
    struct packet_levels_t {
      std::array<float, 6> peaks {};  ///< Peak amplitude of each decoded speaker channel.
      float front_difference {};  ///< Largest difference between the two front channels.
    };

    auto receive_levels = [&]() -> std::optional<packet_levels_t> {
      auto packet = packets->pop(250ms);
      if (!packet) {
        return std::nullopt;
      }
      std::array<float, frames_per_packet * 6> pcm {};
      const auto decoded = opus_multistream_decode_float(decoder.get(), packet->second.begin(), static_cast<opus_int32>(packet->second.size()), pcm.data(), frames_per_packet, 0);
      if (decoded != frames_per_packet) {
        return std::nullopt;
      }
      packet_levels_t levels;
      for (std::size_t frame = 0; frame < pcm.size(); frame += levels.peaks.size()) {
        for (std::size_t channel = 0; channel < levels.peaks.size(); ++channel) {
          auto &peak = levels.peaks[channel];
          peak = std::max(peak, std::abs(pcm[frame + channel]));
        }
        levels.front_difference = std::max(levels.front_difference, std::abs(pcm[frame] - pcm[frame + 1]));
      }
      return levels;
    };
    auto wait_for_audio = [&](bool expected_signal, bool expected_mono = false) {
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      do {
        const auto levels = receive_levels();
        if (!levels) {
          return false;
        }
        const auto &peaks = levels->peaks;
        for (auto index = 2u; index < peaks.size(); ++index) {
          EXPECT_LT(peaks[index], 0.005f);
        }
        const auto has_signal = peaks[0] > 0.08f && peaks[1] > 0.05f;
        const auto has_silence = peaks[0] < 0.001f && peaks[1] < 0.001f;
        const auto matched_channels = levels->front_difference < 0.03f;
        if (expected_signal ? has_signal && (matched_channels == expected_mono) : has_silence) {
          return true;
        }
      } while (std::chrono::steady_clock::now() < deadline);
      return false;
    };

    ASSERT_TRUE(wait_for_audio(false));
    platf::console::set_media_selection({}, "console_test_alias");
    for (int packet = 0; packet < 6; ++packet) {
      ASSERT_TRUE(wait_for_audio(false));
    }
    ASSERT_NO_FATAL_FAILURE(make_pcm_available());
    ASSERT_TRUE(wait_for_audio(true));

    // Removing the pathname leaves the open descriptor readable. Reopening it would fail.
    std::filesystem::rename(pcm_file_, directory_ / "detached.pcm");
    platf::console::set_media_selection("/dev/video9", "console_test_alias");
    for (int packet = 0; packet < 12; ++packet) {
      ASSERT_TRUE(wait_for_audio(true));
    }

    platf::console::set_media_selection("/dev/video9", {});
    ASSERT_TRUE(wait_for_audio(false));
    platf::console::set_media_selection("/dev/video9", "console_test_alias");
    ASSERT_TRUE(wait_for_audio(false));
    ASSERT_NO_FATAL_FAILURE(make_pcm_available());
    ASSERT_TRUE(wait_for_audio(true));

    ASSERT_NO_FATAL_FAILURE(make_pcm_available(true));
    platf::console::set_media_selection("/dev/video9", "console_test_mono");
    ASSERT_TRUE(wait_for_audio(true, true));

    const auto stopping = std::chrono::steady_clock::now();
    shutdown->raise(true);
    capture.join();
    stop_capture.disable();
    EXPECT_LT(std::chrono::steady_clock::now() - stopping, 1s);
  }
}  // namespace
#endif
