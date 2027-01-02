// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

/*!
 * \file   pathtext.h
 * \author Caleb Buahin <caleb.buahin@gmail.com>
 * \brief  File names as the UTF-8 text of documents and run manifests.
 *
 * On Windows, \c path::string() and the path constructor from a narrow string
 * use the system's code page, which JSON refuses and SQLite misreads.
 */

#ifndef HYDROCOUPLESDK_IO_PATHTEXT_H
#define HYDROCOUPLESDK_IO_PATHTEXT_H

#include <filesystem>
#include <string>

namespace HydroCouple::SDK::IO
{

//! \return \p path as UTF-8.
inline std::string utf8Of(const std::filesystem::path &path)
{
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

//! \return The path that the UTF-8 \p text names.
inline std::filesystem::path pathOfUtf8(const std::string &text)
{
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

} // namespace HydroCouple::SDK::IO

#endif // HYDROCOUPLESDK_IO_PATHTEXT_H
