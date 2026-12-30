#!/bin/sh
# Lines and branches of src/core/ that the unit tests and the property test reach. Fails under 98 % of lines.
#   tools/coverage.sh gcc
set -e
cc=$1
root=$(pwd)
core=$(cd ../../src/core && pwd)
rm -rf build/coverage
mkdir -p build/coverage
cd build/coverage
for t in test_line test_combine test_poll; do
    "$cc" -std=c99 -O0 --coverage "$root/$t.c" -lm -o "$t"
    ./"$t" > /dev/null
done
"$cc" -std=c99 -O0 --coverage -I"$core" "$root/fuzz.c" "$core"/*.c -lm -o fuzz
./fuzz 2000 > /dev/null
# The unit tests include the library, so its lines are counted in several objects. lcov adds them up.
lcov --quiet --capture --directory . --rc lcov_branch_coverage=1 --rc branch_coverage=1 --ignore-errors deprecated,mismatch \
    --output-file all.info
lcov --quiet --extract all.info "$core/*" --rc branch_coverage=1 --ignore-errors deprecated --output-file src.info
awk -F: '
    /^SF/  { n = split($2, part, "/"); name = part[n] }
    /^LF/  { lines = $2; f += $2 }
    /^LH/  { hit = $2; h += $2 }
    /^BRF/ { branches = $2; bf += $2 }
    /^BRH/ { taken = $2; bh += $2 }
    /^end_of_record/ { printf "%-22s %5.1f %% of %3d lines  %5.1f %% of %3d branches\n",
                       name, 100 * hit / lines, lines, 100 * taken / branches, branches }
    END { printf "%-22s %5.1f %% of %3d lines  %5.1f %% of %3d branches\n", "all", 100 * h / f, f, 100 * bh / bf, bf
          exit h < 0.98 * f }' src.info
