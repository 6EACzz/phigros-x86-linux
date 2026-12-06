# Linux build of Digitalis's Berberis lite (first-tier) translator and the
# ARM64 interpreter it falls back to.  See engine/digitalis/README-linux.md.
#
# The Windows adapter (axrb/direct/digitalis/build.py) compiles exactly five
# translation units and generates two assembler headers.  This file keeps that
# list and adds entry.S.

set(BERBERIS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../berberis"
    CACHE PATH "Berberis (DigitalisX64 binary translation) source tree")
if(NOT EXISTS "${BERBERIS_DIR}/lite_translator/arm64_to_x86_64/lite_translator.cc")
  message(FATAL_ERROR
    "Berberis sources not found at ${BERBERIS_DIR}.  Configure with "
    "-DBERBERIS_DIR=/path/to/berberis.")
endif()

# ---------------------------------------------------------------------------
# Generated assembler headers.
#
# berberis/assembler/gen_asm.py turns the instruction definitions into two large
# -inl.h files that machine_code.cc and the translator include.  They are build
# products, not sources, so they are generated into the build tree.

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/berberis/assembler")
file(MAKE_DIRECTORY "${GENERATED_DIR}")
set(GENERATED_ASSEMBLER
    "${GENERATED_DIR}/gen_assembler_x86_32_or_x86_64-inl.h"
    "${GENERATED_DIR}/gen_assembler_x86_64-inl.h")
add_custom_command(
  OUTPUT ${GENERATED_ASSEMBLER}
  COMMAND ${Python3_EXECUTABLE} "${BERBERIS_DIR}/assembler/gen_asm.py"
          --binary-assembler ${GENERATED_ASSEMBLER}
          "${BERBERIS_DIR}/assembler/instructions/insn_def_x86.json"
          "${BERBERIS_DIR}/assembler/instructions/insn_def_x86_64.json"
  DEPENDS "${BERBERIS_DIR}/assembler/gen_asm.py"
          "${BERBERIS_DIR}/assembler/asm_defs.py"
          "${BERBERIS_DIR}/assembler/instructions/insn_def_x86.json"
          "${BERBERIS_DIR}/assembler/instructions/insn_def_x86_64.json"
  COMMENT "Generating Berberis assembler headers"
  VERBATIM)
add_custom_target(phx_digitalis_generated DEPENDS ${GENERATED_ASSEMBLER})

# ---------------------------------------------------------------------------
# Berberis translation units: the lite translator, the interpreter and the
# machine-code installer.  Nothing else from the tree is built; the symbols the
# translator and interpreter expect from the rest of Android's binary
# translator (code_gen_lib, runtime_primitives, guest_state_arch) are provided
# by engine.cpp and builtins.cpp.

set(BERBERIS_SOURCES
    "${BERBERIS_DIR}/lite_translator/arm64_to_x86_64/lite_translate_region.cc"
    "${BERBERIS_DIR}/lite_translator/arm64_to_x86_64/lite_translator.cc"
    "${BERBERIS_DIR}/assembler/machine_code.cc")

add_library(phx_engine_digitalis_berberis OBJECT ${BERBERIS_SOURCES})
add_dependencies(phx_engine_digitalis_berberis phx_digitalis_generated)

# ---------------------------------------------------------------------------
# Engine, runtime support and the SysV ABI boundary.

add_library(phx_engine_digitalis STATIC
    engine.cpp
    builtins.cpp
    digitalis_engine.cpp
    entry.S
    $<TARGET_OBJECTS:phx_engine_digitalis_berberis>)

# The compat directory comes first on purpose: it shadows the tree's
# berberis/base/logging.h (which is Android-only) and the parts of
# runtime_primitives/runtime_library.h this build does not implement.
target_include_directories(phx_engine_digitalis PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/compat"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
target_include_directories(phx_engine_digitalis SYSTEM PUBLIC
    "${BERBERIS_DIR}"
    "${BERBERIS_DIR}/base/include"
    "${BERBERIS_DIR}/guest_state/include"
    "${BERBERIS_DIR}/guest_state/arm64/include"
    "${BERBERIS_DIR}/interpreter/include"
    "${BERBERIS_DIR}/decoder/include"
    "${BERBERIS_DIR}/kernel_api/include"
    "${BERBERIS_DIR}/runtime_primitives/include"
    "${BERBERIS_DIR}/assembler/include"
    "${BERBERIS_DIR}/lite_translator/include"
    "${BERBERIS_DIR}/lite_translator"
    "${BERBERIS_DIR}/code_gen_lib/include")
target_include_directories(phx_engine_digitalis_berberis SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/compat"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${BERBERIS_DIR}"
    "${BERBERIS_DIR}/base/include"
    "${BERBERIS_DIR}/guest_state/include"
    "${BERBERIS_DIR}/guest_state/arm64/include"
    "${BERBERIS_DIR}/interpreter/include"
    "${BERBERIS_DIR}/decoder/include"
    "${BERBERIS_DIR}/kernel_api/include"
    "${BERBERIS_DIR}/runtime_primitives/include"
    "${BERBERIS_DIR}/assembler/include"
    "${BERBERIS_DIR}/lite_translator/include"
    "${BERBERIS_DIR}/lite_translator"
    "${BERBERIS_DIR}/code_gen_lib/include")

# The generated headers are 1.7 MB of constexpr-heavy code and the translator's
# .inc tables are large switch statements; GCC 15 warns about non-constexpr
# calls inside them.  The tree also uses the Android logging macros the compat
# headers replace.  None of it is ours to fix.
target_compile_options(phx_engine_digitalis PRIVATE
    -Wno-invalid-constexpr -Wno-unused-parameter -Wno-sign-compare)
target_compile_options(phx_engine_digitalis_berberis PRIVATE
    -Wno-invalid-constexpr -Wno-unused-parameter -Wno-unused-function
    -Wno-sign-compare -Wno-missing-field-initializers -Wno-overloaded-virtual
    -Wno-deprecated-declarations)

# Exceptions are ON (the tree's LOG_ALWAYS_FATAL throws and the engine's
# compile/install paths throw on translation failure); RTTI is not needed.
target_compile_options(phx_engine_digitalis PRIVATE -fno-rtti)
target_compile_options(phx_engine_digitalis_berberis PRIVATE -fno-rtti)

# ---------------------------------------------------------------------------
# Self-test: hand-assembled arm64 machine code run through the engine.  It links
# only the engine, so it runs without the rest of the host layer.

add_executable(digitalis_selftest tests/selftest.cpp)
target_link_libraries(digitalis_selftest PRIVATE phx_engine_digitalis)
set_target_properties(digitalis_selftest PROPERTIES OUTPUT_NAME digitalis_selftest)
