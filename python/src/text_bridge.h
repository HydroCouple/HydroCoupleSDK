// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// text_bridge.h -- paths as Python has them, UTF-8 on every system.
#pragma once

#include <filesystem>
#include <string>

namespace HydroCouple::SDK::Python {

inline std::filesystem::path pathOf(const std::string &utf8)
{
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

inline std::string textOf(const std::filesystem::path &path)
{
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

} // namespace HydroCouple::SDK::Python
