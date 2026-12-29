# Makefile for OpenDTU-OnBattery tests

CXX = g++
CLANGXX = clang++
CXXFLAGS = -std=c++17 -Wall -Wextra

TEST_OVERSCALING = test_overscaling
TEST_CHARGEDIST  = test_chargedistributor
TEST_JKBMS       = test_jkbms_serialmessage

.PHONY: all clean test help

all: $(TEST_OVERSCALING) $(TEST_CHARGEDIST) $(TEST_JKBMS)

$(TEST_OVERSCALING): test_overscaling.cpp ../src/OverscalingCalculator.cpp
	$(CXX) $(CXXFLAGS) -I../include -o $@ $< ../src/OverscalingCalculator.cpp

$(TEST_CHARGEDIST): test_chargedistributor.cpp ../src/solarcharger/ChargeCurrentDistributor.cpp
	$(CXX) $(CXXFLAGS) -I../include -o $@ $^

# built with clang++: g++ 13 rejects the friend declaration in DataPoints.h
$(TEST_JKBMS): test_jkbms_serialmessage.cpp ../src/battery/jkbms/SerialMessage.cpp ../src/DataPoints.cpp
	$(CLANGXX) $(CXXFLAGS) -g -fsanitize=address,undefined -Istubs -I../include -I../lib/Frozen -o $@ $^

test: all
	@echo "Running overscaling tests..."
	./$(TEST_OVERSCALING)
	@echo "Running charge current distributor tests..."
	./$(TEST_CHARGEDIST)
	@echo "Running JK BMS serial message tests..."
	./$(TEST_JKBMS)

clean:
	rm -f $(TEST_OVERSCALING) $(TEST_CHARGEDIST) $(TEST_JKBMS)

help:
	@echo "Available targets:"
	@echo "  all    - Build all test executables"
	@echo "  test   - Build and run all tests"
	@echo "  clean  - Remove test executables"
	@echo "  help   - Show this help"
