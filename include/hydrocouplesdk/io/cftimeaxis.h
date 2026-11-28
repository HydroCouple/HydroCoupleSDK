// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

/*!
 * \file cftimeaxis.h
 * \brief The CF time axis of the SDK's NetCDF and HDF5 UGRID files.
 *
 * Snapshot times are Julian days by SDK convention. CF-1.11 (section 4.4.1)
 * forbids a negative reference year in the standard and julian calendars, so
 * no Julian-day epoch can label them. The files therefore store the Modified
 * Julian Day (MJD = JD - 2400000.5) with units "days since 1858-11-17
 * 00:00:00" and the standard calendar, which CF tools (cftime, xarray)
 * decode to the same UTC instant. The conversion is exact in double
 * precision both ways.
 */

#pragma once

#include <string_view>

namespace HydroCouple::SDK::IO::CFTimeAxis {

//! CF \c units of the time axis: days from the Modified Julian Day epoch.
inline constexpr std::string_view units = "days since 1858-11-17 00:00:00";

//! CF \c calendar of the time axis.
inline constexpr std::string_view calendar = "standard";

//! Julian day of the axis epoch, 1858-11-17 00:00 UTC (MJD 0).
inline constexpr double epochJulianDay = 2400000.5;

/*!
 * \brief The value stored on the time axis for a Julian day.
 *
 * \param[in] julianDay Instant as a Julian day (SDK convention).
 * \return The Modified Julian Day, \p julianDay - 2400000.5.
 */
[[nodiscard]] constexpr double fromJulianDay(double julianDay) noexcept
{
    return julianDay - epochJulianDay;
}

/*!
 * \brief The Julian day of a value read from a file's time axis.
 *
 * A file whose time \c units begin with "days since 1858-11-17" stores
 * Modified Julian Days, which get the epoch added back. Any other units are
 * returned as stored: files written before the MJD axis was adopted carry
 * Julian days under "days since -4713-01-01".
 *
 * \param[in] stored    Value read from the time axis.
 * \param[in] fileUnits The time variable's \c units attribute.
 * \return The instant as a Julian day.
 */
[[nodiscard]] constexpr double toJulianDay(double stored, std::string_view fileUnits) noexcept
{
    return fileUnits.substr(0, 21) == "days since 1858-11-17" ? stored + epochJulianDay : stored;
}

} // namespace HydroCouple::SDK::IO::CFTimeAxis
