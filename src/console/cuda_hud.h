/**
 * @file src/console/cuda_hud.h
 * @brief Optional source label blended into an NVENC input surface.
 */
#pragma once

#include <memory>

struct AVFrame;

namespace console {
  /** @brief Cache one CUDA module per encoder and render a luma/chroma label in place. */
  class cuda_hud_t {
  public:
    cuda_hud_t();
    ~cuda_hud_t();
    /** @brief Blend the HDMI or PS5 label on a writable CUDA NV12 frame. Return false for unsupported frames. */
    bool render(AVFrame &frame, bool remote);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl;  ///< CUDA context reference and loaded kernel.
  };
}  // namespace console
