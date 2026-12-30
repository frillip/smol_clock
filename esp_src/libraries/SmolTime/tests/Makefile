# SmolTime's client on the host. Run: make. The statistics have their own tests, in core/ (../Makefile)
CC ?= gcc
CXX ?= g++
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
SRC := ../src
INCLUDES := -I stubs -I $(SRC)
HEADERS := $(wildcard $(SRC)/*.h $(SRC)/core/*.h stubs/*.h stubs/lwip/*.h)

CORE := smol_time_line.o smol_time_combine.o smol_time_poll.o
# All of the client but the task (smol_time_request) and the PPS, which need lwIP,
# FreeRTOS and the timer: test_client has fakes for them, and links nothing else.
CLIENT := $(SRC)/smol_time_client.cpp $(SRC)/smol_time_clock.cpp $(SRC)/smol_time_select.cpp \
          $(SRC)/smol_time_packet.cpp $(SRC)/smol_time_network.cpp
TESTS := test_select test_clock test_packet test_network test_client

test: own_headers version $(TESTS)
	@set -e; for t in $(TESTS); do echo "./$$t"; ./$$t; done

# The library includes no file of its own but by name, and nothing outside it.
own_headers:
	@for h in $$(grep -hoE '^#include "[^"]+"' $(SRC)/*.h $(SRC)/*.cpp $(SRC)/core/*.h $(SRC)/core/*.c | \
	    cut -d'"' -f2 | sort -u); do \
	    case $$h in */../*|../*) echo "$$h: outside the library"; exit 1;; esac; \
	    test -f $(SRC)/$$h || test -f $(SRC)/core/$$h || { echo "$$h: not in the library"; exit 1; }; \
	done; echo "the library includes only its own headers"

# The version is written twice.
version:
	@v=$$(sed -n 's/^version=//p' ../library.properties); grep -q "SMOL_TIME_VERSION \"$$v\"" $(SRC)/SmolTime.h || \
	    { echo "library.properties says $$v, SmolTime.h does not"; exit 1; }

smol_time_%.o: $(SRC)/core/smol_time_%.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

test_select: test_select.cpp $(SRC)/smol_time_select.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ test_select.cpp $(SRC)/smol_time_select.cpp

test_clock: test_clock.cpp $(SRC)/smol_time_clock.cpp smol_time_line.o $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ test_clock.cpp $(SRC)/smol_time_clock.cpp smol_time_line.o

test_packet: test_packet.cpp $(SRC)/smol_time_packet.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ test_packet.cpp $(SRC)/smol_time_packet.cpp

test_network: test_network.cpp $(SRC)/smol_time_network.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ test_network.cpp $(SRC)/smol_time_network.cpp

test_client: test_client.cpp $(CLIENT) $(CORE) $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ test_client.cpp $(CLIENT) $(CORE)

clean:
	rm -f *.o $(TESTS)

.PHONY: test clean own_headers version
