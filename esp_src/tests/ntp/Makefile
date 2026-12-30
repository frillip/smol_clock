# The clock's side of NTP on the host: the client (SmolTime) through the settings, tables and
# messages, against fake servers, and the temperature compensation. Run: make
CXX ?= g++
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src
SMOL := ../../libraries/SmolTime/src
CLIENT := $(SMOL)/smol_time_client.cpp $(SMOL)/smol_time_clock.cpp $(SMOL)/smol_time_select.cpp \
          $(SMOL)/smol_time_packet.cpp
NTP := $(CLIENT) $(SRC)/timing/temp_comp.cpp $(SRC)/util/time_text.cpp $(SRC)/net/ntp_network.cpp \
       $(SRC)/settings/ntp_settings.cpp $(SRC)/console/ntp_print.cpp $(SRC)/pic/ntp_report.cpp
CORE := smol_time_line.o smol_time_combine.o smol_time_poll.o
HEADERS := $(wildcard stubs/*.h $(SMOL)/*.h $(SMOL)/core/*.h $(SRC)/timing/*.h $(SRC)/net/*.h \
                      $(SRC)/settings/*.h $(SRC)/console/*.h $(SRC)/pic/*.h)

test: test_ntp test_temp_comp test_phase_stats
	./test_ntp
	./test_temp_comp
	./test_phase_stats

smol_time_%.o: $(SMOL)/core/smol_time_%.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

test_ntp: test_ntp.cpp $(NTP) $(CORE) $(HEADERS)
	$(CXX) $(CXXFLAGS) -I stubs -I $(SMOL) -I $(SRC)/pic/sml -o $@ test_ntp.cpp $(NTP) $(CORE)

test_temp_comp: test_temp_comp.cpp $(SMOL)/smol_time_clock.cpp $(SRC)/timing/temp_comp.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -I $(SMOL) -o $@ test_temp_comp.cpp $(SMOL)/smol_time_clock.cpp \
	    $(SRC)/timing/temp_comp.cpp

test_phase_stats: test_phase_stats.cpp $(SRC)/timing/phase_stats.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -o $@ test_phase_stats.cpp $(SRC)/timing/phase_stats.cpp

clean:
	rm -f *.o test_ntp test_temp_comp test_phase_stats

.PHONY: test clean
