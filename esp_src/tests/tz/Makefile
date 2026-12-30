# The clock's side of the time zone and leap seconds: test_tz, the SML
# adapters (tz_state.cpp, tz_leap.cpp); test_tzinfo, tzinfo.cpp and leap.cpp
# with the network, the PIC and NVS played. The client core in src/tz/lib is
# SmolTzinfo's and tested there; fixtures/ are its two answers. Run: make
CC ?= gcc
CXX ?= g++
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src
TZ := $(SRC)/tz
HEADERS := $(wildcard $(TZ)/lib/*.h $(TZ)/*.h stubs/*.h)
LIB_O := tzinfo_json.o tzinfo_schedule.o tzinfo_leap.o tzinfo_response.o tzinfo_request.o
ADAPTERS := $(TZ)/tz_state.cpp $(TZ)/tz_leap.cpp

test: test_tz test_tzinfo
	python3 ../../../tools/sync_common.py --check # the copies of shared files, client_c's included
	./test_tz
	./test_tzinfo

%.o: $(TZ)/lib/%.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

test_tz: test_tz.cpp $(ADAPTERS) $(LIB_O) $(HEADERS)
	$(CXX) $(CXXFLAGS) -o $@ test_tz.cpp $(ADAPTERS) $(LIB_O)

update_time.o: $(SRC)/net/update_time.c $(SRC)/net/update_time.h
	$(CC) $(CFLAGS) -c -o $@ $<

test_tzinfo: test_tzinfo.cpp $(TZ)/tzinfo.cpp $(TZ)/leap.cpp $(ADAPTERS) $(SRC)/util/time_text.cpp \
             $(LIB_O) update_time.o $(HEADERS)
	$(CXX) $(CXXFLAGS) -I stubs -I ../../libraries/SmolTime/src -o $@ test_tzinfo.cpp $(TZ)/tzinfo.cpp $(TZ)/leap.cpp $(ADAPTERS) \
	    $(SRC)/util/time_text.cpp $(LIB_O) update_time.o

clean:
	rm -f test_tz test_tzinfo *.o

.PHONY: test clean
