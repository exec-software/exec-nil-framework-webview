// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <webkit/webkit.h>
#include <memory>

namespace nilwebview {
inline auto software_graphics_settings(bool disable_acceleration) {
    std::unique_ptr<WebKitSettings, decltype(&g_object_unref)> settings(
        disable_acceleration ? webkit_settings_new() : nullptr, g_object_unref);
    if (settings) {
        webkit_settings_set_hardware_acceleration_policy(settings.get(), WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER);
        webkit_settings_set_enable_webgl(settings.get(), FALSE);
    }
    return settings;
}
} // namespace nilwebview
