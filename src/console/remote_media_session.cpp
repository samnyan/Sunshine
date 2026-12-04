/**
 * @file src/console/remote_media_session.cpp
 * @brief Bound queued Remote Play media and publish it to the selected downstream route.
 */
#include "remote_media.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace console {
  namespace {
    using namespace std::chrono_literals;
    using clock_t = std::chrono::steady_clock;  ///< Monotonic clock for packet age and IDR request pacing.
    constexpr std::size_t max_video_packets = 5;  ///< Maximum queued video access units.
    constexpr std::size_t max_video_bytes = 2 * 1024 * 1024;  ///< Maximum accepted video access unit size.
    constexpr std::size_t max_header_bytes = 65536;  ///< Maximum size of a cached codec parameter NAL.
    constexpr std::size_t max_audio_packets = 8;  ///< Maximum queued Opus packets.
    constexpr std::size_t max_audio_bytes = 8192;  ///< Maximum accepted Opus access unit size.
    constexpr std::size_t max_pcm_samples = 2 * 48000 / 10;  ///< Keep at most 100 ms of decoded stereo PCM.
    constexpr auto frame_timeout = 1s;  ///< Request another keyframe after a full second without a new Canvas frame.
    constexpr auto recovery_display_timeout = 3s;  ///< Hold the last good picture through short decoder recoveries.
    constexpr auto render_interval = 33ms;  ///< Resume rendering at this interval even if a backlog remains.

    /** @brief Find the next Annex B start code, including an optional leading zero. */
    std::size_t start_code(std::span<const std::uint8_t> packet, std::size_t pos) {
      for (; pos + 2 < packet.size(); ++pos) {
        if (packet[pos] == 0 && packet[pos + 1] == 0 && (packet[pos + 2] == 1 || (packet[pos + 2] == 0 && pos + 3 < packet.size() && packet[pos + 3] == 1))) {
          return pos;
        }
      }
      return packet.size();
    }

    /** @brief Recovery information in one codec-specific access unit. */
    struct nal_info_t {
      bool keyframe {};  ///< The packet contains a random access point.
      std::array<std::span<const std::uint8_t>, 3> headers;  ///< Parameter set NALs, including their Annex B start codes.
    };

    /** @brief Identify pictures and headers without invoking the decoder on the native network thread. */
    nal_info_t inspect_nals(std::span<const std::uint8_t> packet, remote_codec_e codec) {
      nal_info_t info {};
      auto pos = start_code(packet, 0);
      while (pos < packet.size()) {
        const auto payload = pos + (packet[pos + 2] == 0 ? 4 : 3);
        const auto end = start_code(packet, payload);
        if (payload < end) {
          const bool avc = codec == remote_codec_e::h264;
          const int type = avc ? packet[payload] & 31 : (packet[payload] >> 1) & 63;
          const int header = avc && (type == 7 || type == 8) ? type - 7 : !avc && type >= 32 && type <= 34 ? type - 32 :
                                                                                                             -1;
          info.keyframe |= avc ? type == 5 : type >= 16 && type <= 21;
          if (header >= 0 && end - pos <= max_header_bytes) {
            info.headers[header] = packet.subspan(pos, end - pos);
          }
        }
        pos = end;
      }
      return info;
    }

    /** @brief Present the newest native session through an independent live media selection. */
    struct media_route_t {
      std::mutex mutex;  ///< Keep session replacement and route updates ordered.
      std::shared_ptr<remote_media_session_t> session;  ///< Current native AV session.
      std::string host_id;  ///< Selected host in the live profile.
      std::uint64_t generation {};  ///< Live profile generation.
      bool video {}, audio {}, downstream {};  ///< Selected tracks and connected downstream demand.

      /** @brief Send current track demand to the session, if it belongs to the selected host. */
      void refresh() {
        if (session) {
          const bool enabled = downstream && host_id == session->host_id();
          session->select(generation, enabled && video, enabled && audio);
        }
      }
    };

    /** @brief Access the singleton media route for the Console instance. */
    media_route_t &media_route() {
      // The native session destructor can unregister after other static objects have shut down.
      static auto *const route = new media_route_t;
      return *route;
    }

    /** @brief Keep the matching session alive for a read outside the route lock. */
    std::shared_ptr<remote_media_session_t> source_for(std::string_view host, std::uint64_t generation) {
      auto &route = media_route();
      const std::scoped_lock lock {route.mutex};
      return route.session && route.downstream && route.generation == generation && route.host_id == host && route.session->host_id() == host ? route.session : nullptr;
    }
  }  // namespace

  /** @brief Run software decoding outside the callback and capture threads. */
  struct remote_media_session_t::impl_t {
    /** @brief A video access unit tagged with the consumer state at enqueue time. */
    struct video_packet_t {
      std::vector<std::uint8_t> bytes;  ///< Full packet passed by Chiaki's native media callback.
      std::vector<std::uint8_t> headers;  ///< Cached parameter sets after a discontinuity.
      remote_codec_e codec {};  ///< Actual codec after native negotiation.
      std::uint64_t revision {};  ///< Pending work is accepted only for this video revision.
      std::int64_t timestamp_us {};  ///< Packet arrival in steady clock microseconds.
      int width {}, height {};  ///< Requested Canvas dimensions.
    };

    /** @brief A compressed audio packet and the format effective when it arrived. */
    struct audio_packet_t {
      std::vector<std::uint8_t> bytes;  ///< Native Opus packet.
      std::uint64_t revision {};  ///< Pending work is accepted only for this audio revision.
      unsigned rate {}, channels {};  ///< Source header required to configure a fresh decoder.
    };

    const std::string host;  ///< Host ID associated with this session for its full lifetime.
    remote_codec_e codec;  ///< Current negotiated codec, held by the queue mutex.
    std::mutex mutex;  ///< Protects queue ownership and publish state.
    std::condition_variable_any changed;  ///< Wakes the decoding thread on new input or shutdown.
    std::deque<video_packet_t> video_packets;  ///< Pending Annex B access units.
    std::deque<audio_packet_t> audio_packets;  ///< Pending Opus access units.
    std::array<std::vector<std::uint8_t>, 3> parameters;  ///< Last native SPS/PPS or VPS/SPS/PPS NALs.
    platf::console::video_frame_t canvas;  ///< Last complete picture for the current Canvas.
    clock_t::time_point fps_start {};  ///< First decoded frame in the current observation window.
    unsigned fps_frames {};  ///< Decoded frame intervals since the start of the window.
    clock_t::time_point bitrate_start {};  ///< Start of the current received video bitrate sample.
    std::uint64_t video_bytes {};  ///< Compressed payload bytes observed in this sample.
    unsigned bitrate_kbps {};  ///< Received video bitrate for the latest complete sample.
    double measured_fps {};  ///< Most recent complete observation, cleared on discontinuities.
    int source_width {}, source_height {};  ///< Geometry of the last decoded picture before scaling.
    remote_codec_e source_codec {};  ///< Codec that produced the published picture.
    clock_t::time_point audio_received {};  ///< Last decoded audio packet for the selected audio route.
    clock_t::time_point frame_received {};  ///< Arrival time of the last complete picture.
    clock_t::time_point frame_published {};  ///< Publication time used when skipping render work during catch-up.
    clock_t::time_point recovery_deadline {};  ///< Time to start recovery if the decoder stops publishing frames.
    clock_t::time_point last_idr {};  ///< Limits recovery requests during persistent loss.
    std::deque<float> pcm;  ///< Decoded PCM ready for the downstream Opus encoder.
    std::uint64_t generation {}, video_revision {}, audio_revision {};  ///< Invalidate queued work after changes.
    int width {}, height {};  ///< Last requested Canvas dimensions.
    unsigned rate {}, channels {};  ///< Latest native audio header.
    bool video {}, audio {}, waiting_keyframe {true}, idr_pending {}, restricted {}, stopped {};  ///< Current demand and recovery state.
    std::jthread worker;  ///< Decoder thread, joined before destroying the queues.

    impl_t(std::string host, remote_codec_e codec):
        host {std::move(host)},
        codec {codec},
        worker {[this](std::stop_token stop) {
          run(stop);
        }} {}

    /** @brief Discard pending decoder work, holding the picture while waiting for a new keyframe. */
    void recover_video() {
      ++video_revision;
      video_packets.clear();
      fps_start = {};
      fps_frames = 0;
      measured_fps = 0;
      waiting_keyframe = true;
      idr_pending = video && width > 0 && !restricted;
    }

    /** @brief Reset decoder and picture state when the Canvas or video route has changed. */
    void reset_video() {
      recover_video();
      canvas = {};
      bitrate_start = {};
      video_bytes = 0;
      bitrate_kbps = 0;
    }

    /** @brief Discard compressed and decoded audio from the previous route or header. */
    void reset_audio() {
      ++audio_revision;
      audio_packets.clear();
      pcm.clear();
      audio_received = {};
    }

    /** @brief Decode at most one audio and video job per iteration, publishing only current output. */
    void run(std::stop_token stop) {
      std::unique_ptr<remote_video_decoder_t> video_decoder;
      remote_audio_decoder_t audio_decoder;
      std::uint64_t running_video = 0, running_audio = 0;
      std::vector<float> samples;
      std::unique_lock lock {mutex};
      while (changed.wait(lock, stop, [&] {
        return !video_packets.empty() || !audio_packets.empty();
      })) {
        if (stop.stop_requested()) {
          break;
        }
        std::optional<video_packet_t> picture;
        std::optional<audio_packet_t> sound;
        bool render = true;
        if (!video_packets.empty()) {
          picture.emplace(std::move(video_packets.front()));
          video_packets.pop_front();
          render = video_packets.empty() || !canvas || clock_t::now() - frame_published >= render_interval;
        }
        if (!audio_packets.empty()) {
          sound.emplace(std::move(audio_packets.front()));
          audio_packets.pop_front();
        }
        lock.unlock();

        remote_video_frame_t frame;
        try {
          if (sound) {
            if (running_audio != sound->revision) {
              audio_decoder.configure(sound->rate, sound->channels);
              running_audio = sound->revision;
            }
            audio_decoder.decode(sound->bytes, samples);
          }
          if (picture) {
            if (running_video != picture->revision) {
              video_decoder = std::make_unique<remote_video_decoder_t>(picture->codec);
              if (!picture->headers.empty()) {
                video_decoder->decode(picture->headers, picture->timestamp_us, picture->width, picture->height, false);
              }
              running_video = picture->revision;
            }
            frame = video_decoder->decode(picture->bytes, picture->timestamp_us, picture->width, picture->height, render);
          }
        } catch (const std::bad_alloc &) {
          frame.failed = true;
          samples.clear();
        }

        lock.lock();
        if (sound && sound->revision == audio_revision) {
          if (!samples.empty()) {
            audio_received = clock_t::now();
          }
          pcm.insert(pcm.end(), samples.begin(), samples.end());
          if (pcm.size() > max_pcm_samples) {
            pcm.erase(pcm.begin(), pcm.end() - max_pcm_samples);
          }
        }
        if (picture && picture->revision == video_revision) {
          if (frame.failed) {
            recover_video();
            continue;
          }
          const auto now = clock_t::now();
          if (frame.decoded) {
            if (fps_start == clock_t::time_point {}) {
              fps_start = now;
            } else {
              ++fps_frames;
              const auto elapsed = now - fps_start;
              if (elapsed >= 1s) {
                measured_fps = fps_frames / std::chrono::duration<double>(elapsed).count();
                fps_start = now;
                fps_frames = 0;
              }
            }
          }
          if (frame.canvas) {
            source_width = frame.source_width;
            source_height = frame.source_height;
            source_codec = picture->codec;
            canvas = std::move(frame.canvas);
            frame_received = clock_t::time_point {std::chrono::microseconds {frame.timestamp_us}};
            frame_published = now;
            recovery_deadline = frame_published + frame_timeout;
          }
        }
      }
    }
  };

  remote_media_session_t::remote_media_session_t(std::string host, remote_codec_e codec):
      impl_ {std::make_unique<impl_t>(std::move(host), codec)} {}

  remote_media_session_t::~remote_media_session_t() {
    stop();
  }

  void remote_media_session_t::push_video(std::span<const std::uint8_t> packet, remote_codec_e codec) {
    if (packet.empty() || packet.size() > max_video_bytes) {
      return;
    }
    const auto now = clock_t::now();
    const auto info = inspect_nals(packet, codec);
    const std::scoped_lock lock {impl_->mutex};
    if (impl_->stopped) {
      return;
    }
    if (impl_->codec != codec) {
      impl_->codec = codec;
      impl_->parameters = {};
      impl_->recover_video();
    }
    for (std::size_t index = 0; index < info.headers.size(); ++index) {
      const auto header = info.headers[index];
      if (!header.empty()) {
        impl_->parameters[index].assign(header.begin(), header.end());
      }
    }
    if (!impl_->video || !impl_->width || impl_->restricted) {
      return;
    }
    if (impl_->video_packets.size() == max_video_packets) {
      impl_->recover_video();
    }
    if (impl_->bitrate_start == clock_t::time_point {}) {
      impl_->bitrate_start = now;
    } else {
      impl_->video_bytes += packet.size();
      const auto elapsed = now - impl_->bitrate_start;
      if (elapsed >= 1s) {
        impl_->bitrate_kbps = static_cast<unsigned>(impl_->video_bytes * 8 / std::chrono::duration<double, std::milli>(elapsed).count());
        impl_->bitrate_start = now;
        impl_->video_bytes = 0;
      }
    }
    if (impl_->waiting_keyframe && !info.keyframe) {
      return;
    }
    impl_t::video_packet_t queued;
    queued.bytes.assign(packet.begin(), packet.end());
    queued.codec = codec;
    queued.timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    queued.revision = impl_->video_revision;
    queued.width = impl_->width;
    queued.height = impl_->height;
    if (impl_->waiting_keyframe) {
      for (const auto &header : impl_->parameters) {
        queued.headers.insert(queued.headers.end(), header.begin(), header.end());
      }
    }
    impl_->video_packets.push_back(std::move(queued));
    if (impl_->waiting_keyframe) {
      impl_->waiting_keyframe = false;
      impl_->idr_pending = false;
      impl_->recovery_deadline = now + frame_timeout;
    }
    impl_->changed.notify_one();
  }

  void remote_media_session_t::configure_audio(unsigned rate, unsigned channels) {
    const std::scoped_lock lock {impl_->mutex};
    if (!impl_->stopped && (impl_->rate != rate || impl_->channels != channels)) {
      impl_->rate = rate;
      impl_->channels = channels;
      impl_->reset_audio();
    }
  }

  void remote_media_session_t::push_audio(std::span<const std::uint8_t> packet) {
    if (packet.empty() || packet.size() > max_audio_bytes) {
      return;
    }
    const std::scoped_lock lock {impl_->mutex};
    if (impl_->stopped || !impl_->audio || !impl_->channels || impl_->restricted) {
      return;
    }
    if (impl_->audio_packets.size() == max_audio_packets) {
      impl_->reset_audio();
    }
    impl_->audio_packets.push_back({{packet.begin(), packet.end()}, impl_->audio_revision, impl_->rate, impl_->channels});
    impl_->changed.notify_one();
  }

  void remote_media_session_t::set_restricted(bool restricted) {
    const std::scoped_lock lock {impl_->mutex};
    if (!impl_->stopped && impl_->restricted != restricted) {
      impl_->restricted = restricted;
      impl_->reset_video();
      impl_->reset_audio();
    }
  }

  bool remote_media_session_t::take_idr_request() {
    const std::scoped_lock lock {impl_->mutex};
    const auto now = clock_t::now();
    if (!impl_->waiting_keyframe && now >= impl_->recovery_deadline) {
      impl_->recover_video();
    }
    if (impl_->idr_pending && now - impl_->last_idr >= 1s) {
      impl_->last_idr = now;
      return true;
    }
    return false;
  }

  void remote_media_session_t::stop() {
    {
      const std::scoped_lock lock {impl_->mutex};
      if (impl_->stopped) {
        return;
      }
      impl_->stopped = true;
      impl_->video = impl_->audio = false;
      impl_->reset_video();
      impl_->reset_audio();
    }
    impl_->worker.request_stop();
    impl_->worker.join();
  }

  const std::string &remote_media_session_t::host_id() const {
    return impl_->host;
  }

  void remote_media_session_t::select(std::uint64_t generation, bool video, bool audio) {
    const std::scoped_lock lock {impl_->mutex};
    if (impl_->stopped) {
      return;
    }
    const auto route_changed = impl_->generation != generation;
    impl_->generation = generation;
    if (route_changed || impl_->video != video) {
      impl_->video = video;
      impl_->width = impl_->height = 0;
      impl_->reset_video();
    }
    if (route_changed || impl_->audio != audio) {
      impl_->audio = audio;
      impl_->reset_audio();
    }
  }

  platf::console::video_frame_t remote_media_session_t::video(std::uint64_t generation, int width, int height) {
    const std::scoped_lock lock {impl_->mutex};
    if (!impl_->video || impl_->generation != generation || !platf::console::valid_canvas_size(width, height)) {
      return {};
    }
    if (impl_->width != width || impl_->height != height) {
      impl_->width = width;
      impl_->height = height;
      impl_->reset_video();
    }
    if (impl_->canvas && clock_t::now() - impl_->frame_received > recovery_display_timeout) {
      impl_->canvas = {};
    }
    return impl_->canvas;
  }

  nlohmann::json remote_media_session_t::status(std::uint64_t generation) const {
    const std::scoped_lock lock {impl_->mutex};
    auto result = nlohmann::json::object();
    if (impl_->generation != generation) {
      return result;
    }
    const auto now = clock_t::now();
    if (impl_->canvas && now - impl_->frame_received <= frame_timeout) {
      result = {{"width", impl_->source_width}, {"height", impl_->source_height}, {"format", "YUV420P"}, {"codec", impl_->source_codec == remote_codec_e::h264 ? "H.264" : "HEVC"}};
    }
    if (!result.empty() && impl_->bitrate_kbps) {
      result["bitrate_kbps"] = impl_->bitrate_kbps;
    }
    if (!result.empty() && impl_->measured_fps > 0) {
      result["fps"] = impl_->measured_fps;
    }
    if (impl_->audio && now - impl_->audio_received <= 1s && impl_->audio_received != clock_t::time_point {}) {
      result["sample_rate"] = impl_->rate;
      result["channels"] = impl_->channels;
    }
    return result;
  }

  nlohmann::json remote_media_status(std::string_view host_id, std::uint64_t generation) {
    const auto session = source_for(host_id, generation);
    return session ? session->status(generation) : nlohmann::json::object();
  }

  std::size_t remote_media_session_t::audio(std::uint64_t generation, std::span<float> stereo) {
    const std::scoped_lock lock {impl_->mutex};
    if (!impl_->audio || impl_->generation != generation) {
      return 0;
    }
    const auto frames = std::min(stereo.size(), impl_->pcm.size()) / 2;
    std::copy_n(impl_->pcm.begin(), 2 * frames, stereo.begin());
    impl_->pcm.erase(impl_->pcm.begin(), impl_->pcm.begin() + 2 * frames);
    return frames;
  }

  void activate_remote_media(const std::shared_ptr<remote_media_session_t> &session) {
    auto &route = media_route();
    const std::scoped_lock lock {route.mutex};
    if (route.session && route.session != session) {
      route.session->select(0, false, false);
    }
    route.session = session;
    route.refresh();
  }

  void deactivate_remote_media(const std::shared_ptr<remote_media_session_t> &session) {
    auto &route = media_route();
    {
      const std::scoped_lock lock {route.mutex};
      if (route.session == session) {
        route.session.reset();
      }
    }
    session->stop();
  }

  void set_remote_media_route(std::string_view host_id, std::uint64_t generation, bool video, bool audio) {
    auto &route = media_route();
    const std::scoped_lock lock {route.mutex};
    route.host_id = host_id;
    route.generation = generation;
    route.video = video;
    route.audio = audio;
    route.refresh();
  }

  bool console_stream_connected() {
    auto &route = media_route();
    const std::scoped_lock lock {route.mutex};
    return route.downstream;
  }

  void set_remote_media_downstream(bool connected) {
    auto &route = media_route();
    const std::scoped_lock lock {route.mutex};
    route.downstream = connected;
    route.refresh();
  }

  platf::console::video_frame_t read_remote_video(std::string_view host_id, std::uint64_t generation, int width, int height) {
    const auto session = source_for(host_id, generation);
    return session ? session->video(generation, width, height) : platf::console::video_frame_t {};
  }

  std::size_t read_remote_audio(std::string_view host_id, std::uint64_t generation, std::span<float> stereo) {
    const auto session = source_for(host_id, generation);
    return session ? session->audio(generation, stereo) : 0;
  }
}  // namespace console
