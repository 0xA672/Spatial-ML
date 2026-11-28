cmake_minimum_required(VERSION 3.16)
project(smlc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

set(SMLC_SOURCES
    src/support.cpp
    src/front.cpp
    src/ir.cpp
    src/irgen.cpp
    src/opt.cpp
    src/back.cpp
    src/llvmir.cpp
    src/driver.cpp
    src/main.cpp)

add_executable(smlc ${SMLC_SOURCES})
target_include_directories(smlc PRIVATE include)
target_compile_definitions(smlc PRIVATE
    SML_RUNTIME_DIR="${CMAKE_CURRENT_SOURCE_DIR}/runtime")

# The runtime is compiled on demand by the driver, but also exposed as a
# static library for embedding into hand-written harnesses.
add_library(sml_runtime STATIC runtime/sml_region.c runtime/sml_space.c)
target_include_directories(sml_runtime PUBLIC runtime)
target_link_libraries(sml_runtime PUBLIC m)

enable_testing()
add_test(NAME smlc_suite COMMAND bash tests/run_tests.sh
         $<TARGET_FILE:smlc> ${CMAKE_CURRENT_SOURCE_DIR}/runtime)

# ---------------------------------------------------------------------------
# Optional LLVM toolchain. The compiler binary itself has NO LLVM dependency:
# --emit-llvm always works and produces portable .ll text. When clang/llc are
# installed we additionally expose a smoke target that lowers an example
# through LLVM's own optimiser and code generator.
# ---------------------------------------------------------------------------
find_program(SMLC_LLVM_CC
             NAMES clang clang-20 clang-19 clang-18 clang-17 clang-16 clang-15)
find_program(SMLC_LLVM_AS NAMES llvm-as llvm-as-20 llvm-as-19 llvm-as-18)
if(NOT SMLC_LLVM_AS)
  set(SMLC_LLVM_AS "")
endif()

if(SMLC_LLVM_CC)
  message(STATUS "LLVM toolchain found: ${SMLC_LLVM_CC}")
  # Emit into the BUILD tree, never into the (possibly read-only) source tree.
  add_custom_target(llvm-smoke
      COMMAND $<TARGET_FILE:smlc> --emit-llvm -O2
              --asm ${CMAKE_CURRENT_BINARY_DIR}/hello.ll
              ${CMAKE_CURRENT_SOURCE_DIR}/examples/hello.sml
      COMMAND ${SMLC_LLVM_CC} -O2 -no-pie -Wno-override-module
              ${CMAKE_CURRENT_BINARY_DIR}/hello.ll
              ${CMAKE_CURRENT_SOURCE_DIR}/runtime/sml_region.c
              ${CMAKE_CURRENT_SOURCE_DIR}/runtime/sml_space.c
              -I${CMAKE_CURRENT_SOURCE_DIR}/runtime -lm
              -o ${CMAKE_CURRENT_BINARY_DIR}/hello_llvm
      COMMAND ${CMAKE_CURRENT_BINARY_DIR}/hello_llvm
      DEPENDS smlc
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      COMMENT "Round-trip examples/hello.sml through the LLVM backend")
else()
  message(STATUS "LLVM toolchain not found; --emit-llvm remains available")
endif()

# Registered unconditionally: the script uses llvm-as when present, falls
# back to Python llvmlite, and skips gracefully when neither is installed.
add_test(NAME llvm_ir_syntax
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/llvm_ir_check.sh
                 $<TARGET_FILE:smlc> "${SMLC_LLVM_AS}"
                 ${CMAKE_CURRENT_SOURCE_DIR}/examples)
