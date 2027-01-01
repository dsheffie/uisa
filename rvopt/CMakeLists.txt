cmake_minimum_required(VERSION 3.16)
project(rvopt CXX)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Boost REQUIRED COMPONENTS program_options serialization)

# The RISC-V decoder, control flow graph and SSA construction are rv64analyzer's
# (BSD-3-Clause), fetched at a fixed commit; rv64analyzer.patch has what a
# translator needs beyond it.
include(FetchContent)
FetchContent_Declare(rv64analyzer
  GIT_REPOSITORY https://github.com/dsheffie/rv64analyzer.git
  GIT_TAG 044532d
  PATCH_COMMAND git checkout -q -- . COMMAND patch -p1 -i ${CMAKE_CURRENT_SOURCE_DIR}/rv64analyzer.patch)
FetchContent_GetProperties(rv64analyzer)
if(NOT rv64analyzer_POPULATED)
  FetchContent_Populate(rv64analyzer)		# it has no CMakeLists.txt
endif()
set(AN ${rv64analyzer_SOURCE_DIR})

set(UISA ${CMAKE_CURRENT_SOURCE_DIR}/..)	# build/uisa.h and uisa_sem.inc: `make gen`
set(ISA ${CMAKE_CURRENT_BINARY_DIR}/rvopt_isa.inc)
add_custom_command(
  OUTPUT ${ISA}
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gen_isa.py ${ISA}
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/gen_isa.py ${UISA}/spec/uisa.yaml ${UISA}/tools/uisa.py
  COMMENT "Generating rvopt's tables from spec/uisa.yaml")

set(INTRINSICS ${CMAKE_CURRENT_BINARY_DIR}/uisa_intrinsics.inc)	# for ucc's emit.h
add_custom_command(
  OUTPUT ${INTRINSICS}
  COMMAND ${Python3_EXECUTABLE} ${UISA}/compiler/gen_intrinsics.py ${INTRINSICS}
  DEPENDS ${UISA}/compiler/gen_intrinsics.py ${UISA}/spec/uisa.yaml ${UISA}/tools/uisa.py)

add_executable(rvopt main.cc elf.cc lift.cc lift68k.cc ir.cc interp.cc opt.cc gf2.cc mach.cc analyzer_globals.cc
  ${AN}/cfgBasicBlock.cc ${AN}/disassemble.cc ${AN}/helper.cc ${AN}/basicBlock.cc ${AN}/riscvInstruction.cc
  ${AN}/regionCFG.cc ${AN}/naturalLoop.cc ${AN}/compile.cc ${ISA} ${INTRINSICS})
target_include_directories(rvopt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR} ${AN} ${UISA}/build ${UISA}/compiler)
target_link_libraries(rvopt PRIVATE Boost::program_options Boost::serialization capstone unwind)
target_compile_options(rvopt PRIVATE -Wall -Wextra -Wno-unused-parameter)

add_executable(uiss uiss.cc)			# runs the result on the spec's own semantics
target_include_directories(uiss PRIVATE ${UISA}/build ${UISA}/compiler/tests)
