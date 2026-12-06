# Dynarmic engine wrapper.
#
# This target links against a prebuilt static libdynarmic.a.  Building Dynarmic
# from source here would force every phigros-linux configure to have Boost and
# to relax CMake's minimum-policy check for its vendored externals, so the
# library is built once out of tree instead (see README.md) and referenced by
# path.  Override the location with -DPHX_DYNARMIC_BUILD_DIR=... if you put the
# build somewhere else.

set(PHX_DYNARMIC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../dynarmic"
    CACHE PATH "Dynarmic source checkout (headers)")
set(PHX_DYNARMIC_BUILD_DIR "${PHX_DYNARMIC_ROOT}/build-linux"
    CACHE PATH "Dynarmic build directory (contains src/dynarmic/libdynarmic.a)")

set(PHX_DYNARMIC_INCLUDE_DIR "${PHX_DYNARMIC_ROOT}/src" CACHE PATH "Dynarmic include root (the directory holding dynarmic/)")

add_library(phx_engine_dynarmic STATIC dynarmic_engine.cpp)
target_include_directories(phx_engine_dynarmic
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
         ${CMAKE_CURRENT_SOURCE_DIR}/../../include
  PRIVATE ${PHX_DYNARMIC_INCLUDE_DIR})
target_compile_features(phx_engine_dynarmic PUBLIC cxx_std_20)
find_package(Threads REQUIRED)
target_link_libraries(phx_engine_dynarmic PUBLIC Threads::Threads)

# Dynarmic's static library and the externals it was built with.  The list is
# explicit (rather than one glob) so a missing piece names itself.
set(PHX_DYNARMIC_LIBRARIES
  "${PHX_DYNARMIC_BUILD_DIR}/src/dynarmic/libdynarmic.a"
  "${PHX_DYNARMIC_BUILD_DIR}/externals/fmt/libfmt.a"
  "${PHX_DYNARMIC_BUILD_DIR}/externals/mcl/src/libmcl.a"
  "${PHX_DYNARMIC_BUILD_DIR}/externals/zydis/libZydis.a"
  "${PHX_DYNARMIC_BUILD_DIR}/externals/zydis/zycore/libZycore.a")

foreach(lib IN LISTS PHX_DYNARMIC_LIBRARIES)
  if(NOT EXISTS "${lib}")
    message(FATAL_ERROR
      "Dynarmic static library not found: ${lib}\n"
      "Build it first (see engine/dynarmic/README.md), or configure with "
      "-DPHX_DYNARMIC_BUILD_DIR=<path to a dynarmic build directory>.")
  endif()
endforeach()

target_link_libraries(phx_engine_dynarmic PUBLIC ${PHX_DYNARMIC_LIBRARIES} dl)

# The wrapper calls the host address-space helpers (vmm::GuestRead/GuestWrite/
# Check/...) that live in phx_core.  A static library does not need them at
# build time, and phx_core already links us, so nothing is added here: the
# final executable resolves both sides of the cycle.
target_include_directories(phx_engine_dynarmic PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../host/src)

# ---------------------------------------------------------------------------
# Self test: hand-assembled arm64 code run through the wrapper.
#
# It needs the guest address space implementation, so it compiles
# host/src/memory.cpp directly instead of pulling in phx_core (whose other
# translation units belong to other workstreams).

option(PHX_ENGINE_DYNARMIC_SELFTEST "Build the Dynarmic engine self test" ON)

if(PHX_ENGINE_DYNARMIC_SELFTEST)
  add_executable(phx_engine_dynarmic_selftest
    tests/selftest.cpp
    dynarmic_engine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../host/src/memory.cpp)
  target_include_directories(phx_engine_dynarmic_selftest PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../host/src
    ${PHX_DYNARMIC_INCLUDE_DIR})
  target_compile_features(phx_engine_dynarmic_selftest PRIVATE cxx_std_20)
  target_link_libraries(phx_engine_dynarmic_selftest PRIVATE ${PHX_DYNARMIC_LIBRARIES} Threads::Threads dl m)
endif()
