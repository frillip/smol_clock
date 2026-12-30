# Dual-stack fallback on the host. Run: make
CXX ?= g++
CC ?= gcc
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src

test: test_net_connect test_http_response test_net_task test_update_time
	./test_net_connect
	./test_http_response
	./test_net_task
	./test_update_time

test_http_response: test_http_response.cpp $(SRC)/net/http_response.cpp $(SRC)/net/http_response.h
	$(CXX) $(CXXFLAGS) -o $@ test_http_response.cpp $(SRC)/net/http_response.cpp

test_net_connect: test_net_connect.cpp $(SRC)/net/net_connect.cpp $(SRC)/util/time_text.cpp \
                  $(SRC)/net/http_response.cpp $(wildcard stubs/*.h stubs/lwip/*.h)
	$(CXX) $(CXXFLAGS) -I stubs -o $@ test_net_connect.cpp $(SRC)/net/net_connect.cpp \
	    $(SRC)/util/time_text.cpp $(SRC)/net/http_response.cpp

test_net_task: test_net_task.cpp $(SRC)/net/net_task.cpp $(wildcard $(SRC)/net/*.h stubs/*.h)
	$(CXX) $(CXXFLAGS) -I stubs -o $@ test_net_task.cpp

test_update_time: test_update_time.c $(SRC)/net/update_time.c $(SRC)/net/update_time.h
	$(CC) $(CFLAGS) -o $@ test_update_time.c $(SRC)/net/update_time.c

clean:
	rm -f test_update_time test_net_connect test_http_response test_net_task

.PHONY: test clean
