cmake_minimum_required(VERSION 3.20)

# bump compiler version here
project(bearc VERSION 0.0.1)

set(EXECUTABLE bearc)
set(TEST_EXECUTABLE bearc-test)
set(BEARC_CORE bearc_core)
set(BEARC_LIB libbearc)
set(CMAKE_SHARED_LIBRARY_PREFIX "")

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)

if(DEFINED CACHE{CMAKE_BUILD_TYPE})
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug DebugWithOpt RelWithDebInfo Release)
endif()

if(ipo_supported AND (CMAKE_BUILD_TYPE STREQUAL "Release"
                      OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo"))
    message(STATUS "[INFO] IPO / LTO enabled")
    set(BEARC_ENABLE_IPO TRUE)
elseif(NOT ipo_supported)
    message(STATUS "[INFO] IPO / LTO not supported: (${ipo_error})")
    set(BEARC_ENABLE_IPO FALSE)
else()
    message(STATUS "[INFO] IPO / LTO not enabled (build type is '${CMAKE_BUILD_TYPE}')")
    set(BEARC_ENABLE_IPO FALSE)
endif()

# for globbing:
# file(GLOB_RECURSE SRC CONFIGURE_DEPENDS src/*.c)

set(SRC
    src/compiler/compile.cpp
    src/compiler/lexer.c
    src/compiler/token.c

    src/compiler/ast/printer.c
    src/compiler/ast/ast.c

    src/compiler/diagnostics/error_list.c
    src/compiler/diagnostics/error_codes.c
    src/compiler/diagnostics/src_view.c

    src/compiler/parser/token_eaters.c
    src/compiler/parser/rules.c
    src/compiler/parser/parse_expr.c
    src/compiler/parser/parse_stmt.c
    src/compiler/parser/parse_type.c
    src/compiler/parser/parse_token_slice.c
    src/compiler/parser/parser.c

    src/utils/strimap.c
    src/utils/mapu32u32.c
    src/utils/vector.c
    src/utils/arena.c
    src/utils/string.c
    src/utils/file_io.c
    src/utils/spill_arr.c
    src/utils/ansi_codes.c

    src/compiler/debug.c

    src/cli/bearc.c
    src/cli/args.c
    src/cli/import_path.cpp
    src/cli/target.cpp

    src/utils/data_arena.cpp

    src/compiler/hir/span.cpp
    src/compiler/hir/exec_ops.cpp
    src/compiler/hir/file.cpp
    src/compiler/hir/context.cpp
    src/compiler/hir/context_database.cpp
    src/compiler/hir/scope.cpp
    src/compiler/hir/ast_visitor.cpp
    src/compiler/hir/diagnostic.cpp
    src/compiler/hir/type.cpp
    src/compiler/hir/exec.cpp
    src/compiler/hir/def.cpp
    src/compiler/hir/def_visitor.cpp
    src/compiler/hir/compt_expr_solver.cpp
    src/compiler/hir/run_time_solver.cpp
    src/compiler/hir/exec_proving.cpp
    src/compiler/hir/matching.cpp
    src/compiler/hir/generic.cpp
    src/compiler/hir/layout.cpp
    src/compiler/hir/deduction.cpp
    src/compiler/codegen/llvm/codegen.cpp
    src/compiler/codegen/llvm/value.cpp
    src/compiler/codegen/llvm/c_abi.cpp
    src/compiler/codegen/llvm/exec.cpp
    src/compiler/codegen/llvm/debug_info.cpp
    src/compiler/codegen/llvm/split.cpp
)

set(TEST_SRC
    src/tests/test.c
    src/tests/test.cpp
)


set(BEARC_VERSION "${PROJECT_VERSION}")

set(BEARC_DEBUG_FLAGS
    "-Wall -Wextra -Wpedantic -g -gdwarf-4 -O0 -DBEARC_VERSION=\\\"${BEARC_VERSION}\\\"")

# UBSan, if its runtime is available (use valgrind for address sanitizing)
include(CheckCXXSourceCompiles)
unset(BEARC_HAS_UBSAN CACHE) # re-check every configure, in case libubsan was installed since
set(CMAKE_REQUIRED_FLAGS "-fsanitize=undefined")
set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=undefined")
set(CMAKE_REQUIRED_QUIET ON)
check_cxx_source_compiles("int main() { return 0; }" BEARC_HAS_UBSAN)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
unset(CMAKE_REQUIRED_QUIET)

if(BEARC_HAS_UBSAN)
    message(STATUS "[INFO] UBSan enabled for debug builds")
    string(APPEND BEARC_DEBUG_FLAGS " -fsanitize=undefined")
else()
    message(STATUS "[WARNING] UBSan runtime (libubsan) not found; building debug without -fsanitize=undefined")
endif()

string(REPLACE "-O0" "-O2" BEARC_DEBUGWITHOPT_FLAGS "${BEARC_DEBUG_FLAGS}")

set(BEARC_RELEASE_C_FLAGS "-O3 -DNDEBUG -DBEARC_VERSION=\\\"${BEARC_VERSION}\\\"")
set(BEARC_RELEASE_CXX_FLAGS "${BEARC_RELEASE_C_FLAGS} -fno-exceptions")
set(BEARC_PROFILING_FLAGS "-g -gdwarf-4 -fno-omit-frame-pointer")

set(CMAKE_C_FLAGS_DEBUG "${BEARC_DEBUG_FLAGS}" CACHE STRING "" FORCE)
set(CMAKE_C_FLAGS_DEBUGWITHOPT "${BEARC_DEBUGWITHOPT_FLAGS}" CACHE STRING "" FORCE)
set(CMAKE_C_FLAGS_RELWITHDEBINFO "${BEARC_RELEASE_C_FLAGS} ${BEARC_PROFILING_FLAGS}" CACHE
    STRING "" FORCE)
set(CMAKE_C_FLAGS_RELEASE "${BEARC_RELEASE_C_FLAGS}" CACHE STRING "" FORCE)

set(CMAKE_CXX_FLAGS_DEBUG "${BEARC_DEBUG_FLAGS}" CACHE STRING "" FORCE)
set(CMAKE_CXX_FLAGS_DEBUGWITHOPT "${BEARC_DEBUGWITHOPT_FLAGS}" CACHE STRING "" FORCE)
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${BEARC_RELEASE_CXX_FLAGS} ${BEARC_PROFILING_FLAGS}" CACHE
    STRING "" FORCE)
set(CMAKE_CXX_FLAGS_RELEASE "${BEARC_RELEASE_CXX_FLAGS}" CACHE STRING "" FORCE)

option(BUILD_LIB "Build a static archive: libbearc" OFF)
if(BUILD_LIB)
    message(STATUS "[INFO] libbearc build enabled.")
    add_library(${BEARC_LIB} ${SRC})
    set_target_properties(${BEARC_LIB} PROPERTIES OUTPUT_NAME bearc)
    target_include_directories(${BEARC_LIB} PRIVATE src)
    target_include_directories(${BEARC_LIB} PUBLIC include)
    target_include_directories(${BEARC_LIB} PUBLIC include/bearc)
endif()
add_library(${BEARC_CORE} OBJECT ${SRC})
target_include_directories(${BEARC_CORE} PUBLIC src)
target_include_directories(${BEARC_CORE} PUBLIC include)
target_include_directories(${BEARC_CORE} PUBLIC include/bearc)

message(STATUS "[INFO] bearc executable build enabled.")
add_executable(${EXECUTABLE} src/main.c)
target_link_libraries(${EXECUTABLE} PRIVATE ${BEARC_CORE})

option(TEST "also build the test runner (bearc-test)" OFF)
if(TEST)
    message(STATUS "[INFO] test build enabled.")
    add_executable(${TEST_EXECUTABLE} ${TEST_SRC})
    target_link_libraries(${TEST_EXECUTABLE} PRIVATE ${BEARC_CORE})
endif()

if(BEARC_ENABLE_IPO)
    set_property(TARGET ${BEARC_CORE} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    set_property(TARGET ${EXECUTABLE} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    if(TEST)
        set_property(TARGET ${TEST_EXECUTABLE} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
    if(BUILD_LIB)
        set_property(TARGET ${BEARC_LIB} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()

    # macOS linker deletes the LTO object after linking, so do this jank to beat the jank
    if(APPLE AND CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        target_link_options(${EXECUTABLE} PRIVATE
            "LINKER:-object_path_lto,${CMAKE_CURRENT_BINARY_DIR}/${EXECUTABLE}-lto.o")
        if(TEST)
            target_link_options(${TEST_EXECUTABLE} PRIVATE
                "LINKER:-object_path_lto,${CMAKE_CURRENT_BINARY_DIR}/${TEST_EXECUTABLE}-lto.o")
        endif()
    endif()
endif()


# LLVM

find_package(LLVM REQUIRED CONFIG)

if(LLVM_VERSION_MAJOR LESS 23)
    message(FATAL_ERROR "bearc requires LLVM 23 or newer, but found ${LLVM_PACKAGE_VERSION}.")
endif()

message(STATUS "[INFO] found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "[INFO] using LLVMConfig.cmake in: ${LLVM_DIR}")

# LLVMConfig finds these non-fatally, so fail here instead of at link-time
if(LLVM_ENABLE_ZLIB AND NOT TARGET ZLIB::ZLIB)
    message(FATAL_ERROR "LLVM requires zlib, but its development package was not found.")
endif()
if(LLVM_ENABLE_ZSTD AND NOT TARGET zstd::libzstd_shared)
    message(FATAL_ERROR "LLVM requires zstd, but its development package was not found.")
endif()

message(STATUS "[INFO] including LLVM headers: ${LLVM_INCLUDE_DIRS}")
include_directories(${LLVM_INCLUDE_DIRS})

separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})
add_definitions(${LLVM_DEFINITIONS_LIST})

foreach(LLVM_ARCH IN ITEMS X86 AArch64)
    if(LLVM_ARCH IN_LIST LLVM_TARGETS_TO_BUILD)
        list(APPEND BEARC_LLVM_TARGETS ${LLVM_ARCH})
        string(TOUPPER ${LLVM_ARCH} LLVM_ARCH_UPPER)
        target_compile_definitions(${BEARC_CORE} PRIVATE BEARC_TARGET_${LLVM_ARCH_UPPER})
    endif()
endforeach()

llvm_map_components_to_libnames(LLVM_LIBS
    ABI
    Core
    Support
    Option
    IRReader
    Target
    MC
    CodeGen
    Passes
    TargetParser
    Object
    BitReader
    BitWriter
    TransformUtils
    native
    ${BEARC_LLVM_TARGETS}
)

target_link_libraries(${BEARC_CORE} PUBLIC ${LLVM_LIBS})

