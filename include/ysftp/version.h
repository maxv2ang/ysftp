#pragma once

#include <string>

#include "absl/strings/string_view.h"

namespace ysftp {

inline constexpr absl::string_view kVersion = "0.1.0";

std::string BuildVersionBanner();

}  // namespace ysftp
