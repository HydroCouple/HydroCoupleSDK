// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "hydrocouplesdk/spatial/raster.h"

using HydroCouple::SDK::Spatial::Raster;

namespace {

// A 3 x 2 grid in Esri's text format, written where a reviewer can read it.
std::string writeGrid() {
    const std::filesystem::path folder = std::filesystem::path(TEST_ARTIFACTS_DIR) / "raster";
    std::filesystem::create_directories(folder);
    const std::filesystem::path file = folder / "three_by_two.asc";
    std::ofstream out(file);
    out << "ncols 3\nnrows 2\nxllcorner 100\nyllcorner 200\ncellsize 10\nNODATA_value -9999\n"
        << "1 2 3\n4 -9999 6\n";
    return file.string();
}

} // namespace

// The first open() must register GDAL's formats itself: a plug-in cannot,
// because GDAL's symbols are not exported from the SDK library. Nothing in
// this test program calls GDALAllRegister().
TEST(Raster, OpensWithoutTheProgramRegisteringFormats) {
    Raster raster;
    std::string error;
    ASSERT_TRUE(raster.open(writeGrid(), error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(raster.xSize(), 3);
    EXPECT_EQ(raster.ySize(), 2);
    EXPECT_EQ(raster.driverName(), "AAIGrid");

    std::vector<double> transform;
    ASSERT_TRUE(raster.getGeoTransform(transform));
    ASSERT_EQ(transform.size(), 6u);
    EXPECT_DOUBLE_EQ(transform[0], 100.0);  // west edge
    EXPECT_DOUBLE_EQ(transform[1], 10.0);   // cell width
    EXPECT_DOUBLE_EQ(transform[3], 220.0);  // north edge
    EXPECT_DOUBLE_EQ(transform[5], -10.0);  // rows run south

    auto band = raster.firstBand();
    std::vector<double> values;
    ASSERT_TRUE(band.readBlock(0, 0, 3, 2, values));
    ASSERT_EQ(values.size(), 6u);
    EXPECT_DOUBLE_EQ(values[0], 1.0);
    EXPECT_DOUBLE_EQ(values[2], 3.0);
    EXPECT_DOUBLE_EQ(values[3], 4.0);
    double nodata = 0.0;
    ASSERT_TRUE(band.getNoDataValue(nodata));
    EXPECT_DOUBLE_EQ(values[4], nodata);
}

TEST(Raster, ReportsAFileThatIsNotThere) {
    Raster raster;
    std::string error;
    EXPECT_FALSE(raster.open(std::string(TEST_ARTIFACTS_DIR) + "/raster/absent.asc", error));
    EXPECT_NE(error.find("absent.asc"), std::string::npos);
    EXPECT_FALSE(raster.isOpen());
}
