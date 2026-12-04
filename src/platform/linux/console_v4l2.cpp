/**
 * @file src/platform/linux/console_v4l2.cpp
 * @brief Nonblocking V4L2 streaming and conversion into the Console Canvas.
 */

// standard includes
#include <algorithm>
#include <cerrno>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <system_error>
#include <tuple>

// platform includes
#include <fcntl.h>
#include <linux/videodev2.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

// ffmpeg includes
extern "C" {
#include <libswscale/swscale.h>
}

// libjpeg includes
#include <jpeglib.h>

// local includes
#include "console_v4l2.h"
#include "misc.h"
#include "src/logging.h"

namespace platf::console {
  namespace {
    namespace fs = std::filesystem;

    using namespace std::chrono_literals;
    using v4l2::capture_ioctl;

    constexpr auto capture_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;  ///< Single-plane streaming capture buffer type.
    constexpr auto capture_memory = V4L2_MEMORY_MMAP;  ///< Use driver buffers mapped into Sunshine's address space.
    constexpr auto frame_timeout = 1s;  ///< Time without a valid frame before showing the Dashboard.
    constexpr auto first_frame_timeout = 3s;  ///< Allow time for a newly opened device to acquire a signal.
    constexpr auto input_status_interval = 250ms;  ///< Time between signal status queries on the selected input.
    constexpr auto reopen_interval = 2s;  ///< Wait between device recovery attempts.
    constexpr std::size_t max_frame_bytes = 128 * 1024 * 1024;  ///< Bound on one mapped capture frame.
    constexpr std::size_t max_canvas_bytes = 32 * 1024 * 1024;  ///< Maximum BGR0 Canvas buffer size.
    constexpr std::size_t max_mjpeg_bytes = 16 * 1024 * 1024;  ///< Maximum compressed JPEG payload per frame.
    constexpr std::size_t max_mjpeg_pixels = 16 * 1024 * 1024;  ///< Bound on decompression work and RGB staging memory.
    constexpr int max_canvas_axis = 8192;  ///< Bound on Canvas stride and dimensions.
    constexpr unsigned int queue_size = 4;  ///< Number of capture buffers to request from the driver.
    constexpr unsigned int video4linux_major = 81;  ///< Linux character-device major assigned to video4linux.
    constexpr std::size_t scaler_padding = 64;  ///< Read-ahead and output row padding for libswscale's SIMD conversion.
    constexpr std::string_view host_devices = "/dev/console-host";  ///< Container view of the live host device tree.
    constexpr std::array stable_video_dirs {"v4l/by-id", "v4l/by-path"};  ///< Persistent device aliases in preference order.

    /**
     * @brief Layout of the color planes inside one V4L2 buffer.
     */
    enum class plane_layout_e {
      packed,  ///< One plane containing every component.
      nv12,  ///< Luma followed by interleaved Cb/Cr with the same stride.
      i420,  ///< Luma followed by separate Cb and Cr planes with half the luma stride.
      mjpeg,  ///< One JPEG image to decode before scaling.
    };

    /**
     * @brief Map a V4L2 FourCC to its byte order and plane layout.
     */
    struct pixel_format_t {
      std::uint32_t fourcc;  ///< V4L2 pixel format negotiated with the device.
      AVPixelFormat format;  ///< Pixel format passed to libswscale, after JPEG decoding where applicable.
      int bytes_per_pixel;  ///< Bytes per pixel in the first plane, after JPEG decoding where applicable.
      plane_layout_e planes = plane_layout_e::packed;  ///< Storage layout inside the buffer.
    };

    constexpr std::array pixel_formats {
      pixel_format_t {V4L2_PIX_FMT_NV12, AV_PIX_FMT_NV12, 1, plane_layout_e::nv12},
      pixel_format_t {V4L2_PIX_FMT_YUYV, AV_PIX_FMT_YUYV422, 2},
      pixel_format_t {V4L2_PIX_FMT_UYVY, AV_PIX_FMT_UYVY422, 2},
      pixel_format_t {V4L2_PIX_FMT_YUV420, AV_PIX_FMT_YUV420P, 1, plane_layout_e::i420},
      pixel_format_t {v4l2_fourcc('I', '4', '2', '0'), AV_PIX_FMT_YUV420P, 1, plane_layout_e::i420},
      pixel_format_t {V4L2_PIX_FMT_BGR24, AV_PIX_FMT_BGR24, 3},
      pixel_format_t {V4L2_PIX_FMT_RGB24, AV_PIX_FMT_RGB24, 3},
      pixel_format_t {V4L2_PIX_FMT_XBGR32, AV_PIX_FMT_BGR0, 4},
      pixel_format_t {V4L2_PIX_FMT_ABGR32, AV_PIX_FMT_BGR0, 4},
      pixel_format_t {V4L2_PIX_FMT_XRGB32, AV_PIX_FMT_0RGB, 4},
      pixel_format_t {V4L2_PIX_FMT_ARGB32, AV_PIX_FMT_0RGB, 4},
      pixel_format_t {V4L2_PIX_FMT_RGBX32, AV_PIX_FMT_RGB0, 4},
      pixel_format_t {V4L2_PIX_FMT_RGBA32, AV_PIX_FMT_RGB0, 4},
      pixel_format_t {V4L2_PIX_FMT_BGRX32, AV_PIX_FMT_0BGR, 4},
      pixel_format_t {V4L2_PIX_FMT_BGRA32, AV_PIX_FMT_0BGR, 4},
      pixel_format_t {V4L2_PIX_FMT_BGR32, AV_PIX_FMT_BGR0, 4},
      pixel_format_t {V4L2_PIX_FMT_RGB32, AV_PIX_FMT_0RGB, 4},
      pixel_format_t {V4L2_PIX_FMT_MJPEG, AV_PIX_FMT_RGB24, 3, plane_layout_e::mjpeg},
    };  ///< Supported input formats in automatic negotiation order.

    /**
     * @brief Look up the conversion layout for a Linux capture FourCC.
     *
     * @param fourcc V4L2 pixel format.
     * @return Matching entry, or the end of the format table.
     */
    auto find_pixel_format(std::uint32_t fourcc) {
      return std::ranges::find(pixel_formats, fourcc, &pixel_format_t::fourcc);
    }

    /**
     * @brief An opened Linux video node and its kernel device number.
     */
    struct video_node_t {
      file_t fd;  ///< Open device handle.
      dev_t device_number;  ///< Identity used to skip aliased paths during discovery.
    };

    /**
     * @brief Check the kernel's numbered video-node naming convention.
     * @param name Device basename.
     * @return Whether the name is video followed by one or more digits.
     */
    bool is_numbered_video_node(std::string_view name) {
      return name.starts_with("video") && name.size() > 5 && name.find_first_not_of("0123456789", 5) == name.npos;
    }

    /**
     * @brief Map a standard Linux path to the same name under the optional host mount.
     * @param path Persisted or manually configured device path.
     * @return Matching host path for a numbered node or a stable V4L alias.
     */
    fs::path host_video_fallback(const fs::path &path) {
      const auto name = path.filename().string();
      const auto parent = path.parent_path();
      if (parent == "/dev" && is_numbered_video_node(name)) {
        return fs::path {host_devices} / name;
      }
      if (!name.empty() && name != "." && name != "..") {
        for (const auto *directory : stable_video_dirs) {
          if (parent == fs::path {"/dev"} / directory) {
            return fs::path {host_devices} / directory / name;
          }
        }
      }
      return {};
    }

    /**
     * @brief Interpret an absolute video-node symlink inside the mounted host device tree.
     * @param path Native or mounted device path.
     * @return Device path in the same root as its alias when that alias uses a host-absolute target.
     */
    fs::path mounted_video_target(const fs::path &path) {
      if (!std::string_view {path.native()}.starts_with(host_devices) || path.native().size() <= host_devices.size() || path.native()[host_devices.size()] != '/') {
        return path;
      }
      std::error_code error;
      const auto target = fs::read_symlink(path, error);
      if (!error && target.parent_path() == "/dev" && is_numbered_video_node(target.filename().string())) {
        return host_video_fallback(target);
      }
      return path;
    }

    /**
     * @brief Prefer a portable device path when it resolves to the probed node.
     * @param path Discovered node or alias.
     * @param device_number Major and minor numbers from the open device.
     * @return Native Linux ID, or the host-mounted path when the native name is already in use.
     */
    fs::path video_selection_path(const fs::path &path, dev_t device_number) {
      const auto native = fs::path {"/dev"} / path.lexically_relative(host_devices);
      if (host_video_fallback(native) != path) {
        return path;
      }
      struct stat info {};
      if (stat(native.c_str(), &info) < 0) {
        return errno == ENOENT ? native : path;
      }
      return S_ISCHR(info.st_mode) && info.st_rdev == device_number ? native : path;
    }

    /**
     * @brief Open a video4linux character device, allowing stable device symlinks.
     *
     * @param path Device path to resolve and open.
     * @param access Read-only for queries or read/write for capture configuration.
     * @param allow_host_fallback Resolve a missing standard path under the optional host mount.
     * @param error Optional reason the selected node could not be opened.
     * @return Open video node, or an empty result for other device types or inaccessible paths.
     */
    std::optional<video_node_t> open_video_node(const fs::path &path, int access = O_RDWR, bool allow_host_fallback = true, std::error_code *error = nullptr) {
      const auto failed = [&](int code) {
        if (error) {
          *error = std::error_code(code, std::generic_category());
        }
        return std::nullopt;
      };
      struct stat info {};
      auto target = mounted_video_target(path);
      if (stat(target.c_str(), &info) < 0) {
        if (errno != ENOENT || !allow_host_fallback) {
          return failed(errno);
        }
        target = mounted_video_target(host_video_fallback(path));
        if (target.empty()) {
          return failed(ENOENT);
        }
        if (stat(target.c_str(), &info) < 0) {
          return failed(errno);
        }
      }
      if (!S_ISCHR(info.st_mode) || major(info.st_rdev) != video4linux_major) {
        return failed(ENODEV);
      }
      const auto expected_device = info.st_rdev;
      file_t fd = ::open(target.c_str(), access | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
      if (fd.el < 0 || fstat(fd.el, &info) < 0) {
        return failed(errno);
      }
      if (!S_ISCHR(info.st_mode) || info.st_rdev != expected_device) {
        return failed(ENODEV);
      }
      return video_node_t {std::move(fd), expected_device};
    }

    /**
     * @brief Collect stable aliases before falling back to directly mapped or numbered nodes.
     * @param local Native device root, including any explicitly mapped device.
     * @param host Optional live host device root mounted by the container.
     * @return Candidate paths in deterministic preference order.
     */
    std::vector<fs::path> video_candidates(const fs::path &local, const fs::path &host) {
      std::vector<fs::path> paths;
      auto scan = [&](const fs::path &directory, bool numbered_only) {
        const auto first = paths.size();
        std::error_code error;
        for (fs::directory_iterator it {directory, error}; !error && it != fs::directory_iterator {}; it.increment(error)) {
          if (!numbered_only || is_numbered_video_node(it->path().filename().string())) {
            paths.push_back(it->path());
          }
        }
        std::sort(paths.begin() + first, paths.end());
      };
      for (const auto *directory : stable_video_dirs) {
        scan(local / directory, false);
        scan(host / directory, false);
      }
      paths.push_back(local / "console-video");
      scan(local, true);
      scan(host, true);
      return paths;
    }

    /**
     * @brief Read capabilities and check for single-plane streaming capture support.
     *
     * @param fd File descriptor to query.
     * @return Capabilities for a supported device or an empty result.
     */
    std::optional<v4l2_capability> query_capture(int fd) {
      v4l2_capability caps {};
      if (capture_ioctl(fd, VIDIOC_QUERYCAP, &caps) < 0) {
        return std::nullopt;
      }

      constexpr auto required = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
      const auto device_caps = caps.capabilities & V4L2_CAP_DEVICE_CAPS ? caps.device_caps : caps.capabilities;
      if ((device_caps & required) != required) {
        return std::nullopt;
      }
      return caps;
    }

    /**
     * @brief Expand a retained destination rectangle to cover the newly negotiated frame.
     * @param format Capture format returned by S_FMT. Refreshed if selection changes the format.
     * @param ioctl V4L2 ioctl for the open capture node.
     * @return True when the frame is fully covered or the device has no compose selection API.
     */
    template<class Ioctl>
    bool normalize_capture_compose(v4l2_format &format, Ioctl ioctl) {
      v4l2_selection compose {};
      compose.type = capture_type;
      compose.target = V4L2_SEL_TGT_COMPOSE;
      const auto covers_frame = [&] {
        return compose.r.left == 0 && compose.r.top == 0 && compose.r.width == format.fmt.pix.width && compose.r.height == format.fmt.pix.height;
      };
      if (ioctl(VIDIOC_G_SELECTION, &compose) < 0 || covers_frame()) {
        return true;
      }

      // Some receivers retain the preceding compose rectangle when S_FMT grows the capture buffer.
      compose.flags = 0;
      compose.r = {0, 0, format.fmt.pix.width, format.fmt.pix.height};
      if (ioctl(VIDIOC_S_SELECTION, &compose) < 0) {
        return false;
      }
      return ioctl(VIDIOC_G_FMT, &format) == 0 && covers_frame();
    }

    /**
     * @brief Describe the active bytes and padded stride in a supported raw V4L2 frame.
     */
    struct frame_layout_t {
      pixel_format_t pixel_format;  ///< Layout and scaler pixel format.
      int width;  ///< Source width in pixels.
      int height;  ///< Source height in pixels.
      int stride;  ///< Padded first-plane row width in bytes, or decoded RGB stride for JPEG.
      int chroma_stride {};  ///< Chroma row width in bytes for planar formats.
      std::size_t chroma_offset {};  ///< Offset of the interleaved UV or Cb plane.
      std::size_t third_plane_offset {};  ///< Offset of the separate Cr plane.
      std::size_t minimum_bytes {};  ///< Bytes through the end of the last active scan line (JPEG uses its actual payload).

      /**
       * @brief Validate a format supplied by the device.
       *
       * @param format Negotiated pixel format and dimensions.
       * @return Supported frame layout or an empty result.
       */
      static std::optional<frame_layout_t> from_format(const v4l2_pix_format &format) {
        const auto pixel = find_pixel_format(format.pixelformat);
        const bool valid_size = format.width && format.height && format.width <= max_canvas_axis && format.height <= max_canvas_axis;
        const bool valid_buffer = format.sizeimage && format.sizeimage <= max_frame_bytes;
        if (pixel == pixel_formats.end() || format.field != V4L2_FIELD_NONE || !valid_size || !valid_buffer) {
          return std::nullopt;
        }

        const auto row_bytes = static_cast<std::size_t>(format.width) * pixel->bytes_per_pixel;
        const auto width = static_cast<int>(format.width);
        const auto height = static_cast<int>(format.height);
        if (pixel->planes == plane_layout_e::mjpeg) {
          if (static_cast<std::size_t>(width) * height > max_mjpeg_pixels) {
            return std::nullopt;
          }
          return frame_layout_t {*pixel, width, height, static_cast<int>(row_bytes), 0, 0, 0, 4};
        }

        const auto stride = static_cast<std::size_t>(format.bytesperline);
        const bool planar = pixel->planes != plane_layout_e::packed;
        const bool i420 = pixel->planes == plane_layout_e::i420;
        if (stride < row_bytes || stride > max_frame_bytes / height || (pixel->bytes_per_pixel < 3 && width % 2) || (planar && height % 2) || (i420 && stride % 2)) {
          return std::nullopt;
        }

        frame_layout_t layout {*pixel, width, height, static_cast<int>(stride)};
        if (planar) {
          layout.chroma_stride = static_cast<int>(i420 ? stride / 2 : stride);
          layout.chroma_offset = stride * height;
          if (i420) {
            layout.third_plane_offset = layout.chroma_offset + static_cast<std::size_t>(layout.chroma_stride) * (height / 2);
          }
          const auto last_plane_offset = i420 ? layout.third_plane_offset : layout.chroma_offset;
          const auto last_row_bytes = i420 ? row_bytes / 2 : row_bytes;
          layout.minimum_bytes = last_plane_offset + static_cast<std::size_t>(layout.chroma_stride) * (height / 2 - 1) + last_row_bytes;
        } else {
          layout.minimum_bytes = stride * (height - 1) + row_bytes;
        }
        return layout.minimum_bytes <= format.sizeimage ? std::optional {layout} : std::nullopt;
      }
    };

    /**
     * @brief Decode a complete baseline-style MJPEG frame using the system libjpeg.
     */
    class jpeg_frame_decoder_t {
    public:
      /**
       * @brief Free allocations from libjpeg after success or a libjpeg error.
       */
      ~jpeg_frame_decoder_t() {
        jpeg_destroy_decompress(&decoder_);
      }

      /**
       * @brief Decode one JPEG image with the negotiated dimensions.
       *
       * @param bytes Compressed frame data.
       * @param bytes_used Compressed payload length from the driver.
       * @param layout Negotiated dimensions and RGB stride.
       * @param decoded Reusable RGB24 staging buffer.
       * @return True when the entire frame decoded without errors or warnings.
       */
      bool decode(const std::uint8_t *bytes, std::size_t bytes_used, const frame_layout_t &layout, std::vector<std::uint8_t> &decoded) {
        decoder_.err = jpeg_std_error(&error_.manager);
        decoder_.err->error_exit = fail;
        decoder_.err->emit_message = [](j_common_ptr state, int level) {
          if (level < 0) {
            fail(state);
          }
        };

        // The decoder and error manager live in the caller, across this C library error boundary.
        if (setjmp(error_.recovery)) {
          return false;
        }

        jpeg_create_decompress(&decoder_);
        jpeg_mem_src(&decoder_, bytes, bytes_used);
        if (jpeg_read_header(&decoder_, TRUE) != JPEG_HEADER_OK) {
          return false;
        }
        const bool matches_size = decoder_.image_width == static_cast<JDIMENSION>(layout.width) && decoder_.image_height == static_cast<JDIMENSION>(layout.height);
        const bool supported_components = decoder_.data_precision == 8 && (decoder_.num_components == 1 || decoder_.num_components == 3);
        if (!matches_size || !supported_components || decoder_.arith_code || jpeg_has_multiple_scans(&decoder_)) {
          return false;
        }

        decoder_.out_color_space = JCS_RGB;
        if (!jpeg_start_decompress(&decoder_) || decoder_.output_components != 3) {
          return false;
        }

        decoded.resize(static_cast<std::size_t>(layout.stride) * layout.height + scaler_padding);
        while (decoder_.output_scanline < decoder_.output_height) {
          auto *row = decoded.data() + static_cast<std::size_t>(decoder_.output_scanline) * layout.stride;
          if (jpeg_read_scanlines(&decoder_, &row, 1) != 1) {
            return false;
          }
        }
        return jpeg_finish_decompress(&decoder_);
      }

    private:
      /**
       * @brief Recover the caller's jump buffer from the JPEG error manager.
       *
       * @param state JPEG state reporting the failure.
       */
      static void fail(j_common_ptr state) {
        auto *error = reinterpret_cast<jpeg_error_t *>(state->err);
        std::longjmp(error->recovery, 1);
      }

      /**
       * @brief libjpeg error callbacks and their recovery point.
       */
      struct jpeg_error_t {
        jpeg_error_mgr manager;  ///< Error manager at the start of the structure for libjpeg callbacks.
        std::jmp_buf recovery;  ///< Returns control after a libjpeg error or warning.
      };

      jpeg_decompress_struct decoder_ {};  ///< Decoder state managed by libjpeg.
      jpeg_error_t error_ {};  ///< Error handling for the current frame.
    };

    /**
     * @brief Convert a raw V4L2 buffer directly into a letterboxed BGR0 Canvas.
     */
    class bgr0_converter_t {
    public:
      /**
       * @brief Create a scaler for one negotiated V4L2 format.
       *
       * @param layout Validated input frame layout.
       * @param format Raw V4L2 format, including colorspace and range information.
       * @param width Canvas width.
       * @param height Canvas height.
       */
      bgr0_converter_t(frame_layout_t layout, const v4l2_pix_format &format, int width, int height):
          layout_ {layout},
          width_ {width},
          height_ {height},
          fit_ {fit_in_canvas(layout.width, layout.height, width, height)},
          native_colorspace_ {nv12_colorspace(format, width, height)} {
        scaler_.reset(sws_getContext(layout.width, layout.height, layout.pixel_format.format, fit_.width, fit_.height, AV_PIX_FMT_BGR0, SWS_BILINEAR, nullptr, nullptr, nullptr));
        if (!scaler_) {
          return;
        }

        if (layout.pixel_format.bytes_per_pixel >= 3) {
          // RGB and the decoder's RGB output are full range unless the raw input explicitly says otherwise.
          limited_rgb_ = layout.pixel_format.planes != plane_layout_e::mjpeg && format.quantization == V4L2_QUANTIZATION_LIM_RANGE;
          return;
        }

        const auto colorspace = format.colorspace == V4L2_COLORSPACE_DEFAULT ?
                                  (format.height >= 720 ? V4L2_COLORSPACE_REC709 : V4L2_COLORSPACE_SMPTE170M) :
                                  format.colorspace;
        const auto encoding = format.ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT ? V4L2_MAP_YCBCR_ENC_DEFAULT(colorspace) : format.ycbcr_enc;
        const auto range = format.quantization == V4L2_QUANTIZATION_DEFAULT ? V4L2_MAP_QUANTIZATION_DEFAULT(false, colorspace, encoding) : format.quantization;
        if (encoding == V4L2_YCBCR_ENC_BT2020_CONST_LUM) {
          scaler_.reset();
          return;
        }
        const auto *matrix = sws_getCoefficients(
          encoding == V4L2_YCBCR_ENC_709 || encoding == V4L2_YCBCR_ENC_XV709 ? SWS_CS_ITU709 :
          encoding == V4L2_YCBCR_ENC_BT2020                                  ? SWS_CS_BT2020 :
          encoding == V4L2_YCBCR_ENC_SMPTE240M                               ? SWS_CS_SMPTE240M :
                                                                               SWS_CS_ITU601
        );
        if (sws_setColorspaceDetails(scaler_.get(), matrix, range == V4L2_QUANTIZATION_FULL_RANGE, matrix, 1, 0, 1 << 16, 1 << 16) < 0) {
          scaler_.reset();
        }
      }

      /**
       * @brief Report whether the negotiated scaler is usable.
       *
       * @return True when the scaler and colorspace could be configured.
       */
      explicit operator bool() const {
        return static_cast<bool>(scaler_);
      }

      /**
       * @brief Check the capacity of a mapped capture buffer, independent of its frame payload.
       *
       * @param length Mapped buffer length.
       * @return True if the mapping can contain a valid frame and fits the allocation limit.
       */
      bool fits_mapping(std::size_t length) const {
        return length >= layout_.minimum_bytes && length <= max_frame_bytes;
      }

      /**
       * @brief Check that a buffer contains every byte required by the layout.
       *
       * @param length Mapped buffer length.
       * @param bytes_used Bytes reported filled by the driver.
       * @return True when the entire frame can be read safely.
       */
      bool fits(std::size_t length, std::size_t bytes_used) const {
        return bytes_used >= layout_.minimum_bytes && bytes_used <= length &&
               (layout_.pixel_format.planes != plane_layout_e::mjpeg || bytes_used <= max_mjpeg_bytes);
      }

      /** @brief Check that NV12 can be forwarded without a geometry or color conversion. */
      bool matches_nv12(const video::sunshine_colorspace_t &target) const {
        return native_colorspace_ && native_colorspace_->colorspace == target.colorspace && native_colorspace_->full_range == target.full_range && target.bit_depth == 8;
      }

      /** @brief Copy the active rows into owned NV12 storage before returning the buffer to V4L2. */
      std::shared_ptr<nv12_frame_t> copy_nv12(const std::uint8_t *bytes) const {
        auto result = std::make_shared<nv12_frame_t>();
        result->width = width_;
        result->height = height_;
        result->stride = width_;
        result->colorspace = *native_colorspace_;
        const auto rows = height_ + height_ / 2;
        const auto size = static_cast<std::size_t>(width_) * rows;
        result->bytes.resize(size + scaler_padding);
        if (layout_.stride == width_) {
          std::memcpy(result->bytes.data(), bytes, size);
        } else {
          for (int row = 0; row < rows; ++row) {
            std::memcpy(result->bytes.data() + static_cast<std::size_t>(row) * width_, bytes + static_cast<std::size_t>(row) * layout_.stride, width_);
          }
        }
        return result;
      }

      /**
       * @brief Scale and letterbox a validated capture buffer.
       *
       * @param bytes Mapped buffer base address.
       * @param length Mapped buffer length.
       * @param bytes_used Valid frame payload reported by the driver.
       * @return Complete Canvas pixels on success.
       */
      std::shared_ptr<video_pixels_t> convert(const std::uint8_t *bytes, std::size_t length, std::size_t bytes_used) {
        // libswscale may read a few bytes past the end of the last line.
        if (layout_.pixel_format.planes == plane_layout_e::mjpeg) {
          jpeg_frame_decoder_t decoder;
          if (!decoder.decode(bytes, bytes_used, layout_, padded_input_)) {
            return {};
          }
          bytes = padded_input_.data();
        } else if (length - layout_.minimum_bytes < scaler_padding) {
          padded_input_.assign(bytes, bytes + layout_.minimum_bytes);
          padded_input_.resize(layout_.minimum_bytes + scaler_padding);
          bytes = padded_input_.data();
        }

        constexpr int pixel_bytes = sizeof(bgr0_pixel_t);
        const auto pixel_count = static_cast<std::size_t>(width_) * height_;
        const int row_bytes = fit_.width * pixel_bytes;
        const bool direct = fit_.width == width_ && fit_.height == height_ && row_bytes % scaler_padding == 0;
        auto pixels = std::make_shared<video_pixels_t>(pixel_count + (direct ? scaler_padding / pixel_bytes : 0));
        int stride = row_bytes;
        auto *output = pixels->front().data();
        if (!direct) {
          // SIMD conversion can write a full vector at the end of a row. Copy only the active pixels into the Canvas.
          stride = ((row_bytes + scaler_padding - 1) / scaler_padding + 1) * scaler_padding;
          padded_output_.resize(static_cast<std::size_t>(stride) * fit_.height);
          output = padded_output_.data();
        }

        const auto offset = static_cast<std::size_t>(fit_.top) * width_ + fit_.left;
        const std::uint8_t *src[] {bytes, layout_.chroma_offset ? bytes + layout_.chroma_offset : nullptr, layout_.third_plane_offset ? bytes + layout_.third_plane_offset : nullptr, nullptr};
        const int src_stride[] {layout_.stride, layout_.chroma_stride, layout_.third_plane_offset ? layout_.chroma_stride : 0, 0};
        std::uint8_t *dest[] {output, nullptr, nullptr, nullptr};
        const int dest_stride[] {stride, 0, 0, 0};
        if (sws_scale(scaler_.get(), src, src_stride, 0, layout_.height, dest, dest_stride) != fit_.height) {
          return {};
        }

        if (direct) {
          pixels->resize(pixel_count);
        } else {
          for (int y = 0; y < fit_.height; ++y) {
            std::memcpy(pixels->data() + offset + static_cast<std::size_t>(y) * width_, output + static_cast<std::size_t>(y) * stride, row_bytes);
          }
        }

        if (limited_rgb_) {
          for (int y = 0; y < fit_.height; ++y) {
            auto *row = pixels->data() + offset + static_cast<std::size_t>(y) * width_;
            for (int x = 0; x < fit_.width; ++x) {
              for (int channel = 0; channel < 3; ++channel) {
                row[x][channel] = (std::clamp(static_cast<int>(row[x][channel]) - 16, 0, 219) * 255 + 109) / 219;
              }
            }
          }
        }
        return pixels;
      }

    private:
      /** @brief Accept only explicit SDR colorimetry, progressive NV12 and exact Canvas geometry. */
      static std::optional<video::sunshine_colorspace_t> nv12_colorspace(const v4l2_pix_format &format, int width, int height) {
        if (format.pixelformat != V4L2_PIX_FMT_NV12 || format.field != V4L2_FIELD_NONE || format.width != static_cast<std::uint32_t>(width) || format.height != static_cast<std::uint32_t>(height) || width % 2 || height % 2) {
          return {};
        }
        const auto encoding = format.ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT ? V4L2_MAP_YCBCR_ENC_DEFAULT(format.colorspace) : format.ycbcr_enc;
        const auto transfer = format.xfer_func == V4L2_XFER_FUNC_DEFAULT ? V4L2_MAP_XFER_FUNC_DEFAULT(format.colorspace) : format.xfer_func;
        const auto range = format.quantization == V4L2_QUANTIZATION_DEFAULT ? V4L2_MAP_QUANTIZATION_DEFAULT(false, format.colorspace, encoding) : format.quantization;
        if (transfer != V4L2_XFER_FUNC_709 || (range != V4L2_QUANTIZATION_FULL_RANGE && range != V4L2_QUANTIZATION_LIM_RANGE)) {
          return {};
        }
        const bool full_range = range == V4L2_QUANTIZATION_FULL_RANGE;
        if (format.colorspace == V4L2_COLORSPACE_REC709 && encoding == V4L2_YCBCR_ENC_709) {
          return video::sunshine_colorspace_t {video::colorspace_e::rec709, full_range, 8};
        }
        if (format.colorspace == V4L2_COLORSPACE_SMPTE170M && encoding == V4L2_YCBCR_ENC_601) {
          return video::sunshine_colorspace_t {video::colorspace_e::rec601, full_range, 8};
        }
        return {};
      }

      frame_layout_t layout_;  ///< Input plane offsets and row stride.
      int width_;  ///< Canvas width.
      int height_;  ///< Canvas height.
      canvas_rect_t fit_;  ///< Active image within the letterboxed Canvas.
      std::optional<video::sunshine_colorspace_t> native_colorspace_;  ///< Colorimetry available for an exact-size NV12 input.
      bool limited_rgb_ {};  ///< Expand explicitly limited-range raw RGB into full range.
      std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler_ {nullptr, sws_freeContext};  ///< FFmpeg conversion context.
      std::vector<std::uint8_t> padded_input_;  ///< Reusable staging space for decoded or tightly mapped buffers.
      std::vector<std::uint8_t> padded_output_;  ///< Reusable padded output rows before copying into a tightly packed Canvas.
    };

    /**
     * @brief Own the lifetime of one MMAP capture buffer.
     */
    struct mapped_buffer_t {
      mapped_buffer_t() = default;
      mapped_buffer_t(const mapped_buffer_t &) = delete;
      mapped_buffer_t &operator=(const mapped_buffer_t &) = delete;

      /**
       * @brief Release a buffer mapping if it was created.
       */
      ~mapped_buffer_t() {
        if (address != MAP_FAILED) {
          munmap(address, length);
        }
      }

      void *address = MAP_FAILED;  ///< Start of the kernel buffer mapping.
      std::size_t length = 0;  ///< Number of mapped bytes.
    };

    /**
     * @brief Own an open single-plane V4L2 stream and its queued buffers.
     */
    class v4l2_capture_t final: public video_capture_t {
    public:
      /**
       * @brief Open, configure, and start a capture device.
       *
       * @param path Device node to open.
       * @param width Canvas width.
       * @param height Canvas height.
       * @param framerate Desired frame rate.
       * @param mode Explicit capture options.
       * @param actual Driver-reported settings for the configured mode.
       * @return Empty on success or an explanation of the failure.
       */
      std::string start(const std::string &path, int width, int height, int framerate, const video_mode_t &mode, std::optional<video_mode_t> &actual) {
        std::error_code error;
        auto node = open_video_node(path, O_RDWR, true, &error);
        if (!node) {
          return "Cannot open capture device: " + error.message();
        }
        if (!query_capture(node->fd.el)) {
          return "Device does not support single-plane V4L2 streaming capture";
        }
        fd_ = std::move(node->fd);
        int current_input {-1};
        if (capture_ioctl(fd_.el, VIDIOC_G_INPUT, &current_input) == 0 && current_input >= 0) {
          input_ = current_input;
        }
        if (mode.input && mode.input != input_) {
          auto requested_input = *mode.input;
          if (capture_ioctl(fd_.el, VIDIOC_S_INPUT, &requested_input) < 0 || capture_ioctl(fd_.el, VIDIOC_G_INPUT, &current_input) < 0 || current_input != *mode.input) {
            return "The device did not select the requested input";
          }
          input_ = current_input;
        }
        if (!configure_input_timings()) {
          return "The receiver could not apply the detected input timings";
        }
        v4l2_event_subscription subscription {};
        subscription.type = V4L2_EVENT_SOURCE_CHANGE;
        subscription.id = input_.value_or(0);
        source_events_ = capture_ioctl(fd_.el, VIDIOC_SUBSCRIBE_EVENT, &subscription) == 0;
        actual = configure_format(path, width, height, framerate, mode);
        if (!actual) {
          return mode == video_mode_t {} ? "The device has no usable capture mode" : "The device did not accept the requested format, dimensions or frame rate";
        }

        v4l2_requestbuffers req {};
        req.count = queue_size;
        req.type = capture_type;
        req.memory = capture_memory;
        if (capture_ioctl(fd_.el, VIDIOC_REQBUFS, &req) < 0) {
          return "Cannot allocate capture buffers: " + std::error_code(errno, std::generic_category()).message();
        }
        if (req.count < 2 || req.count > 16) {
          return "The device could not allocate capture buffers";
        }

        buffers_ = std::vector<mapped_buffer_t>(req.count);
        for (std::uint32_t index = 0; index < req.count; ++index) {
          v4l2_buffer buffer {};
          buffer.type = capture_type;
          buffer.memory = capture_memory;
          buffer.index = index;
          if (capture_ioctl(fd_.el, VIDIOC_QUERYBUF, &buffer) < 0 || !converter_->fits_mapping(buffer.length)) {
            return "The device returned an invalid capture buffer";
          }

          auto &mapped = buffers_[index];
          mapped.length = buffer.length;
          mapped.address = mmap(nullptr, mapped.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_.el, buffer.m.offset);
          if (mapped.address == MAP_FAILED || !queue(index)) {
            return "The device could not map or queue a capture buffer";
          }
        }

        auto type = capture_type;
        streaming_ = capture_ioctl(fd_.el, VIDIOC_STREAMON, &type) == 0;
        return streaming_ ? std::string {} : "The device refused to start capture";
      }

      /**
       * @brief Check whether a hardware-signal failure explains a failed stream open.
       * @return True if the driver reports no signal on the selected input.
       */
      bool has_no_signal() {
        return fd_.el >= 0 && signal_is_unavailable();
      }

      /**
       * @brief Stop streaming before unmapping driver buffers and closing the node.
       */
      ~v4l2_capture_t() override {
        if (streaming_) {
          auto type = capture_type;
          capture_ioctl(fd_.el, VIDIOC_STREAMOFF, &type);
        }
      }

      /** @brief Use the native format when its colors and dimensions match the requesting encoder. */
      void prefer_nv12(const video::sunshine_colorspace_t &colorspace) override {
        pass_nv12_ = converter_->matches_nv12(colorspace);
        if (pass_nv12_) {
          BOOST_LOG(debug) << "Console HDMI: passing native NV12 to the encoder";
        }
      }

      /**
       * @brief Drain ready buffers and convert only the newest complete frame.
       *
       * @return Updated Canvas pixels, a temporarily empty read, or a device failure.
       */
      video_frame_t read() override {
        return read_until({});
      }

      /** @brief Wait briefly for frame readiness or a source-change notification, then drain the device. */
      video_frame_t read_until(std::chrono::steady_clock::time_point deadline) override {
        const bool signal_lost = signal_is_unavailable();
        if (input_changed_) {
          return {video_read_e::disconnected, {}};
        }
        if (signal_lost && has_delivered_frame_) {
          return {video_read_e::no_signal, {}};
        }

        pollfd ready {fd_.el, static_cast<short>(source_events_ ? POLLIN | POLLPRI : POLLIN), 0};
        const auto wait = std::max(std::chrono::steady_clock::duration::zero(), deadline - std::chrono::steady_clock::now());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(wait);
        const timespec timeout {seconds.count(), std::chrono::duration_cast<std::chrono::nanoseconds>(wait - seconds).count()};
        const auto status = ppoll(&ready, 1, &timeout, nullptr);
        if (status == 0 || (status < 0 && errno == EINTR)) {
          return {signal_lost ? video_read_e::no_signal : video_read_e::pending, {}};
        }
        if (status > 0 && (ready.revents & POLLPRI)) {
          v4l2_event event {};
          if (capture_ioctl(fd_.el, VIDIOC_DQEVENT, &event) == 0 && event.type == V4L2_EVENT_SOURCE_CHANGE && (event.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION)) {
            return {video_read_e::source_changed, {}};
          }
        }
        if (status < 0 || (ready.revents & (POLLERR | POLLHUP | POLLNVAL))) {
          return {video_read_e::disconnected, {}};
        }

        std::optional<v4l2_buffer> latest;
        unsigned skipped = 0;
        for (std::size_t read = 0; read < buffers_.size(); ++read) {
          v4l2_buffer buffer {};
          buffer.type = capture_type;
          buffer.memory = capture_memory;
          if (capture_ioctl(fd_.el, VIDIOC_DQBUF, &buffer) < 0) {
            if (errno == EAGAIN) {
              break;
            }
            return {video_read_e::disconnected, {}};
          }
          if (buffer.index >= buffers_.size() || (buffer.flags & V4L2_BUF_FLAG_LAST)) {
            return {video_read_e::disconnected, {}};
          }

          // Drain placeholder frames while a newly opened device acquires its first signal.
          if (signal_lost || (buffer.flags & V4L2_BUF_FLAG_ERROR) || !converter_->fits(buffers_[buffer.index].length, buffer.bytesused)) {
            if (!queue(buffer.index)) {
              return {video_read_e::disconnected, {}};
            }
            continue;
          }
          if (latest) {
            if (!queue(latest->index)) {
              return {video_read_e::disconnected, {}};
            }
            ++skipped;
          }
          latest = buffer;
        }

        if (!latest) {
          return {signal_lost ? video_read_e::no_signal : video_read_e::pending, {}};
        }
        const auto &mapped = buffers_[latest->index];
        const auto *bytes = static_cast<const std::uint8_t *>(mapped.address);
        video_frame_t frame;
        auto &sample = frame.dequeue.emplace();
        sample.skipped = skipped;
        const auto stamp = latest->timestamp;
        timespec dequeued {};
        if ((latest->flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC &&
            (stamp.tv_sec || stamp.tv_usec) && clock_gettime(CLOCK_MONOTONIC, &dequeued) == 0) {
          const double age = (static_cast<double>(dequeued.tv_sec) - stamp.tv_sec) * 1000 + dequeued.tv_nsec / 1e6 - stamp.tv_usec / 1e3;
          if (age >= 0) {
            sample.age_ms = age;
          }
        }
        if (pass_nv12_) {
          frame.nv12 = converter_->copy_nv12(bytes);
        } else {
          frame.pixels = converter_->convert(bytes, mapped.length, latest->bytesused);
        }
        if (!queue(latest->index)) {
          return {video_read_e::disconnected, {}};
        }
        if (frame) {
          has_delivered_frame_ = true;
          frame.status = video_read_e::frame;
        }
        return frame;
      }

    private:
      /**
       * @brief Set the detected digital input timings on receivers that require explicit acknowledgement.
       * @return True if timings already match, are unavailable, or have been applied successfully.
       */
      bool configure_input_timings() {
        v4l2_dv_timings detected {};
        if (capture_ioctl(fd_.el, VIDIOC_QUERY_DV_TIMINGS, &detected) < 0 || detected.type != V4L2_DV_BT_656_1120) {
          return true;
        }
        v4l2_dv_timings configured {};
        if (capture_ioctl(fd_.el, VIDIOC_G_DV_TIMINGS, &configured) < 0) {
          return true;
        }
        // The packed BT timing fields through the vertical porches describe the actual wire signal.
        // The following standards, VIC and reserved fields can differ for identical timings.
        const bool same_geometry = std::memcmp(&configured.bt, &detected.bt, offsetof(v4l2_bt_timings, standards)) == 0;
        const bool same_clock = ((configured.bt.flags ^ detected.bt.flags) & V4L2_DV_FL_REDUCED_FPS) == 0;
        if (configured.type == detected.type && same_geometry && same_clock) {
          return true;
        }
        return capture_ioctl(fd_.el, VIDIOC_S_DV_TIMINGS, &detected) == 0;
      }

      /**
       * @brief Periodically check the active input even when the device supplies placeholder frames.
       *
       * @return True when the driver reports loss of signal on the active input.
       */
      bool signal_is_unavailable() {
        const auto now = std::chrono::steady_clock::now();
        if (!supports_input_status_) {
          return false;
        }
        if (now < next_status_check_) {
          return signal_unavailable_;
        }
        next_status_check_ = now + input_status_interval;

        int index {};
        if (capture_ioctl(fd_.el, VIDIOC_G_INPUT, &index) < 0) {
          supports_input_status_ = errno != EINVAL && errno != ENOTTY;
          return supports_input_status_ && signal_unavailable_;
        }
        input_changed_ = input_ && index != *input_;

        v4l2_input input {};
        input.index = static_cast<std::uint32_t>(index);
        if (capture_ioctl(fd_.el, VIDIOC_ENUMINPUT, &input) < 0) {
          supports_input_status_ = errno != EINVAL && errno != ENOTTY;
          return supports_input_status_ && signal_unavailable_;
        }
        signal_unavailable_ = v4l2::reports_signal_loss(input.status);
        return signal_unavailable_;
      }

      /**
       * @brief Apply the requested frame interval and read back the actual rate.
       *
       * @param numerator Desired frames per second numerator.
       * @param denominator Desired frames per second denominator.
       * @param actual Mode that will receive the negotiated frame rate.
       */
      void configure_rate(int numerator, int denominator, video_mode_t &actual) {
        v4l2_streamparm params {};
        params.type = capture_type;
        if (capture_ioctl(fd_.el, VIDIOC_G_PARM, &params) < 0) {
          return;
        }
        if (params.parm.capture.capability & V4L2_CAP_TIMEPERFRAME) {
          auto desired = params;
          desired.parm.capture.timeperframe = {static_cast<std::uint32_t>(denominator), static_cast<std::uint32_t>(numerator)};
          if (capture_ioctl(fd_.el, VIDIOC_S_PARM, &desired) == 0) {
            params = desired;
          }
          if (capture_ioctl(fd_.el, VIDIOC_G_PARM, &desired) == 0) {
            params = desired;
          }
        }
        const auto interval = params.parm.capture.timeperframe;
        if (interval.numerator && interval.denominator) {
          const auto gcd = std::gcd(interval.numerator, interval.denominator);
          if (std::in_range<int>(interval.denominator / gcd) && std::in_range<int>(interval.numerator / gcd)) {
            actual.fps_num = static_cast<int>(interval.denominator / gcd);
            actual.fps_den = static_cast<int>(interval.numerator / gcd);
          }
        }
      }

      /**
       * @brief Configure the driver without silently substituting explicit options.
       *
       * @param path Device path for diagnostics.
       * @param width Requested Canvas width.
       * @param height Requested Canvas height.
       * @param framerate Requested Canvas frame rate.
       * @param mode Explicit constraints, when set.
       * @return Driver mode after format and frame interval negotiation.
       */
      std::optional<video_mode_t> configure_format(const std::string &path, int width, int height, int framerate, const video_mode_t &mode) {
        const int target_width = mode.width ? mode.width : width;
        const int target_height = mode.height ? mode.height : height;
        const int target_num = mode.fps_num ? mode.fps_num : framerate;
        const int target_den = mode.fps_den ? mode.fps_den : 1;
        const auto requested_format = v4l2::format_id(mode.format);
        bool truncated = false;
        const auto advertised = v4l2::formats(fd_.el, truncated);

        auto attempt = [&](std::uint32_t fourcc) -> std::optional<video_mode_t> {
          v4l2_format request {};
          request.type = capture_type;
          request.fmt.pix.width = target_width;
          request.fmt.pix.height = target_height;
          request.fmt.pix.pixelformat = fourcc;
          request.fmt.pix.field = V4L2_FIELD_NONE;
          auto format = request;
          if (capture_ioctl(fd_.el, VIDIOC_TRY_FMT, &format) == 0 && (format.fmt.pix.pixelformat != fourcc || (mode.width && (format.fmt.pix.width != mode.width || format.fmt.pix.height != mode.height)))) {
            return std::nullopt;
          }
          format = request;
          if (capture_ioctl(fd_.el, VIDIOC_S_FMT, &format) < 0 || format.fmt.pix.pixelformat != fourcc) {
            return std::nullopt;
          }
          const bool full_frame = normalize_capture_compose(format, [&](unsigned long command, void *arg) {
            return capture_ioctl(fd_.el, command, arg);
          });
          if (!full_frame || format.fmt.pix.pixelformat != fourcc) {
            return std::nullopt;
          }

          const auto layout = frame_layout_t::from_format(format.fmt.pix);
          if (!layout) {
            return std::nullopt;
          }
          video_mode_t actual {input_, v4l2::format_name(fourcc), layout->width, layout->height};
          configure_rate(target_num, target_den, actual);
          if (!v4l2::matches_mode(mode, actual)) {
            return std::nullopt;
          }
          converter_.emplace(*layout, format.fmt.pix, width, height);
          return *converter_ ? std::optional {std::move(actual)} : std::nullopt;
        };

        std::optional<std::uint32_t> fallback_format;
        std::tuple<bool, bool, int, double> fallback_score;
        std::optional<video_mode_t> actual;
        for (const auto format : preferred_video_formats()) {
          if ((requested_format && format != requested_format) || std::ranges::find(advertised, format, &v4l2::format_t::fourcc) == advertised.end()) {
            continue;
          }
          actual = attempt(format);
          if (!actual) {
            continue;
          }
          const bool smaller = actual->width < target_width || actual->height < target_height;
          const bool slower = !actual->fps_num || static_cast<std::int64_t>(actual->fps_num) * target_den < static_cast<std::int64_t>(target_num) * actual->fps_den;
          if ((!smaller && !slower) || requested_format) {
            fallback_format.reset();
            break;
          }
          const auto rate_distance = actual->fps_den ? std::abs(static_cast<double>(actual->fps_num) / actual->fps_den - static_cast<double>(target_num) / target_den) : std::numeric_limits<double>::infinity();
          const auto score = std::tuple {smaller, slower, std::abs(target_width - actual->width) + std::abs(target_height - actual->height), rate_distance};
          if (!fallback_format || score < fallback_score) {
            fallback_format = format;
            fallback_score = score;
          }
        }
        if (fallback_format) {
          actual = attempt(*fallback_format);
        }
        if (actual) {
          BOOST_LOG(debug) << "Console HDMI: " << path << " negotiated " << actual->width << 'x' << actual->height << ' ' << actual->format << " at " << actual->fps_num << '/' << actual->fps_den << " fps";
        }
        return actual;
      }

      /**
       * @brief Return a finished buffer to the driver.
       *
       * @param index Index of the buffer to queue.
       * @return True if the driver accepted the buffer.
       */
      bool queue(std::uint32_t index) {
        v4l2_buffer buffer {};
        buffer.type = capture_type;
        buffer.memory = capture_memory;
        buffer.index = index;
        return capture_ioctl(fd_.el, VIDIOC_QBUF, &buffer) == 0;
      }

      file_t fd_;  ///< Driver handle closed after the buffer mappings are released.
      std::optional<int> input_;  ///< Selected driver input confirmed before configuring the format.
      std::vector<mapped_buffer_t> buffers_;  ///< The driver's mapped capture buffer pool.
      std::optional<bgr0_converter_t> converter_;  ///< Converter for the negotiated format.
      bool pass_nv12_ {};  ///< Whether frames can be published without a BGR0 conversion.
      std::chrono::steady_clock::time_point next_status_check_ = std::chrono::steady_clock::time_point::min();  ///< Earliest time for the next input status query.
      bool supports_input_status_ = true;  ///< False when the device does not implement input status queries.
      bool signal_unavailable_ {};  ///< Last input status result between hardware queries.
      bool input_changed_ {};  ///< Whether another consumer changed the selected hardware input.
      bool has_delivered_frame_ {};  ///< True once the device locked and supplied a usable frame.
      bool streaming_ {};  ///< Whether STREAMON succeeded and must be undone before close.
      bool source_events_ {};  ///< The driver accepted source-change notifications on this input.
    };
  }  // namespace

  bool supported_video_format(std::uint32_t fourcc) {
    return find_pixel_format(fourcc) != pixel_formats.end();
  }

  std::span<const std::uint32_t> preferred_video_formats() {
    static constexpr auto fourccs = []() {
      std::array<std::uint32_t, pixel_formats.size()> result {};
      std::ranges::transform(pixel_formats, result.begin(), &pixel_format_t::fourcc);
      return result;
    }();
    return fourccs;
  }

  bool valid_canvas_size(int width, int height) {
    constexpr auto max_pixels = max_canvas_bytes / sizeof(bgr0_pixel_t);
    return width > 0 && height > 0 && width <= max_canvas_axis && height <= max_canvas_axis &&
           static_cast<std::size_t>(width) <= max_pixels / static_cast<std::size_t>(height);
  }

  canvas_rect_t fit_in_canvas(int source_width, int source_height, int canvas_width, int canvas_height) {
    const auto fit_width = std::clamp(static_cast<std::int64_t>(canvas_height) * source_width / source_height, std::int64_t {1}, static_cast<std::int64_t>(canvas_width));
    const auto fit_height = std::clamp(static_cast<std::int64_t>(canvas_width) * source_height / source_width, std::int64_t {1}, static_cast<std::int64_t>(canvas_height));
    const auto width = static_cast<int>(fit_width);
    const auto height = static_cast<int>(fit_height);
    return {(canvas_width - width) / 2, (canvas_height - height) / 2, width, height};
  }

  std::shared_ptr<video_pixels_t> nv12_frame_t::bgr0() const {
    const std::scoped_lock lock {mutex_};
    if (bgr0_) {
      return bgr0_;
    }
    if (!valid_canvas_size(width, height) || stride < width || !std::in_range<std::uint32_t>(bytes.size())) {
      return {};
    }
    v4l2_pix_format format {};
    format.width = width;
    format.height = height;
    format.pixelformat = V4L2_PIX_FMT_NV12;
    format.field = V4L2_FIELD_NONE;
    format.bytesperline = stride;
    format.sizeimage = bytes.size();
    format.colorspace = colorspace.colorspace == video::colorspace_e::rec709 ? V4L2_COLORSPACE_REC709 : V4L2_COLORSPACE_SMPTE170M;
    format.quantization = colorspace.full_range ? V4L2_QUANTIZATION_FULL_RANGE : V4L2_QUANTIZATION_LIM_RANGE;
    if (const auto layout = frame_layout_t::from_format(format)) {
      bgr0_converter_t converter {*layout, format, width, height};
      if (converter) {
        bgr0_ = converter.convert(bytes.data(), bytes.size(), layout->minimum_bytes);
      }
    }
    return bgr0_;
  }

  video_open_result_t open_v4l2_capture(const std::string &path, int width, int height, int framerate, const video_mode_t &mode) {
    video_open_result_t result;
    if (!valid_canvas_size(width, height) || framerate <= 0 || !valid_video_mode(mode)) {
      result.error = "Invalid capture mode";
      return result;
    }
    auto capture = std::make_unique<v4l2_capture_t>();
    result.error = capture->start(path, width, height, framerate, mode, result.actual);
    if (result.error.empty()) {
      result.capture = std::move(capture);
    } else if (result.actual || mode == video_mode_t {}) {
      result.no_signal = capture->has_no_signal();
    }
    return result;
  }

  nlohmann::json video_modes(const std::string &path, std::optional<int> input, const std::string &format, int width, int height) {
    const auto node = open_video_node(path.c_str(), O_RDONLY);
    const auto fd = node && query_capture(node->fd.el) ? node->fd.el : -1;
    return v4l2::query_modes(fd, path, input, format, width, height);
  }

  std::vector<std::pair<std::string, std::string>> list_video_inputs() {
    std::vector<std::pair<std::string, std::string>> inputs;
    std::set<dev_t> seen_devices;
    for (const auto &path : video_candidates("/dev", host_devices)) {
      const auto node = open_video_node(path, O_RDONLY, false);
      if (!node || seen_devices.contains(node->device_number)) {
        continue;
      }
      if (const auto caps = query_capture(node->fd.el)) {
        seen_devices.insert(node->device_number);
        const auto *name = reinterpret_cast<const char *>(caps->card);
        const auto *end = std::find(name, name + sizeof(caps->card), '\0');
        inputs.emplace_back(video_selection_path(path, node->device_number).string(), std::string {name, end});
      }
    }
    return inputs;
  }

  video_feed_t::video_feed_t(std::string path, int width, int height, int framerate, open_video_capture_t open_capture, std::optional<video::sunshine_colorspace_t> colorspace):
      path_ {std::move(path)},
      width_ {width},
      height_ {height},
      framerate_ {framerate},
      open_capture_ {std::move(open_capture)},
      colorspace_ {colorspace} {
  }

  video_feed_t::~video_feed_t() {
    if (owner_) {
      v4l2::publish_status(owner_, v4l2::state_e::idle, {}, {}, {});
    }
  }

  void video_feed_t::report(v4l2::state_e state, std::string_view error) {
    if (!owner_) {
      owner_ = v4l2::new_status_owner();
    }
    error_ = error;
    v4l2::publish_status(owner_, state, path_, mode_, actual_mode_, error_, {}, route_generation_);
    reported_state_ = state;
    if (state != v4l2::state_e::opening) {
      previous_picture_ = {};
    }
  }

  video_frame_t video_feed_t::transition_picture(std::chrono::steady_clock::time_point now) {
    if (now >= picture_expires_) {
      previous_picture_ = {};
    }
    return previous_picture_;
  }

  void video_feed_t::set_device(std::string path, video_mode_t mode, std::uint64_t route_generation, bool keep_picture) {
    if (!keep_picture) {
      previous_picture_ = {};
    }
    if (path_ == path && mode_ == mode) {
      if (route_generation_ != route_generation) {
        route_generation_ = route_generation;
        dequeue_window_.reset();
        sample_start_ = last_frame_;
        sample_frames_ = 0;
        if (owner_) {
          v4l2::publish_status(owner_, reported_state_, path_, mode_, actual_mode_, error_, {}, route_generation_);
        }
      }
      return;
    }
    route_generation_ = route_generation;
    previous_picture_ = keep_picture && path_ == path && mode_.input == mode.input ? frame_ : video_frame_t {};
    picture_expires_ = last_frame_ + frame_timeout;
    path_ = std::move(path);
    mode_ = std::move(mode);
    capture_.reset();
    actual_mode_.reset();
    frame_ = {};
    retry_at_ = std::chrono::steady_clock::time_point::min();
    reported_open_failure_ = false;
    if (path_.empty()) {
      if (owner_) {
        report(v4l2::state_e::idle);
      }
    } else {
      report(v4l2::state_e::opening);
    }
  }

  std::shared_ptr<video_pixels_t> video_feed_t::update(std::chrono::steady_clock::time_point now) {
    auto frame = update_frame(now);
    return frame.nv12 ? frame.nv12->bgr0() : frame.pixels;
  }

  bool video_feed_t::aligns_to_source() const {
    if (!capture_ || !frame_ || !actual_mode_ || !actual_mode_->fps_num || !actual_mode_->fps_den) {
      return false;
    }
    // Also match fractional input rates such as 60000/1001 against a 60 Hz Canvas.
    const auto requested = static_cast<std::int64_t>(framerate_) * actual_mode_->fps_den;
    return actual_mode_->fps_num <= requested && requested - actual_mode_->fps_num <= requested / 500;
  }

  video_frame_t video_feed_t::update_frame(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point deadline) {
    if (path_.empty()) {
      return {};
    }
    if (!capture_) {
      if (now < retry_at_) {
        return {};
      }
      auto opened = open_capture_(path_, width_, height_, framerate_, mode_);
      capture_ = std::move(opened.capture);
      actual_mode_ = std::move(opened.actual);
      if (!capture_) {
        report(opened.no_signal ? v4l2::state_e::no_signal : v4l2::state_e::open_failed, opened.error);
        retry_at_ = now + reopen_interval;
        if (!reported_open_failure_) {
          BOOST_LOG(warning) << "Console HDMI: cannot start " << path_ << ": " << opened.error << ", retrying";
          reported_open_failure_ = true;
        }
        return {};
      }
      if (colorspace_) {
        capture_->prefer_nv12(*colorspace_);
      }
      report(v4l2::state_e::opening);
      last_frame_ = now;
    }

    auto result = deadline > now && aligns_to_source() ? capture_->read_until(deadline) : capture_->read();
    if (result.status == video_read_e::source_changed) {
      frame_ = {};
      capture_.reset();
      actual_mode_.reset();
      retry_at_ = now + input_status_interval;
      report(v4l2::state_e::opening);
      return {};
    }
    const bool valid_bgr0 = result.pixels && result.pixels->size() == static_cast<std::size_t>(width_) * height_;
    const bool valid_nv12 = result.nv12 && result.nv12->width == width_ && result.nv12->height == height_;
    if (result.status == video_read_e::frame && (valid_bgr0 || valid_nv12)) {
      if (!frame_) {
        BOOST_LOG(info) << "Console HDMI: receiving video from " << path_;
        report(v4l2::state_e::streaming);
        reported_open_failure_ = false;
        sample_start_ = now;
        sample_frames_ = 0;
        dequeue_window_ = result.dequeue;
      } else {
        ++sample_frames_;
        if (result.dequeue) {
          if (dequeue_window_) {
            dequeue_window_->skipped += result.dequeue->skipped;
            dequeue_window_->age_ms = std::max(dequeue_window_->age_ms, result.dequeue->age_ms);
          } else {
            dequeue_window_ = result.dequeue;
          }
        }
        const std::chrono::duration<double> elapsed = now - sample_start_;
        if (elapsed >= 1s) {
          v4l2::publish_status(owner_, v4l2::state_e::streaming, path_, mode_, actual_mode_, {}, sample_frames_ / elapsed.count(), route_generation_, dequeue_window_);
          sample_start_ = now;
          sample_frames_ = 0;
          dequeue_window_.reset();
        }
      }
      last_frame_ = now;
      frame_ = std::move(result);
    } else if (result.status == video_read_e::disconnected || (result.status == video_read_e::no_signal && frame_) || now - last_frame_ >= (frame_ ? frame_timeout : first_frame_timeout)) {
      if (result.status == video_read_e::disconnected) {
        report(v4l2::state_e::open_failed, "The capture device disconnected or failed to read");
      } else {
        report(v4l2::state_e::no_signal, "The capture input is not delivering usable frames");
      }
      if (frame_ || !reported_open_failure_) {
        BOOST_LOG(warning) << "Console HDMI: video unavailable from " << path_ << ", retrying";
        reported_open_failure_ = true;
      }
      frame_ = {};
      capture_.reset();
      retry_at_ = now + reopen_interval;
    } else if (result.status == video_read_e::no_signal && reported_state_ != v4l2::state_e::no_signal) {
      report(v4l2::state_e::no_signal, "Waiting for the capture input to acquire a signal");
    }

    return frame_;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    fs::path host_video_fallback(const fs::path &path) {
      return platf::console::host_video_fallback(path);
    }

    std::vector<fs::path> video_candidates(const fs::path &local, const fs::path &host) {
      return platf::console::video_candidates(local, host);
    }

    std::shared_ptr<nv12_frame_t> copy_native_nv12(const v4l2_pix_format &format, const std::vector<std::uint8_t> &bytes, std::size_t bytes_used, int output_width, int output_height, const video::sunshine_colorspace_t &colorspace) {
      const auto layout = frame_layout_t::from_format(format);
      if (!layout || !valid_canvas_size(output_width, output_height)) {
        return {};
      }
      bgr0_converter_t converter {*layout, format, output_width, output_height};
      if (!converter || !converter.fits(bytes.size(), bytes_used) || !converter.matches_nv12(colorspace)) {
        return {};
      }
      return converter.copy_nv12(bytes.data());
    }

    bool normalize_capture_compose(v4l2_format &format, const std::function<int(unsigned long, void *)> &ioctl) {
      return platf::console::normalize_capture_compose(format, ioctl);
    }

    bool reports_signal_loss(std::uint32_t status) {
      return v4l2::reports_signal_loss(status);
    }

    std::shared_ptr<video_pixels_t> convert_frame(std::uint32_t fourcc, int width, int height, int stride, const std::vector<std::uint8_t> &bytes, std::size_t bytes_used, int output_width, int output_height) {
      v4l2_pix_format format {};
      format.pixelformat = fourcc;
      format.field = V4L2_FIELD_NONE;
      format.width = width;
      format.height = height;
      format.bytesperline = stride;
      format.sizeimage = bytes.size();
      return convert_frame(format, bytes, bytes_used, output_width, output_height);
    }

    std::shared_ptr<video_pixels_t> convert_frame(const v4l2_pix_format &format, const std::vector<std::uint8_t> &bytes, std::size_t bytes_used, int output_width, int output_height) {
      if (!valid_canvas_size(output_width, output_height)) {
        return {};
      }
      const auto layout = frame_layout_t::from_format(format);
      if (!layout) {
        return {};
      }
      bgr0_converter_t converter {*layout, format, output_width, output_height};
      return converter && converter.fits(bytes.size(), bytes_used) ? converter.convert(bytes.data(), bytes.size(), bytes_used) : nullptr;
    }
  }  // namespace testing
#endif
}  // namespace platf::console
