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
