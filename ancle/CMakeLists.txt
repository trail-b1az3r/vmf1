cmake_minimum_required(VERSION 3.16)
project(ancle VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ANCLE_BUILD_TESTS "Build ANCLE tests" ON)
option(ANCLE_VULKAN "Vulkan GPU back end (needs only the Vulkan headers to build; libvulkan is loaded at run time)" ON)
find_package(Threads REQUIRED)

set(ANCLE_SOURCES
  src/common.cpp src/mdct.cpp src/tokenmodel.cpp src/cpukernels.cpp src/paralleldecode.cpp src/gpu/vulkansynth.cpp src/encoder.cpp src/decoder.cpp
  src/wav.cpp src/anclfile.cpp src/api.cpp)

# Static library for tools/plugins, shared library for the Python bindings and other languages.
add_library(ancle_static STATIC ${ANCLE_SOURCES})
target_include_directories(ancle_static PUBLIC include PRIVATE src)
set_target_properties(ancle_static PROPERTIES OUTPUT_NAME ancle)

add_library(ancle_shared SHARED ${ANCLE_SOURCES})
target_include_directories(ancle_shared PUBLIC include PRIVATE src)
target_compile_definitions(ancle_shared PRIVATE ANCLE_BUILD_SHARED)
set_target_properties(ancle_shared PROPERTIES OUTPUT_NAME ancle VERSION ${PROJECT_VERSION} SOVERSION 0)

find_path(ANCLE_VULKAN_INCLUDE vulkan/vulkan.h)
foreach(t ancle_static ancle_shared)
  target_link_libraries(${t} PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
  if(ANCLE_VULKAN AND ANCLE_VULKAN_INCLUDE)
    target_compile_definitions(${t} PRIVATE ANCLE_HAVE_VULKAN)
    target_include_directories(${t} PRIVATE ${ANCLE_VULKAN_INCLUDE})
  endif()
  if(MSVC)
    target_compile_options(${t} PRIVATE /W3)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()
endforeach()

if(ANCLE_VULKAN AND ANCLE_VULKAN_INCLUDE)
  message(STATUS "ANCLE: Vulkan GPU back end enabled")
else()
  message(STATUS "ANCLE: Vulkan GPU back end disabled (no vulkan/vulkan.h found)")
endif()

add_executable(ancle tools/ancle_cli.cpp)
target_include_directories(ancle PRIVATE src)
target_link_libraries(ancle PRIVATE ancle_static)

if(ANCLE_BUILD_TESTS)
  enable_testing()
  add_executable(ancle_tests tests/test_core.cpp)
  target_include_directories(ancle_tests PRIVATE src)
  target_link_libraries(ancle_tests PRIVATE ancle_static)
  add_test(NAME ancle_core COMMAND ancle_tests)
endif()

include(GNUInstallDirs)
install(TARGETS ancle ancle_static ancle_shared)
install(FILES include/ancle/ancle.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/ancle)
install(DIRECTORY models/ DESTINATION ${CMAKE_INSTALL_DATADIR}/ancle/models FILES_MATCHING PATTERN "*.anlm")
if(NOT MSVC)
  # Vulkan structs are written with designated sType only; the rest is zero on purpose.
  set_source_files_properties(src/gpu/vulkansynth.cpp PROPERTIES COMPILE_OPTIONS "-Wno-missing-field-initializers")
endif()
