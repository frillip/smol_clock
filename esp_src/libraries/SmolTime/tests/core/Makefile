# The tests of the statistics, $(CORE)/. Run: make. See ../README.md.
#
# make             what a change should pass before it is committed: test, fuzz, static, table-check, bench-check, clock-check
#
# make test        unit tests for each module, under the address and undefined-behaviour sanitisers
# make fuzz        any calls with any values, under the same.  make fuzz FUZZ=100000 for longer
# make static      every warning, two compilers, cppcheck, and that the library keeps no state and allocates nothing
# make bench       one server's line in 9 scenarios.  make bench SEEDS=41 for other random numbers
# make bench-check the same, both sets, against the limits beside the scenarios
# make clock       all three modules together, in 19 scenarios.  make clock RUNS=1000 for other random numbers
# make clock-check fewer runs of those, against the limits beside the scenarios
#
# make test-32bit  the unit tests and the property test on an emulated 32-bit ARM with no floating-point unit
# make esp32       tests, code size, stack and instruction count on Espressif's emulated ESP32. Needs its tools:
#                  make esp32-tools fetches them, about 190 MB
# make valgrind    the unit tests under valgrind
# make coverage    which lines and branches the tests reach
# make libfuzzer   clang's fuzzer, which looks for new paths.  make libfuzzer SECONDS=600
# make table       writes the Student's t table again.  make table-check only compares
#
# FLAGS adds compiler flags, such as FLAGS=-DLINE_ICI_WIDTH=1.1
CORE = ../../src/core
CC = gcc
CXX = g++
CLANG = clang
STRICT = -std=c99 -Wall -Wextra -pedantic
STRICTER = $(STRICT) -Wconversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wundef -Wvla -Werror
SANITISE = -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined
FLAGS =
SEEDS = 1
RUNS = 1
FUZZ = 20000
SECONDS = 60
ARM = arm-linux-gnueabi-gcc
QEMU = qemu-arm
ESP_TOOLS = build/esp32-tools
ESP_CC = $(ESP_TOOLS)/xtensa-esp-elf/bin/xtensa-esp32-elf-gcc
ESP_LINK = -lm -specs=sim.elf.specs -specs=sys.qemu.specs
ESP_RUN = timeout 900 $(ESP_TOOLS)/qemu/bin/qemu-system-xtensa -M esp32 -m 4M -nographic -semihosting -no-reboot

SRC = $(CORE)/smol_time_line.c $(CORE)/smol_time_combine.c $(CORE)/smol_time_poll.c
ALL = $(SRC) $(CORE)/smol_time_line.h $(CORE)/smol_time_line_t.h $(CORE)/smol_time_combine.h $(CORE)/smol_time_poll.h
UNITS = test_line test_combine test_poll

.PHONY: check test fuzz static bench bench-check clock clock-check test-32bit esp32 esp32-tools valgrind coverage \
        libfuzzer table table-check clean

check: test fuzz static table-check bench-check clock-check

build:
	@mkdir -p build

test: $(ALL) | build
	@set -e; for t in $(UNITS); do \
	    $(CC) $(STRICT) $(FLAGS) $(SANITISE) $$t.c -lm -o build/$$t; build/$$t; done

fuzz: $(ALL) | build
	$(CC) $(STRICT) $(FLAGS) $(SANITISE) -I$(CORE) fuzz.c $(SRC) -lm -o build/fuzz
	build/fuzz $(FUZZ)

static: $(ALL) | build
	@set -e; for f in $(SRC); do for c in $(CC) $(CLANG); do for o in -O0 -O2 -O3; do \
	    $$c $(STRICTER) $(FLAGS) $$o -I$(CORE) -c $$f -o build/strict.o; done; done; done
	@set -e; for h in line combine poll; do echo "#include \"smol_time_$$h.h\"" > build/header.cpp; \
	    $(CXX) -std=c++11 -Wall -Wextra -pedantic -Werror -I$(CORE) -fsyntax-only build/header.cpp; done
	cppcheck --quiet --std=c99 --enable=warning,style,performance,portability --inconclusive --error-exitcode=1 \
	    --suppress=missingIncludeSystem --suppress=variableScope -I$(CORE) $(SRC)
	sh tools/check_symbols.sh "$(CC)" $(SRC)

build/bench_line: bench_line.cpp $(ALL) | build
	$(CC) $(STRICT) $(FLAGS) -O2 -I$(CORE) -c $(CORE)/smol_time_line.c -o build/smol_time_line.o
	$(CXX) -O2 -std=c++17 -I$(CORE) bench_line.cpp build/smol_time_line.o -o $@

bench: build/bench_line
	build/bench_line $(SEEDS)

bench-check: build/bench_line
	build/bench_line check

clock: $(ALL) | build
	$(CC) $(STRICT) $(FLAGS) -O2 sim_clock.c -lm -o build/sim_clock
	build/sim_clock $(RUNS)

clock-check: $(ALL) | build
	$(CC) $(STRICT) $(FLAGS) -O2 sim_clock.c -lm -o build/sim_clock
	build/sim_clock check

test-32bit: $(ALL) | build
	@set -e; for t in $(UNITS); do \
	    $(ARM) $(STRICT) $(FLAGS) -O2 -static $$t.c -lm -o build/$$t.arm; $(QEMU) build/$$t.arm; done
	$(ARM) $(STRICT) $(FLAGS) -O2 -static -I$(CORE) fuzz.c $(SRC) -lm -o build/fuzz.arm
	$(QEMU) build/fuzz.arm 1000

esp32-tools:
	sh tools/get_esp32.sh $(ESP_TOOLS)

# test_line is left to test-32bit: its millions of distances take too long here.
esp32: $(ALL) | build
	@set -e; for m in line combine poll; do \
	    $(ESP_CC) $(STRICT) $(FLAGS) -Werror -Os -I$(CORE) -c $(CORE)/smol_time_$$m.c -o build/$$m.esp32.o; done
	$(ESP_TOOLS)/xtensa-esp-elf/bin/xtensa-esp32-elf-size build/line.esp32.o build/combine.esp32.o build/poll.esp32.o
	$(ESP_CC) -std=gnu99 -Wall -Wextra -Werror $(FLAGS) -O2 -I$(CORE) target.c $(SRC) $(ESP_LINK) -o build/target.elf
	$(ESP_RUN) -icount shift=0 -kernel build/target.elf
	@set -e; for t in test_combine test_poll; do \
	    $(ESP_CC) $(STRICT) $(FLAGS) -O2 $$t.c $(ESP_LINK) -o build/$$t.elf; $(ESP_RUN) -kernel build/$$t.elf; done
	$(ESP_CC) $(STRICT) $(FLAGS) -O2 -DFUZZ_RUNS=200 -I$(CORE) fuzz.c $(SRC) $(ESP_LINK) -o build/fuzz.elf
	$(ESP_RUN) -kernel build/fuzz.elf

valgrind: $(ALL) | build
	@set -e; for t in $(UNITS); do $(CC) $(STRICT) $(FLAGS) -g -O1 $$t.c -lm -o build/$$t.plain; \
	    valgrind --quiet --error-exitcode=1 --leak-check=full build/$$t.plain; done

coverage: $(ALL)
	sh tools/coverage.sh "$(CC)"

libfuzzer: $(ALL) | build
	$(CLANG) $(STRICT) $(FLAGS) -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -DLIBFUZZER \
	    -I$(CORE) fuzz.c $(SRC) -lm -o build/libfuzzer
	@mkdir -p build/corpus
	build/libfuzzer -max_total_time=$(SECONDS) -max_len=4096 -print_final_stats=1 -artifact_prefix=build/ build/corpus

table:
	python3 tools/make_t_table.py > $(CORE)/smol_time_line_t.h

table-check: | build
	python3 tools/make_t_table.py > build/smol_time_line_t.h
	cmp build/smol_time_line_t.h $(CORE)/smol_time_line_t.h

clean:
	rm -rf build
