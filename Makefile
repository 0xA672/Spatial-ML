# Spatial-ML compiler build (GNU Make). CMakeLists.txt is provided as an
# alternative for environments that have CMake installed.

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic
RUNTIME_DIR := $(CURDIR)/runtime
CPPFLAGS := -Iinclude -DSML_RUNTIME_DIR=\"$(RUNTIME_DIR)\"

SOURCES := src/support.cpp src/front.cpp src/ir.cpp src/irgen.cpp \
           src/opt.cpp src/back.cpp src/llvmir.cpp src/driver.cpp src/main.cpp
HEADERS := $(wildcard include/smlc/*.hpp)
TARGET  := build/smlc

.PHONY: all test check clean examples

all: $(TARGET)

$(TARGET): $(SOURCES) $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -o $@ $(SOURCES)

build:
	mkdir -p build

runtime-check: | build
	gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -c runtime/sml_region.c -o build/sml_region.o
	gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -c runtime/sml_space.c -o build/sml_space.o

test: $(TARGET) runtime-check
	bash tests/run_tests.sh $(TARGET) $(RUNTIME_DIR)

check: test

examples: $(TARGET)
	./$(TARGET) --stats -O3 --run examples/attention.sml

clean:
	rm -rf build
