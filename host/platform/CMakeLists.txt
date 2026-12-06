# Host platform services: Wayland window + Mesa EGL/GLES, ALSA audio, evdev input.
#
# NO development packages are required to build this library.  This host has
# only the runtime shared objects (libwayland-client.so.0, libwayland-egl.so.1,
# libEGL.so.1, libGLESv2.so.2, libasound.so.2) and no pkg-config files, so:
#   * the Wayland/EGL/GLES *headers* are vendored under third_party/
#     (third_party/wayland for libwayland-client + the generated xdg-shell
#     protocol code, third_party/khronos for EGL/GLES2/GLES3/KHR);
#   * EGL, GLES and ALSA are opened at runtime with dlopen(soname) + dlsym, so
#     they need no link line at all;
#   * libwayland-client / libwayland-egl are *linked* (the xdg-shell protocol
#     code references wl_* symbols), by absolute path of the versioned soname,
#     found with find_library() and tolerated as OPTIONAL.

# Every *.cpp in this directory (and subdirectories, for tests/) is picked up
# automatically so parallel workstreams never have to edit this file.
file(GLOB_RECURSE PHX_PLATFORM_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
# Test / demo programs are standalone executables (phx_platform_smokes), not
# part of the library.
list(FILTER PHX_PLATFORM_SOURCES EXCLUDE REGEX "/tests/")
list(FILTER PHX_PLATFORM_SOURCES EXCLUDE REGEX "/gl_smoke\\.cpp$")

set(PHX_WAYLAND_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/wayland)
set(PHX_KHRONOS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/khronos)

# Generated xdg-shell client protocol (wayland-scanner 1.24.0, xdg-shell.xml
# from wayland-protocols 1.47).  Plain C, so it is compiled as C.
set(PHX_WAYLAND_PROTO_SOURCES
  ${PHX_WAYLAND_DIR}/xdg-shell-client-protocol.c
  # Authoritative vsync timestamps (refresh period + presentation time).  Bound
  # opportunistically: a compositor without wp_presentation just leaves the
  # measured frame-callback deltas in charge.
  ${PHX_WAYLAND_DIR}/presentation-time-protocol.c
  # Explicit refresh barrier (swap-interval FIFO).  Optional at runtime: only
  # used when the compositor advertises wp_fifo_manager_v1.
  ${PHX_WAYLAND_DIR}/wp-fifo-v1-protocol.c
)

add_library(phx_platform STATIC
  ${PHX_PLATFORM_SOURCES}
  ${PHX_WAYLAND_PROTO_SOURCES}
)
add_library(phx::platform ALIAS phx_platform)

target_include_directories(phx_platform
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE ${PROJECT_SOURCE_DIR}/include
          ${CMAKE_CURRENT_SOURCE_DIR}/../../include
          ${PHX_WAYLAND_DIR} ${PHX_KHRONOS_DIR}
          # The overlay includes <vulkan/vulkan.h> and <stb/stb_truetype.h>, so
          # the include root is third_party itself rather than the two
          # subdirectories.  Both are header-only and vendored, so the build
          # needs no libvulkan-dev and no internet access; vulkan_loader.cpp
          # dlopen()s the loader at runtime instead of linking it.
          ${CMAKE_CURRENT_SOURCE_DIR}/third_party
          # The TAB panel reads and writes the persisted settings, so it needs
          # host/src/config.h.  Listed here rather than reached with a "../src/"
          # include so the dependency is visible where the rest of them are.
          ${PROJECT_SOURCE_DIR}/host/src)

# ---------------------------------------------------------------------------
# Registration dead-code trap (host/src/hostcall.cpp:80-84).
#
# RegisterPlatformHostFns() calls Register{Window,Gl,Audio,Input,Clock}HostFns
# through *weak* references.  A weak reference does not make the linker pull an
# object file out of a static archive, so any archive member that only defines
# such a hook is silently dropped and its hostcalls never register — the build
# still succeeds and the failure only shows up as "unknown hostcall" at
# runtime.  Whole-archiving phx_platform into every consumer keeps those
# members alive.  `--push-state/--pop-state` confines the effect to our own
# archive.  Do not "simplify" this away; see .probe-io/cminit for the repro.
# Consumers must link the CMake *target* (not a raw path to the .a) to inherit
# this interface option.
option(PHX_PLATFORM_WHOLE_ARCHIVE
  "Link phx_platform members unconditionally so weak hostcall registration hooks survive" ON)
if(PHX_PLATFORM_WHOLE_ARCHIVE)
  target_link_options(phx_platform INTERFACE
    "-Wl,--push-state,--whole-archive,$<TARGET_FILE:phx_platform>,--pop-state")
endif()

# ---------------------------------------------------------------------------
# Optional dev-package discovery.  Nothing here is REQUIRED: when a package is
# missing we fall back to the vendored headers and dlopen() at runtime.  The
# PHX_HAVE_* definitions let sources opt into a package-specific code path.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(WAYLAND QUIET wayland-client)
  pkg_check_modules(EGL QUIET egl)
  pkg_check_modules(GLES QUIET glesv2)
  pkg_check_modules(ALSA QUIET alsa)
endif()
foreach(mod WAYLAND EGL GLES ALSA)
  if(${mod}_FOUND)
    target_compile_definitions(phx_platform PRIVATE PHX_HAVE_${mod}=1)
    if(DEFINED ${mod}_INCLUDE_DIRS)
      target_include_directories(phx_platform PRIVATE ${${mod}_INCLUDE_DIRS})
    endif()
  endif()
endforeach()

# libwayland-client / libwayland-egl: real link dependencies (the protocol
# marshalling helpers and the wl_*_interface tables live there).  Only the
# versioned runtime sonames are installed on this host, hence the explicit
# NAMES list.  OPTIONAL: if they are missing the library still builds and the
# window layer reports "no compositor" at runtime.
find_library(PHX_WAYLAND_CLIENT_LIB
  NAMES libwayland-client.so.0 wayland-client
  PATHS /usr/lib/x86_64-linux-gnu /usr/lib64 /usr/lib /usr/local/lib)
find_library(PHX_WAYLAND_EGL_LIB
  NAMES libwayland-egl.so.1 wayland-egl
  PATHS /usr/lib/x86_64-linux-gnu /usr/lib64 /usr/lib /usr/local/lib)
foreach(lib PHX_WAYLAND_CLIENT_LIB PHX_WAYLAND_EGL_LIB)
  if(${lib})
    target_link_libraries(phx_platform PUBLIC ${${lib}})
    message(STATUS "phx_platform: ${lib} = ${${lib}}")
  else()
    message(STATUS "phx_platform: ${lib} not found (window layer will be unavailable)")
  endif()
endforeach()

# dlopen() for EGL/GLES/ALSA; pthread for the window/vsync threads.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(phx_platform PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
target_link_libraries(phx_platform PRIVATE m)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(phx_platform PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# ---------------------------------------------------------------------------
# Smoke / demo programs: one executable per source file in tests/ plus
# gl_smoke.cpp.  Built on demand (`--target phx_platform_smokes`) so the
# library target stays fast to iterate on.
set(PHX_PLATFORM_SMOKE_SOURCES "")
foreach(candidate
    ${CMAKE_CURRENT_SOURCE_DIR}/gl_smoke.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/gl_smoke.cpp)
  if(EXISTS ${candidate})
    list(APPEND PHX_PLATFORM_SMOKE_SOURCES ${candidate})
  endif()
endforeach()
file(GLOB PHX_PLATFORM_TEST_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp)
list(APPEND PHX_PLATFORM_SMOKE_SOURCES ${PHX_PLATFORM_TEST_SOURCES})
list(REMOVE_DUPLICATES PHX_PLATFORM_SMOKE_SOURCES)

add_custom_target(phx_platform_smokes)
foreach(src ${PHX_PLATFORM_SMOKE_SOURCES})
  get_filename_component(stem ${src} NAME_WE)
  add_executable(${stem} ${src})
  target_link_libraries(${stem} PRIVATE phx_platform)
  # Smokes may want the hostcall registry (FindHostFn) as well; phx_core
  # depends on phx_platform, never the other way round, so this is acyclic.
  if(TARGET phx_core)
    target_link_libraries(${stem} PRIVATE phx_core)
  endif()
  set_target_properties(${stem} PROPERTIES EXCLUDE_FROM_ALL TRUE)
  add_dependencies(phx_platform_smokes ${stem})
  message(STATUS "phx_platform: smoke target ${stem} <- ${src}")
endforeach()
