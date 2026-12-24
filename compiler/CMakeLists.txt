cmake_minimum_required(VERSION 3.16)
project(ucc CXX)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)  # a fetched file's time is its download's
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(FLEX REQUIRED)
find_package(BISON 3.0 REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# z3, built here from its release at a pinned version, never the installed one:
# with -O2 ucc's register allocation is z3's answer, so another version may
# generate other millicode.  Static, so ucc runs without a libz3; optimized
# whatever ucc's build type is.  The compiler that builds z3 matters too: GCC's
# and clang's give different (each repeatable) -O2 allocations of fpd.c and
# fpu.c; -O0, which does not use z3, is the same from both.  (Changing the version: Z3_VERSION and the
# tarball's sha256, then compare the millicode's -O2 output.)
set(Z3_VERSION 4.13.3)
include(FetchContent)
FetchContent_Declare(z3
  URL https://github.com/Z3Prover/z3/archive/refs/tags/z3-${Z3_VERSION}.tar.gz
  URL_HASH SHA256=f59c9cf600ea57fb64ffeffbffd0f2d2b896854f339e846f48f069d23bc14ba0)
set(Z3_BUILD_LIBZ3_SHARED OFF CACHE INTERNAL "")
set(UCC_BUILD_TYPE ${CMAKE_BUILD_TYPE})
set(CMAKE_BUILD_TYPE Release)  # (not in a function: z3's macros read its ARGC)
FetchContent_MakeAvailable(z3)
set(CMAKE_BUILD_TYPE ${UCC_BUILD_TYPE})

set(SPEC ${CMAKE_CURRENT_SOURCE_DIR}/../spec/uisa.yaml)
set(INTRINSICS ${CMAKE_CURRENT_BINARY_DIR}/uisa_intrinsics.inc)
add_custom_command(
  OUTPUT ${INTRINSICS}
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gen_intrinsics.py ${INTRINSICS}
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/gen_intrinsics.py ${SPEC} ${CMAKE_CURRENT_SOURCE_DIR}/../tools/uisa.py
  COMMENT "Generating the intrinsic table from spec/uisa.yaml")

BISON_TARGET(parser parser.y ${CMAKE_CURRENT_BINARY_DIR}/parser.cpp DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/parser.hpp)
FLEX_TARGET(scanner scanner.l ${CMAKE_CURRENT_BINARY_DIR}/scanner.cpp)
ADD_FLEX_BISON_DEPENDENCY(scanner parser)

add_executable(ucc
  main.cpp ast.cpp tac.cpp codegen.cpp backend.cpp regalloc.cpp progback.cpp
  ${BISON_parser_OUTPUTS} ${FLEX_scanner_OUTPUTS} ${INTRINSICS})
target_include_directories(ucc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(ucc PRIVATE libz3)
target_compile_options(ucc PRIVATE -Wall -Wno-unused-function -Wno-sign-compare)
set_source_files_properties(${FLEX_scanner_OUTPUTS} PROPERTIES COMPILE_OPTIONS "-Wno-unused-function;-Wno-deprecated-register")
