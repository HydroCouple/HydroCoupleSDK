# The component libraries the Python tests run, and the C++ program one of
# those runs is compared with. Built against the installed wheel alone.
cmake_minimum_required(VERSION 3.21)
project(hydrocouplesdk_test_components LANGUAGES CXX)

find_package(HydroCoupleSDK 2.0 CONFIG REQUIRED)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(EXAMPLE "${CMAKE_CURRENT_SOURCE_DIR}/../../../examples/serial_coupling/main.cpp")

add_executable(serial_coupling "${EXAMPLE}")
add_library(catchment MODULE example.cpp)
target_compile_definitions(catchment PRIVATE COMPONENT=CatchmentComponent INFO_ID="example.catchment")
add_library(channel MODULE example.cpp)
target_compile_definitions(channel PRIVATE COMPONENT=ChannelComponent INFO_ID="example.channel")
add_library(stage MODULE stage.cpp)
add_library(field MODULE field.cpp)

foreach(target serial_coupling catchment channel stage field)
    target_link_libraries(${target} PRIVATE HydroCoupleSDK::HydroCoupleSDK)
endforeach()
# The same folder whatever the generator, with the libraries in folders of
# their own as downloaded components are.
foreach(target catchment channel stage field)
    set_target_properties(${target} PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/plugins/${target}>")
endforeach()
set_target_properties(serial_coupling PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}>")
