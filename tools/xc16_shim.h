/*
 * Included first by tools/dspic_compile_check.py, so host gcc can read the
 * dsPIC sources and the XC16 headers: XC16's extensions it does not have.
 * Ours; the XC16 and device headers themselves are used where installed.
 */
#ifndef XC16_SHIM_H
#define XC16_SHIM_H

// Address-space qualifiers (libpic30.h, the device header's configuration
// words): plain data to host gcc.
#define __prog__
#define __eds__
#define __psv__
#define __pack_upper_byte

// x86 gcc has an "interrupt" attribute of its own, with rules for the
// arguments that an XC16 handler (void f(void)) breaks. Renamed, it is an
// unknown attribute, which -w passes over.
#define interrupt xc16_interrupt

#endif // XC16_SHIM_H
