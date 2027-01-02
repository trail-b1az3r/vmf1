cmake_minimum_required(VERSION 3.16)
project(anle VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# ANLE uses only the range coder header from ANCLE (../ancle/src/rangecoder.h).
set(ANLE_SOURCES src/anle.cpp src/psy.cpp src/file.cpp src/util.cpp src/capi.cpp)
add_library(anle STATIC ${ANLE_SOURCES})
target_include_directories(anle PUBLIC src include)
# Shared library with the C API (include/anle/anle.h), for FFmpeg and other C programs.
add_library(anle_shared SHARED ${ANLE_SOURCES})
target_include_directories(anle_shared PUBLIC src include)
target_compile_definitions(anle_shared PRIVATE ANLE_BUILD_SHARED)
set_target_properties(anle_shared PROPERTIES OUTPUT_NAME anle VERSION ${PROJECT_VERSION} SOVERSION 0
                      CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(NOT MSVC)
  target_compile_options(anle PRIVATE -Wall -Wextra)
  target_compile_options(anle_shared PRIVATE -Wall -Wextra)
endif()

add_executable(anle_cli tools/anle_cli.cpp)
set_target_properties(anle_cli PROPERTIES OUTPUT_NAME anle)
target_link_libraries(anle_cli PRIVATE anle)

add_executable(anle_tests tests/test_anle.cpp)
target_link_libraries(anle_tests PRIVATE anle)

include(GNUInstallDirs)
install(TARGETS anle_cli anle_shared)
install(FILES include/anle/anle.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/anle)
