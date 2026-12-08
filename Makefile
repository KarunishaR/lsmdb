CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread
BUILD    ?= build
SRC      := src/db.cpp
HDR      := $(wildcard src/*.h)
SAN      := -std=c++17 -O1 -g -pthread

all: $(BUILD)/test $(BUILD)/crash $(BUILD)/bench

$(BUILD)/test: tests/test.cpp $(SRC) $(HDR)
	@mkdir -p $(BUILD) && $(CXX) $(CXXFLAGS) tests/test.cpp $(SRC) -o $@
$(BUILD)/crash: tests/crash_test.cpp $(SRC) $(HDR)
	@mkdir -p $(BUILD) && $(CXX) $(CXXFLAGS) tests/crash_test.cpp $(SRC) -o $@
$(BUILD)/bench: bench/bench.cpp $(SRC) $(HDR)
	@mkdir -p $(BUILD) && $(CXX) $(CXXFLAGS) bench/bench.cpp $(SRC) -o $@

# Sanitizer builds: run these before trusting any benchmark number.
asan: tests/test.cpp tests/crash_test.cpp $(SRC) $(HDR)
	@mkdir -p $(BUILD) && $(CXX) $(SAN) -fsanitize=address,undefined tests/test.cpp $(SRC) -o $(BUILD)/test_asan
	@$(CXX) $(SAN) -fsanitize=address,undefined tests/crash_test.cpp $(SRC) -o $(BUILD)/crash_asan
tsan: tests/test.cpp $(SRC) $(HDR)
	@mkdir -p $(BUILD) && $(CXX) $(SAN) -fsanitize=thread tests/test.cpp $(SRC) -o $(BUILD)/test_tsan

check: $(BUILD)/test $(BUILD)/crash
	$(BUILD)/test && $(BUILD)/crash 25
clean:
	rm -rf $(BUILD)
.PHONY: all asan tsan check clean
