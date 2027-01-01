# The updater (src/net/updater.cpp): downloads that fail, and what follows. Run: make
CXX ?= g++
CC ?= gcc
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src
INCLUDES := -I stubs -I $(SRC)/pic/sml -I ../../libraries/ArduinoJson/src -I ../../libraries/SmolTime/src

test: test_updater
	./test_updater

%.o: $(SRC)/util/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: $(SRC)/net/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

test_updater: test_updater.cpp sha256.o update_time.o $(SRC)/net/updater.cpp $(SRC)/net/updater.h \
              $(SRC)/net/manifest.cpp $(SRC)/util/time_text.cpp $(wildcard stubs/*.h)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ test_updater.cpp $(SRC)/net/manifest.cpp \
	    $(SRC)/util/time_text.cpp sha256.o update_time.o

clean:
	rm -f test_updater *.o

.PHONY: test clean
