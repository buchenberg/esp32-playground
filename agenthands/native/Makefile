# Host simulation: the firmware in ../src/main.cpp, compiled unmodified against
# the Arduino stand-ins in shim/.  Nothing to install beyond a C++17 compiler.
#
#   make run                              # http://127.0.0.1:2020/
#   AGENTHANDS_PORT=9000 make run         # another port
#   AGENTHANDS_BIND=0.0.0.0 make run      # LAN-reachable; the API has no auth
CXX ?= c++
CXXFLAGS ?= -std=c++17 -O2 -Wall -pthread
SIM = build/agenthands-sim
HEADERS = $(wildcard shim/*.h) $(wildcard ../include/*.h)
EMBED = ../src/web_html.h

.PHONY: all run clean
all: $(SIM)

# Same generator PlatformIO runs pre-build, so the sim serves the same page.
$(EMBED): $(wildcard ../web/*) ../tools/embed_web.py
	python3 ../tools/embed_web.py

$(SIM): host.cpp ../src/main.cpp $(EMBED) $(HEADERS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -Ishim -I../include host.cpp ../src/main.cpp -o $@

run: $(SIM)
	./$(SIM)

clean:
	rm -rf build
