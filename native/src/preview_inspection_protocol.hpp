// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>

namespace nilwebview::preview_inspection {
inline constexpr char name[] = "nilwebview-preview-inspection-v1";
inline constexpr char directory[] = "preview-inspection";
inline constexpr char library[] = "libnilwebview-preview-inspection.so";
inline constexpr char response_shape[] = "(sssbua(ussu))";
inline constexpr std::size_t max_uri = 4096;
inline constexpr std::size_t max_title = 512;
inline constexpr std::size_t max_rendered = 12000;
inline constexpr std::size_t max_logs = 25;
inline constexpr std::size_t max_line = 320;
inline constexpr std::size_t max_source = 160;
}
