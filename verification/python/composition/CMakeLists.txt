# The C++ program check.py compares runs from Python with, built against the
# installed wheel.
cmake_minimum_required(VERSION 3.21)
project(composition_host LANGUAGES CXX)
find_package(HydroCoupleSDK 2.0 CONFIG REQUIRED)
add_executable(host host.cpp)
target_compile_features(host PRIVATE cxx_std_20)
target_link_libraries(host PRIVATE HydroCoupleSDK::HydroCoupleSDK)
