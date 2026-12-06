cmake_minimum_required(VERSION 3.20)
project(phigros_linux C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(PHX_ENGINE_DYNARMIC "Build the Dynarmic engine" ON)
option(PHX_ENGINE_DIGITALIS "Build the Digitalis/Berberis engine" ON)
option(PHX_PLATFORM "Build host platform services (Wayland/GLES/ALSA/evdev)" ON)

# Every host/src/*.cpp is part of the host library; main.cpp only belongs to
# the phx-run executable.  New files are picked up automatically so parallel
# workstreams never have to edit this file.
file(GLOB PHX_HOST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/host/src/*.cpp)
list(FILTER PHX_HOST_SOURCES EXCLUDE REGEX "/main\\.cpp$")

add_library(phx_core STATIC ${PHX_HOST_SOURCES})
target_include_directories(phx_core PUBLIC include ${CMAKE_CURRENT_SOURCE_DIR}/host/src)
target_include_directories(phx_core PRIVATE third_party/zlib)
target_link_libraries(phx_core PUBLIC pthread dl m /usr/lib/x86_64-linux-gnu/libz.so.1)

add_executable(phx-run host/src/main.cpp)
target_link_libraries(phx-run PRIVATE phx_core)

if(PHX_ENGINE_DYNARMIC)
  add_subdirectory(engine/dynarmic)
  target_link_libraries(phx_core PUBLIC phx_engine_dynarmic)
  target_compile_definitions(phx_core PRIVATE PHX_HAS_DYNARMIC=1)
endif()

if(PHX_ENGINE_DIGITALIS)
  add_subdirectory(engine/digitalis)
  if(TARGET phx_engine_digitalis)
    target_link_libraries(phx_core PUBLIC phx_engine_digitalis)
    target_compile_definitions(phx_core PRIVATE PHX_HAS_DIGITALIS=1)
  endif()
endif()

if(PHX_PLATFORM)
  add_subdirectory(host/platform)
  target_link_libraries(phx_core PUBLIC phx_platform)
endif()
