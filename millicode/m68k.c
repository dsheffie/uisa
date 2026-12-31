// The 68040's millicode: one compilation unit, so that registers are
// allocated across every call and the shared functions exist once.
//
// The m68k core knows some routines by their place in the image: get_ext up
// to dbcc is address calculation (ea.c), exception up to trap is exception
// entry (exception.c). Functions are emitted in this order.
#include "common.c"
#include "ea.c"
#include "integer.c"
#include "system.c"
#include "exception.c"
#include "bfwrite.c"
#include "bitfield.c"
#include "divide.c"
#include "mmu.c"
#include "uncached.c"
#include "chkpack.c"
#include "fpd.c"
