CXX      ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall
LDLIBS    = -framework IOKit -framework CoreFoundation

build/hpmctl: src/hpmctl.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -rf build

.PHONY: clean
