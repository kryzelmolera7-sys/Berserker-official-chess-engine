CXX ?= g++
CXXFLAGS ?= -O3 -std=c++17 -march=native -pthread -Wall -Wextra -Werror

TARGET = berserker
SRC = berserker_engine.cpp
HDR = nnue.hpp

all: $(TARGET)

$(TARGET): $(SRC) $(HDR)
	$(CXX) $(CXXFLAGS) $(SRC) -o $(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all clean
