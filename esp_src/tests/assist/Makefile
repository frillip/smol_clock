# The GNSS assistance client's portable parts (src/assist), with two real
# /assist responses in fixtures/. Run: make
CC ?= gcc
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS ?= -std=c11 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src/assist
ASSIST := $(SRC)/assist_json.c $(SRC)/assist_store.c $(SRC)/assist_plan.c $(SRC)/assist_session.c
HEADERS := $(SRC)/assist_json.h $(SRC)/assist_store.h $(SRC)/assist_plan.h $(SRC)/assist_session.h

CXX ?= g++
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)

test: test_assist test_assist_glue
	./test_assist
	./test_assist_glue

test_assist: test_assist.c $(ASSIST) $(HEADERS)
	$(CC) $(CFLAGS) -o $@ test_assist.c $(ASSIST)

# assist.cpp with the network task, the PIC link and tzinfo played in the test.
ASSIST_O := assist_json.o assist_store.o assist_plan.o assist_session.o
%.o: $(SRC)/%.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

test_assist_glue: test_assist_glue.cpp $(SRC)/assist.cpp $(SRC)/assist.h $(ASSIST_O) stubs/Arduino.h
	$(CXX) $(CXXFLAGS) -I stubs -o $@ test_assist_glue.cpp $(SRC)/assist.cpp $(ASSIST_O)

clean:
	rm -f test_assist test_assist_glue *.o

.PHONY: test clean
