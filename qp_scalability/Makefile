CXX      ?= g++
CXXFLAGS ?= -O3 -march=native -Wall -Wextra

OBJS := $(patsubst src/%.cc,build/%.o,$(wildcard src/*.cc))

build/qp_scale: $(OBJS)
	$(CXX) $^ -o $@ -libverbs -lpthread

build/%.o: src/%.cc | build
	$(CXX) -std=c++17 $(CXXFLAGS) -MMD -MP -c $< -o $@

build:
	mkdir -p $@

clean:
	rm -rf build
.PHONY: clean

-include $(OBJS:.o=.d)
