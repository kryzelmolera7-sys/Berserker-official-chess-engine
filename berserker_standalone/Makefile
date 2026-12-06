CC ?= gcc
CXX ?= g++
CFLAGS ?= -O3 -std=c11 -mtune=generic -mpopcnt -pthread -Ifathom -Wno-unused-parameter
CXXFLAGS ?= -O3 -std=c++17 -mtune=generic -mpopcnt -pthread -Ifathom -Wall -Wextra -Werror

TARGET = berserker
SRC = berserker_engine.cpp
HDR = nnue.hpp
TB_SRC = fathom/tbprobe.c
TB_OBJ = fathom/tbprobe.o

all: $(TARGET)

$(TB_OBJ): $(TB_SRC) fathom/tbprobe.h fathom/tbconfig.h
	$(CC) $(CFLAGS) -c $(TB_SRC) -o $(TB_OBJ)

$(TARGET): $(SRC) $(HDR) $(TB_OBJ)
	$(CXX) $(CXXFLAGS) $(SRC) $(TB_OBJ) -o $(TARGET)

clean:
	rm -f $(TARGET) $(TB_OBJ)

.PHONY: all clean
