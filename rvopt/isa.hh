#ifndef __ISA_HH__
#define __ISA_HH__
/* The instruction set as the optimizer sees it: generated from spec/uisa.yaml by gen_isa.py */
#include "ir.hh"

struct isa_imm_t {			/* a mnemonic whose immediate goes from lo to hi */
  const char *name;
  int lo, hi;
  bool fits(int64_t v) const { return v >= lo and v <= hi; }
};
struct isa_const_t {			/* op with constant k is name with x0 as source z (0: one source) */
  int op;
  uint32_t k;
  const char *name;
  int z;
};
enum { LEAF_A = -1, LEAF_B = -2, LEAF_K = -3 };
struct isa_tile_t {			/* op does all of pat: a tree in prefix order, its constants in k */
  int op;
  std::vector<int> pat;
  std::vector<uint32_t> k;
};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"	/* not every user needs every table */
#define ISA_TABLES
#include "rvopt_isa.inc"
#undef ISA_TABLES
#pragma GCC diagnostic pop
#endif
