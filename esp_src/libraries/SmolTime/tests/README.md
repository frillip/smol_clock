# Tests

They run on a PC, not on an ESP32. On Ubuntu they need `gcc g++ make`, and `clang cppcheck` for all of the statistics'.

```sh
make -C tests          # the client, a few seconds
make -C tests/core     # the statistics, about a minute and a half
```

**The client's** (`tests/`) are built with fakes for the network and the timer (`stubs/`): which servers are chosen, the
clock model, packets, the built-in server lookup, and the client by itself. They also check that the library includes no
header from outside it.

**The statistics'** (`tests/core/`) are unit tests, a property test that makes any calls with any values, and two
simulations with limits on the error: one server's line in 9 scenarios, and a whole clock in 19. The first lines of its
`Makefile` list the rest: valgrind, coverage, a 32-bit ARM and Espressif's emulated ESP32.

GitHub runs all of it on every push, and clang's fuzzer for half an hour every Monday.

**Not tested here:** the task that polls and the PPS (`smol_time_request.cpp`, `smol_time_pps.cpp`), which need a real ESP32.
