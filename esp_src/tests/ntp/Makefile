# NTP server selection and statistics, and ntp.cpp against fake servers, on the host. Run: make
CXX ?= g++
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CXXFLAGS ?= -std=gnu++17 -O1 -g -Wall -Wextra $(SAN)
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src
NTP := $(SRC)/timing/ntp.cpp $(SRC)/timing/esp_clock.cpp $(SRC)/timing/temp_comp.cpp \
       $(SRC)/timing/ntp_select.cpp \
       $(SRC)/timing/ntp_packet.cpp $(SRC)/util/time_text.cpp \
       $(SRC)/settings/ntp_settings.cpp $(SRC)/console/ntp_print.cpp $(SRC)/pic/ntp_report.cpp

SMOL_TIME := smol_time_line.o smol_time_combine.o smol_time_poll.o

# What the NTP client is made of, without the clock's settings, tables, messages
# and temperature: it must link without them.
CLIENT := ntp esp_clock ntp_select ntp_packet
NOT_CLIENT := temp_comp|user_prefs|ntp_print|console_|ntp_report|pps_pic|pps_gnss|sml

test: test_ntp_select test_ntp test_esp_clock test_temp_comp test_phase_stats client_alone
	./test_ntp_select
	./test_ntp
	./test_esp_clock
	./test_temp_comp
	./test_phase_stats

test_ntp_select: test_ntp_select.cpp $(SRC)/timing/ntp_select.cpp $(SRC)/timing/ntp_select.h
	$(CXX) $(CXXFLAGS) -o $@ test_ntp_select.cpp $(SRC)/timing/ntp_select.cpp

smol_time_%.o: $(SRC)/timing/lib/smol_time_%.c $(wildcard $(SRC)/timing/lib/*.h)
	$(CC) $(CFLAGS) -c -o $@ $<

test_ntp: test_ntp.cpp $(NTP) $(SMOL_TIME) $(wildcard stubs/*.h $(SRC)/timing/*.h $(SRC)/settings/*.h $(SRC)/console/*.h $(SRC)/pic/*.h)
	$(CXX) $(CXXFLAGS) -I stubs -I $(SRC)/pic/sml -o $@ test_ntp.cpp $(NTP) $(SMOL_TIME)

test_esp_clock: test_esp_clock.cpp $(SRC)/timing/esp_clock.cpp $(SRC)/timing/esp_clock.h \
                smol_time_line.o
	$(CXX) $(CXXFLAGS) -o $@ test_esp_clock.cpp $(SRC)/timing/esp_clock.cpp smol_time_line.o \
	    $(SRC)/timing/temp_comp.cpp

test_temp_comp: test_temp_comp.cpp $(SRC)/timing/esp_clock.cpp $(SRC)/timing/esp_clock.h \
                $(SRC)/timing/temp_comp.cpp $(SRC)/timing/temp_comp.h
	$(CXX) $(CXXFLAGS) -o $@ test_temp_comp.cpp $(SRC)/timing/esp_clock.cpp \
	    $(SRC)/timing/temp_comp.cpp

test_phase_stats: test_phase_stats.cpp $(SRC)/timing/phase_stats.cpp $(SRC)/timing/phase_stats.h
	$(CXX) $(CXXFLAGS) -o $@ test_phase_stats.cpp $(SRC)/timing/phase_stats.cpp

client_alone:
	@for f in $(CLIENT); do $(CXX) -std=gnu++17 -I stubs -c -o client_$$f.o $(SRC)/timing/$$f.cpp || exit 1; done
	@if nm -u client_*.o | grep -E '$(NOT_CLIENT)'; then echo "the NTP client needs the above"; exit 1; fi
	@echo "the NTP client needs nothing of the clock's"

clean:
	rm -f *.o test_ntp_select test_ntp test_esp_clock test_temp_comp test_phase_stats

.PHONY: test clean client_alone
