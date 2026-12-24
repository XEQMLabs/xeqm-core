# Thin CMake wrapper for the vendored blst submodule at external/blst, which
# ships build.sh + bindings/ but no CMakeLists of its own. Single translation
# unit: src/server.c includes the other C sources; build/assembly.S carries the
# runtime CPU dispatch, so leaving __ADX__ undefined keeps the fleet binary
# runnable on any x86-64 host (the assembly selects ADX at run time if present).
#
# blst is consensus-critical and pinned to v0.3.13 (see .gitmodules). Do not
# float it.
enable_language(ASM)

set(BLST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../blst")

add_library(blst STATIC
    "${BLST_DIR}/src/server.c"
    "${BLST_DIR}/build/assembly.S")

target_include_directories(blst PUBLIC "${BLST_DIR}/bindings")
set_target_properties(blst PROPERTIES POSITION_INDEPENDENT_CODE ON)
