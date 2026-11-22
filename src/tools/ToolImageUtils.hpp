#pragma once

#include "pike/support/ImageUtils.hpp"
#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::tools::detail {

using pike::Base64Decode;
using pike::Base64Encode;
using pike::DetectSupportedImageMimeType;
using pike::FormatImageReadNote;
using pike::ImageDimensions;
using pike::ParseImageDimensions;

// Writes `data` to a unique temporary file under /tmp (`<prefix>-XXXXXX<ext>`).
[[nodiscard]] pike::Result<std::string> WriteTempOutputFile(
    std::string_view prefix, std::string_view extension, std::string_view data);

}  // namespace pike::tools::detail
