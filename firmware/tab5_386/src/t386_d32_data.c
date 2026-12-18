// DOS/32A's image (t386_d32.h, t386_dos32a_exe.h), in flash: read once, at the start of a program whose extender is
// swapped. As a constant of t386_i386.c it lay in PSRAM beside the emulator's code (tools/xip.ld), 27 KB of the
// 960 KB there is room for (xip.h).
#define T386_D32_DATA
#include "t386_dos32a_exe.h"
