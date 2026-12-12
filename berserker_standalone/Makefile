CC ?= gcc
CXX ?= g++
LTO_FLAGS ?= -flto=auto
CFLAGS ?= -O3 -std=c11 -march=x86-64-v3 -mpopcnt -fomit-frame-pointer $(LTO_FLAGS) -pthread -Ifathom -Wno-unused-parameter
CXXFLAGS ?= -O3 -std=c++17 -march=x86-64-v3 -mpopcnt -fno-math-errno -fomit-frame-pointer $(LTO_FLAGS) -pthread -Ifathom -Wall -Wextra -Werror
PGO_DIR = pgo_prof

TARGET = berserker
SRC = berserker_engine.cpp
HDR = nnue.hpp
TB_SRC = fathom/tbprobe.c
TB_OBJ = fathom/tbprobe.o

all: $(TARGET)

$(TB_OBJ): $(TB_SRC) fathom/tbprobe.h fathom/tbconfig.h
	$(CC) $(CFLAGS) -c $(TB_SRC) -o $(TB_OBJ)

$(TARGET): $(SRC) $(HDR) $(TB_OBJ)
	rm -rf $(PGO_DIR)
	$(CXX) $(CXXFLAGS) -fprofile-generate=$(PGO_DIR) $(SRC) $(TB_OBJ) -o $(TARGET)
	printf "bench\nquit\n" | ./$(TARGET) > /dev/null
	./$(TARGET) --search "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1" 14 500 1 > /dev/null
	./$(TARGET) --search "r1bq1rk1/ppp2ppp/2np1n2/2b1p3/2B1P3/2NP1N2/PPP2PPP/R1BQ1RK1 w - - 0 7" 14 500 1 > /dev/null
	./$(TARGET) --search "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1" 16 500 1 > /dev/null
	./$(TARGET) --search "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1" 14 250 4 > /dev/null
	./$(TARGET) --search "r1bq1rk1/ppp2ppp/2np1n2/2b1p3/2B1P3/2NP1N2/PPP2PPP/R1BQ1RK1 w - - 0 7" 14 250 4 > /dev/null
	$(CXX) $(CXXFLAGS) -fprofile-use=$(PGO_DIR) -fprofile-correction $(SRC) $(TB_OBJ) -o $(TARGET)
	rm -rf $(PGO_DIR) *.gcda fathom/*.gcda

nopgo: $(SRC) $(HDR) $(TB_OBJ)
	$(CXX) $(CXXFLAGS) $(SRC) $(TB_OBJ) -o $(TARGET)

clean:
	rm -rf $(TARGET) $(TB_OBJ) $(PGO_DIR) *.gcda fathom/*.gcda

.PHONY: all nopgo clean
