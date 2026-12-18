# Host renderer: the portable core plus the vendored DSP, no hardware.
# Each vendored .cc compiles as its own translation unit, exactly like the
# upstream firmware builds it — no unity tricks, no name-collision surprises.

CXX ?= c++
# -DTEST switches stmlib to its portable paths: C Clip16/Sqrt instead of ARM
# asm, RAM stubs instead of the STM32 HAL, no .ramtext section.
# -include stdio.h: the vendored TEST paths use printf without including it; stdio.h not cstdio, framework C files get it too
CXXFLAGS ?= -std=c++17 -O2 -Wall -DTEST -include stdio.h
INC = -I../src -I../src/vendor
BIN = build/voicebox-render
VENDOR_SRC := $(shell find ../src/vendor -name '*.cc')
SRCS = main.cpp ../src/voice_engine.cpp ../src/effects.cpp $(VENDOR_SRC)

.PHONY: all render sweep clean

all: $(BIN)

$(BIN): $(SRCS) $(shell find ../src -name '*.h')
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(INC) $(SRCS) -o $@

render: $(BIN)
	./$(BIN) --engine 13 --note 48 --seconds 2 --out build/wavetable.wav

# The regression gate: every engine must make sound after a vendor update.
sweep: $(BIN)
	./$(BIN) --sweep

clean:
	rm -rf build
