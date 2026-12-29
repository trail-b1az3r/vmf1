cmake_minimum_required(VERSION 3.16)
project(anle VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# ANLE uses only the range coder header from ANCLE (../ancle/src/rangecoder.h).
add_library(anle STATIC src/anle.cpp src/psy.cpp src/file.cpp src/util.cpp)
target_include_directories(anle PUBLIC src)
if(NOT MSVC)
  target_compile_options(anle PRIVATE -Wall -Wextra)
endif()

add_executable(anle_cli tools/anle_cli.cpp)
set_target_properties(anle_cli PROPERTIES OUTPUT_NAME anle)
target_link_libraries(anle_cli PRIVATE anle)

add_executable(anle_tests tests/test_anle.cpp)
target_link_libraries(anle_tests PRIVATE anle)

install(TARGETS anle_cli)
