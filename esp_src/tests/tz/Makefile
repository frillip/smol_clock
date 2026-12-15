# The tzinfo v1 response (tz_schedule.cpp) and the server's leap seconds
# (tz_leap.cpp), with the real ArduinoJson (git submodule update --init).
# Run: make
CXX ?= g++
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src
JSON := ../../libraries/ArduinoJson/src
TZ := $(SRC)/tz/tz_schedule.cpp $(SRC)/tz/tz_leap.cpp

test: test_tz
	./test_tz

test_tz: test_tz.cpp $(TZ) $(SRC)/tz/tz_schedule.h $(SRC)/tz/tz_leap.h
	$(CXX) $(CXXFLAGS) -I $(JSON) -o $@ test_tz.cpp $(TZ)

clean:
	rm -f test_tz

.PHONY: test clean
