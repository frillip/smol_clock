#!/usr/bin/env python3
"""Writes src/core/smol_time_line_t.h: Student's t, two-sided 99.9 %, for 1 to 46 degrees of freedom.

For whole degrees of freedom the distribution is a finite sum of powers of a cosine: Abramowitz and
Stegun, Handbook of Mathematical Functions (1964), 26.7.3 and 26.7.4. No statistics package is needed.
    make table
"""
import math

TWO_SIDED = 0.999
MOST = 46  # 48 samples held, less two


def inside(t, dof):
    """The share of the distribution between -t and +t."""
    angle = math.atan(t / math.sqrt(dof))
    c, s = math.cos(angle), math.sin(angle)
    if dof % 2:
        term, total = c, 0.0
        for k in range(1, dof - 1, 2):
            total += term
            term *= c * c * (k + 1) / (k + 2)
        return 2 / math.pi * (angle + s * total)
    term, total = 1.0, 0.0
    for k in range(0, dof - 1, 2):
        total += term
        term *= c * c * (k + 1) / (k + 2)
    return s * total


def quantile(dof):
    low, high = 0.0, 1e4
    for _ in range(200):
        middle = (low + high) / 2
        if inside(middle, dof) < TWO_SIDED:
            low = middle
        else:
            high = middle
    return high


print("// Made by tests/core/tools/make_t_table.py. Do not edit.")
print("// Student's t, two-sided 99.9 %, by degrees of freedom from 1.")
print("#ifndef SMOL_TIME_LINE_T_H")
print("#define SMOL_TIME_LINE_T_H")
print()
print("#define LINE_T_MOST %d" % MOST)
print()
print("static const float line_t_999[LINE_T_MOST] =")
print("{")
values = ["%.3ff" % (math.ceil(quantile(d) * 1000) / 1000) for d in range(1, MOST + 1)]
for i in range(0, MOST, 8):
    print("    " + ", ".join(values[i:i + 8]) + ",")
print("};")
print()
print("#endif")
