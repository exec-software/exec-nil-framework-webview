// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace nilwebview {

class DesktopTray {
public:
    virtual ~DesktopTray() = default;
    virtual bool available() const noexcept = 0;
    virtual std::int64_t take_action() noexcept = 0;
    virtual std::string take_activation_token() noexcept = 0;
};

std::shared_ptr<DesktopTray> create_desktop_tray(const std::string &description, std::string &error);
}
