/**
 * @file src/console/remote_media.h
 * @brief Software decoding for the Console Remote Play media source.
 */
#pragma once

#include "chiaki_host.h"
#include "src/platform/linux/console_v4l2.h"

#include <nlohmann/json.hpp>

namespace console {
  /** @brief A decoded frame, a delayed frame, or a decoder error. */
  struct remote_video_frame_t {
    platf::console::video_frame_t canvas;  ///< Native NV12 or letterboxed BGR0 when a Canvas frame is ready.
    std::int64_t timestamp_us {};  ///< Arrival timestamp of the access unit that produced the decoded frame.
    int source_width {}, source_height {};  ///< Decoded source geometry before Canvas scaling.
    bool failed {};  ///< The decoder rejected the access unit or output format.
    bool decoded {};  ///< The decoder produced a picture, even when rendering was skipped.
  };

  /** @brief Decode one negotiated 8-bit SDR stream into the current Console canvas. */
  class remote_video_decoder_t {
  public:
    explicit remote_video_decoder_t(remote_codec_e codec);
    ~remote_video_decoder_t();

    remote_video_decoder_t(const remote_video_decoder_t &) = delete;
    remote_video_decoder_t &operator=(const remote_video_decoder_t &) = delete;

    /**
     * @brief Consume one Annex B access unit or an out-of-band parameter set packet.
     * @param bytes Complete access unit from the native receiver.
     * @param timestamp_us Arrival time used to identify reordered pictures.
     * @param width Canvas width in pixels.
     * @param height Canvas height in pixels.
     * @param render Whether to produce Canvas pixels in addition to maintaining decoder references.
     * @return A converted frame when the decoder has one, or the current decoder status.
     */
    remote_video_frame_t decode(std::span<const std::uint8_t> bytes, std::int64_t timestamp_us, int width, int height, bool render = true);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;  ///< Codec context and reusable pixel conversion buffers.
  };

  /** @brief Decode unframed Remote Play Opus packets into interleaved float PCM. */
  class remote_audio_decoder_t {
  public:
    remote_audio_decoder_t();
    ~remote_audio_decoder_t();

    remote_audio_decoder_t(const remote_audio_decoder_t &) = delete;
    remote_audio_decoder_t &operator=(const remote_audio_decoder_t &) = delete;

    /**
     * @brief Initialize the decoder from the native audio header.
     * @param rate Output PCM sample rate advertised by the stream.
     * @param channels Source channel count, either mono or stereo.
     * @return Whether the audio header is usable.
     */
    bool configure(unsigned rate, unsigned channels);

    /**
     * @brief Decode one packet without rescheduling the downstream audio clock.
     * @param bytes Encoded Opus packet.
     * @param output Decoded stereo PCM. Mono samples are duplicated into both channels.
     * @return Number of stereo sample frames, or zero on failure.
     */
    std::size_t decode(std::span<const std::uint8_t> bytes, std::vector<float> &output);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;  ///< Opus decoder and its configured channel layout.
  };

  /** @brief Own the decoders and bounded queues for one native Remote Play session. */
  class remote_media_session_t {
  public:
    /** @brief Prepare a media endpoint belonging to the given host and negotiated codec. */
    remote_media_session_t(std::string host_id, remote_codec_e codec);
    ~remote_media_session_t();

    /** @brief Queue a native Annex B packet with its negotiated codec. */
    void push_video(std::span<const std::uint8_t> packet, remote_codec_e codec);
    /** @brief Set the decoded channel layout from Chiaki's latest audio header. */
    void configure_audio(unsigned rate, unsigned channels);
    /** @brief Queue a native Opus access unit. */
    void push_audio(std::span<const std::uint8_t> packet);
    /** @brief Withhold audio and video while the console forbids displaying the stream. */
    void set_restricted(bool restricted);
    /** @brief Return true when the native session needs a fresh recovery point. */
    bool take_idr_request();
    /** @brief Stop decoding and wait for outstanding work before destroying the native session. */
    void stop();

    /** @brief Return the host ID bound to this native session. */
    const std::string &host_id() const;
    /** @brief Apply the downstream requirements for an active route generation. */
    void select(std::uint64_t generation, bool video, bool audio);
    /** @brief Set the Canvas size and return the latest complete frame, including during brief recovery. */
    platf::console::video_frame_t video(std::uint64_t generation, int width, int height);
    /** @brief Report fresh decoded media for this consumer generation. */
    nlohmann::json status(std::uint64_t generation) const;
    /** @brief Drain available stereo PCM for this route, returning its frame count. */
    std::size_t audio(std::uint64_t generation, std::span<float> stereo);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;  ///< Independent generation, decoder thread and buffered media.
  };

  /** @brief Make the new native session available to the current media route. */
  void activate_remote_media(const std::shared_ptr<remote_media_session_t> &session);
  /** @brief Remove a native session from the route before tearing it down. */
  void deactivate_remote_media(const std::shared_ptr<remote_media_session_t> &session);
  /** @brief Publish the host and media tracks selected for the new profile generation. */
  void set_remote_media_route(std::string_view host_id, std::uint64_t generation, bool video, bool audio);
  /** @brief Whether a Moonlight session currently consumes this Console route. */
  bool console_stream_connected();
  /** @brief Run decoders only when the downstream client is connected. */
  void set_remote_media_downstream(bool connected);
  /** @brief Read the current session's converted video for the requested host and route generation. */
  platf::console::video_frame_t read_remote_video(std::string_view host_id, std::uint64_t generation, int width, int height);
  /** @brief Read observed Remote Play input parameters, guarded by host identity and route generation. */
  nlohmann::json remote_media_status(std::string_view host_id, std::uint64_t generation);
  /** @brief Read available stereo PCM for the requested host and route generation. */
  std::size_t read_remote_audio(std::string_view host_id, std::uint64_t generation, std::span<float> stereo);
}  // namespace console
