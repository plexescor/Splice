#pragma once

#include <string>

#include "media/encoder.hpp"

namespace splice::app {

int run_stage12_verify(const std::string& input_path,
                       const std::string& hw_out,
                       const std::string& sw_out,
                       int num_frames,
                       splice::media::ExportVideoCodec codec);

} // namespace splice::app
