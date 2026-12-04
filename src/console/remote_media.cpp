/**
 * @file src/console/remote_media.cpp
 * @brief Decode H.264, HEVC and Opus received by the Console Remote Play session.
 */
#include "remote_media.h"

#include <cstring>
#include <libde265/de265.h>
#include <opus/opus.h>
#include <wels/codec_api.h>

extern "C" {
#include <libswscale/swscale.h>
}

namespace console {
  namespace {
    constexpr int max_video_dimension = 1920;  ///< Largest coded dimension of the requested 1080p profile.
    constexpr int max_video_pixels = 1920 * 1088;  ///< Include macroblock alignment for 1080p.
    constexpr std::size_t max_access_unit = 2 * 1024 * 1024;  ///< Reject oversized compressed video input.
    constexpr int scale_padding = 64;  ///< Guard swscale SIMD reads and writes at plane edges.
    constexpr int max_audio_frames = 5760;  ///< Opus supports up to 120 ms in one 48 kHz packet.

    /** @brief Check that a decoded image fits the requested SDR profile. */
    bool valid_source_size(int width, int height) {
      return width > 0 && width <= max_video_dimension && height > 0 && height <= max_video_dimension && width * height <= max_video_pixels;
    }

    /** @brief Three YUV420P planes and the metadata needed to render them. */
    struct yuv_frame_t {
      int width {}, height {};  ///< Cropped picture dimensions.
      const std::uint8_t *planes[3] {};  ///< Decoder-owned Y, U, and V planes.
      int strides[3] {};  ///< Source byte stride for each plane.
      std::int64_t timestamp_us {};  ///< Decoder-reordered capture timestamp.
      int matrix {SWS_CS_ITU709};  ///< BT.709 by default for Remote Play SDR.
      bool full_range {};  ///< The bitstream flags full-range YUV.
      std::optional<video::colorspace_e> native_colorspace {video::colorspace_e::rec709};  ///< Colorimetry representable by the native Canvas.
    };

    /** @brief Release an OpenH264 decoder after its current picture is consumed. */
    void delete_avc(ISVCDecoder *decoder) {
      decoder->Uninitialize();
      WelsDestroyDecoder(decoder);
    }

    /** @brief Allow only 8-bit 4:2:0 HEVC pictures within the negotiated envelope. */
    int allocate_hevc(de265_decoder_context *context, de265_image_spec *spec, de265_image *image, void *user) {
      if (spec->format != de265_image_format_YUV420P8 || !valid_source_size(spec->width, spec->height)) {
        return 0;
      }
      return de265_get_default_image_allocation_functions()->get_buffer(context, spec, image, user);
    }

    /** @brief Free a picture allocated by the system HEVC decoder. */
    void release_hevc(de265_decoder_context *context, de265_image *image, void *user) {
      de265_get_default_image_allocation_functions()->release_buffer(context, image, user);
    }

    /** @brief Translate SDR HEVC VUI matrix coefficients to swscale's coefficient set. */
    int hevc_matrix(const de265_image *image) {
      switch (de265_get_image_matrix_coefficients(image)) {
        case 5:
        case 6:
          return SWS_CS_ITU601;
        case 7:
          return SWS_CS_SMPTE240M;
        default:
          return SWS_CS_ITU709;
      }
    }

    /** @brief Identify HEVC colorimetry that Sunshine can preserve on a native Canvas. */
    std::optional<video::colorspace_e> hevc_native_colorspace(const de265_image *image) {
      const auto matrix = de265_get_image_matrix_coefficients(image);
      const auto primaries = de265_get_image_colour_primaries(image);
      const auto transfer = de265_get_image_transfer_characteristics(image);
      if ((matrix == AVCOL_SPC_BT709 || matrix == AVCOL_SPC_UNSPECIFIED) &&
          (primaries == AVCOL_PRI_BT709 || primaries == AVCOL_PRI_UNSPECIFIED) &&
          (transfer == AVCOL_TRC_BT709 || transfer == AVCOL_TRC_UNSPECIFIED)) {
        return video::colorspace_e::rec709;
      }
      if (matrix == AVCOL_SPC_SMPTE170M && primaries == AVCOL_PRI_SMPTE170M && transfer == AVCOL_TRC_SMPTE170M) {
        return video::colorspace_e::rec601;
      }
      return {};
    }

    /** @brief Copy YUV420P into an owned NV12 frame while leaving luma and chroma values unchanged. */
    std::shared_ptr<platf::console::nv12_frame_t> copy_nv12(const yuv_frame_t &source) {
      auto result = std::make_shared<platf::console::nv12_frame_t>();
      result->width = source.width;
      result->height = source.height;
      result->stride = source.width;
      result->colorspace = {*source.native_colorspace, source.full_range, 8};
      const auto luma_bytes = static_cast<std::size_t>(source.width) * source.height;
      result->bytes.resize(luma_bytes + luma_bytes / 2 + scale_padding);
      auto *luma = result->bytes.data();
      if (source.strides[0] == source.width) {
        std::memcpy(luma, source.planes[0], luma_bytes);
      } else {
        for (int row = 0; row < source.height; ++row) {
          std::memcpy(luma + static_cast<std::size_t>(row) * source.width, source.planes[0] + static_cast<std::size_t>(row) * source.strides[0], source.width);
        }
      }
      for (int row = 0; row < source.height / 2; ++row) {
        auto *uv = luma + luma_bytes + static_cast<std::size_t>(row) * source.width;
        const auto *u = source.planes[1] + static_cast<std::size_t>(row) * source.strides[1];
        const auto *v = source.planes[2] + static_cast<std::size_t>(row) * source.strides[2];
        for (int col = 0; col < source.width / 2; ++col) {
          uv[2 * col] = u[col];
          uv[2 * col + 1] = v[col];
        }
      }
      return result;
    }
  }  // namespace

  /** @brief Own the session's decoder and scale only decoded pictures that will be published. */
  struct remote_video_decoder_t::impl_t {
    explicit impl_t(remote_codec_e codec) {
      if (codec == remote_codec_e::h264) {
        ISVCDecoder *decoder = nullptr;
        if (WelsCreateDecoder(&decoder) == 0 && decoder) {
          avc.reset(decoder);
          int quiet = WELS_LOG_QUIET;
          decoder->SetOption(DECODER_OPTION_TRACE_LEVEL, &quiet);
          SDecodingParam config {};
          config.uiTargetDqLayer = 255;
          config.eEcActiveIdc = ERROR_CON_DISABLE;
          config.sVideoProperty.size = sizeof(config.sVideoProperty);
          config.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
          if (decoder->Initialize(&config) != 0) {
            avc.reset();
          }
        }
      } else {
        hevc.reset(de265_new_decoder());
        if (hevc) {
          de265_set_image_allocation_functions(hevc.get(), &hevc_allocation, nullptr);
          de265_set_parameter_bool(hevc.get(), DE265_DECODER_PARAM_SUPPRESS_FAULTY_PICTURES, 1);
          de265_start_worker_threads(hevc.get(), 2);
        }
      }
    }

    /** @brief Convert a decoder-owned YUV image to native NV12 or letterboxed BGR0. */
    remote_video_frame_t convert(const yuv_frame_t &source, int width, int height) {
      using namespace platf::console;
      if (!valid_source_size(source.width, source.height)) {
        return {.failed = true};
      }
      for (int plane = 0; plane < 3; ++plane) {
        const int columns = plane == 0 ? source.width : (source.width + 1) / 2;
        if (!source.planes[plane] || source.strides[plane] < columns) {
          return {.failed = true};
        }
      }
      if (source.native_colorspace && source.width == width && source.height == height && width % 2 == 0 && height % 2 == 0) {
        return {.canvas = {.status = video_read_e::frame, .nv12 = copy_nv12(source)}, .timestamp_us = source.timestamp_us, .source_width = source.width, .source_height = source.height, .decoded = true};
      }

      const auto fit = fit_in_canvas(source.width, source.height, width, height);
      scaler.reset(sws_getCachedContext(scaler.release(), source.width, source.height, AV_PIX_FMT_YUV420P, fit.width, fit.height, AV_PIX_FMT_BGR0, SWS_BILINEAR, nullptr, nullptr, nullptr));
      const auto *matrix = sws_getCoefficients(source.matrix);
      if (!scaler || sws_setColorspaceDetails(scaler.get(), matrix, source.full_range, matrix, 1, 0, 1 << 16, 1 << 16) < 0) {
        return {.failed = true};
      }

      const std::uint8_t *input[4] {};
      int stride[4] {};
      for (int plane = 0; plane < 3; ++plane) {
        const int columns = plane == 0 ? source.width : (source.width + 1) / 2;
        const int rows = plane == 0 ? source.height : (source.height + 1) / 2;
        stride[plane] = ((columns + scale_padding - 1) / scale_padding + 1) * scale_padding;
        auto &plane_buffer = padded_planes[plane];
        plane_buffer.resize(static_cast<std::size_t>(stride[plane]) * rows);
        for (int y = 0; y < rows; ++y) {
          std::memcpy(plane_buffer.data() + y * stride[plane], source.planes[plane] + y * source.strides[plane], columns);
        }
        input[plane] = plane_buffer.data();
      }

      const int row_bytes = fit.width * sizeof(bgr0_pixel_t);
      const int output_stride = ((row_bytes + scale_padding - 1) / scale_padding + 1) * scale_padding;
      padded_bgr.resize(static_cast<std::size_t>(output_stride) * fit.height);
      std::uint8_t *output[4] {padded_bgr.data()};
      const int output_strides[4] {output_stride};
      if (sws_scale(scaler.get(), input, stride, 0, source.height, output, output_strides) != fit.height) {
        return {.failed = true};
      }

      auto pixels = std::make_shared<video_pixels_t>(static_cast<std::size_t>(width) * height);
      for (int y = 0; y < fit.height; ++y) {
        std::memcpy(pixels->data() + static_cast<std::size_t>(fit.top + y) * width + fit.left, padded_bgr.data() + y * output_stride, row_bytes);
      }
      return {.canvas = {.status = video_read_e::frame, .pixels = std::move(pixels)}, .timestamp_us = source.timestamp_us, .source_width = source.width, .source_height = source.height, .decoded = true};
    }

    /** @brief Queue an AVC access unit and consume OpenH264's current output picture. */
    remote_video_frame_t decode_avc(std::span<const std::uint8_t> bytes, std::int64_t timestamp_us, int width, int height, bool render) {
      SBufferInfo info {};
      info.uiInBsTimeStamp = static_cast<unsigned long long>(timestamp_us);
      unsigned char *planes[3] {};
      const auto code = avc->DecodeFrameNoDelay(bytes.data(), static_cast<int>(bytes.size()), planes, &info);
      if (code != dsErrorFree && code != dsFramePending) {
        return {.failed = true};
      }
      if (!info.iBufferStatus || !render) {
        return {.decoded = info.iBufferStatus != 0};
      }
      const auto &buffer = info.UsrData.sSystemBuffer;
      return convert({buffer.iWidth, buffer.iHeight, {planes[0], planes[1], planes[2]}, {buffer.iStride[0], buffer.iStride[1], buffer.iStride[1]}, static_cast<std::int64_t>(info.uiOutYuvTimeStamp)}, width, height);
    }

    /** @brief Drain available HEVC pictures, keeping the newest displayable frame. */
    remote_video_frame_t decode_hevc(std::span<const std::uint8_t> bytes, std::int64_t timestamp_us, int width, int height, bool render) {
      if (!de265_isOK(de265_push_data(hevc.get(), bytes.data(), static_cast<int>(bytes.size()), timestamp_us, nullptr))) {
        return {.failed = true};
      }
      de265_push_end_of_frame(hevc.get());
      remote_video_frame_t output;
      for (int step = 0; step < 64; ++step) {
        int more = 0;
        const auto code = de265_decode(hevc.get(), &more);
        while (const auto *image = de265_peek_next_picture(hevc.get())) {
          if (de265_get_chroma_format(image) != de265_chroma_420 || de265_get_bits_per_pixel(image, 0) != 8 ||
              de265_get_bits_per_pixel(image, 1) != 8 || de265_get_bits_per_pixel(image, 2) != 8) {
            de265_release_next_picture(hevc.get());
            return {.failed = true};
          }
          if (!render) {
            de265_release_next_picture(hevc.get());
            output.decoded = true;
            continue;
          }
          yuv_frame_t frame;
          frame.width = de265_get_image_width(image, 0);
          frame.height = de265_get_image_height(image, 0);
          frame.timestamp_us = de265_get_image_PTS(image);
          frame.matrix = hevc_matrix(image);
          frame.full_range = de265_get_image_full_range_flag(image);
          frame.native_colorspace = hevc_native_colorspace(image);
          for (int plane = 0; plane < 3; ++plane) {
            frame.planes[plane] = de265_get_image_plane(image, plane, &frame.strides[plane]);
          }
          output = convert(frame, width, height);
          de265_release_next_picture(hevc.get());
        }
        if (code == DE265_ERROR_WAITING_FOR_INPUT_DATA || (de265_isOK(code) && !more)) {
          return output;
        }
        if (!de265_isOK(code) && code != DE265_ERROR_IMAGE_BUFFER_FULL) {
          return {.failed = true};
        }
      }
      return {.failed = true};
    }

    de265_image_allocation hevc_allocation {allocate_hevc, release_hevc};  ///< Hold allocation hooks for the HEVC context lifetime.
    std::unique_ptr<ISVCDecoder, decltype(&delete_avc)> avc {nullptr, delete_avc};  ///< H.264 decoder for AVC sessions.
    std::unique_ptr<de265_decoder_context, decltype(&de265_free_decoder)> hevc {nullptr, de265_free_decoder};  ///< HEVC decoder for HEVC sessions.
    std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler {nullptr, sws_freeContext};  ///< Reused image scaler.
    std::array<std::vector<std::uint8_t>, 3> padded_planes;  ///< Aligned row strides and tail padding for decoded YUV.
    std::vector<std::uint8_t> padded_bgr;  ///< BGR0 scaling scratch space with SIMD guard columns.
  };

  remote_video_decoder_t::remote_video_decoder_t(remote_codec_e codec):
      impl_(std::make_unique<impl_t>(codec)) {}

  remote_video_decoder_t::~remote_video_decoder_t() = default;

  remote_video_frame_t remote_video_decoder_t::decode(std::span<const std::uint8_t> bytes, std::int64_t timestamp_us, int width, int height, bool render) {
    if (bytes.empty() || bytes.size() > max_access_unit || !platf::console::valid_canvas_size(width, height)) {
      return {.failed = true};
    }
    if (impl_->avc) {
      return impl_->decode_avc(bytes, timestamp_us, width, height, render);
    }
    return impl_->hevc ? impl_->decode_hevc(bytes, timestamp_us, width, height, render) : remote_video_frame_t {.failed = true};
  }

  /** @brief Decode source packets and remember the format needed to produce stereo PCM. */
  struct remote_audio_decoder_t::impl_t {
    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder {nullptr, opus_decoder_destroy};  ///< Active Opus decoder.
    unsigned channels {};  ///< Channel count parsed from the native session header.
  };

  remote_audio_decoder_t::remote_audio_decoder_t():
      impl_(std::make_unique<impl_t>()) {}

  remote_audio_decoder_t::~remote_audio_decoder_t() = default;

  bool remote_audio_decoder_t::configure(unsigned rate, unsigned channels) {
    impl_->decoder.reset();
    // Console clocks Opus at 48 kHz. Standard Opus inputs can be decoded directly
    // to that rate without retaining the sender's input sample rate.
    if ((rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000) || (channels != 1 && channels != 2)) {
      return false;
    }
    int error = OPUS_OK;
    impl_->decoder.reset(opus_decoder_create(48000, static_cast<int>(channels), &error));
    impl_->channels = channels;
    return impl_->decoder && error == OPUS_OK;
  }

  std::size_t remote_audio_decoder_t::decode(std::span<const std::uint8_t> bytes, std::vector<float> &output) {
    output.clear();
    if (!impl_->decoder || bytes.empty() || bytes.size() > 8192) {
      return 0;
    }
    output.resize(2 * max_audio_frames);
    const int count = opus_decode_float(impl_->decoder.get(), bytes.data(), static_cast<opus_int32>(bytes.size()), output.data(), max_audio_frames, 0);
    if (count <= 0) {
      output.clear();
      return 0;
    }
    if (impl_->channels == 1) {
      for (int frame = count - 1; frame >= 0; --frame) {
        output[2 * frame] = output[2 * frame + 1] = output[frame];
      }
    }
    output.resize(2 * count);
    return count;
  }
}  // namespace console
