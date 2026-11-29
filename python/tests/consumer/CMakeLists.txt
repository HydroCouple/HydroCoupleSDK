# A component-shaped consumer of the installed wheel: finds the SDK through
# its CMake package alone and links both libraries.
cmake_minimum_required(VERSION 3.21)
project(hydrocouplesdk_consumer LANGUAGES CXX)

find_package(HydroCoupleSDK 2.0 CONFIG REQUIRED)

add_executable(consumer main.cpp)
target_compile_features(consumer PRIVATE cxx_std_20)
target_link_libraries(consumer PRIVATE
    HydroCoupleSDK::HydroCoupleSDK
    HydroCoupleSDK::HydroCoupleTools)
