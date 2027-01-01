/* The tables gen_isa.py derives from the spec against the instructions themselves: each tile
 * and constant form has to compute what the instruction's sem computes.  Needs neither
 * RISC-V tools nor the analyzer, so it is part of `make test`. */
#include <cstring>
#include <random>
#include "../ir.cc"
#include "../isa.hh"

static uint32_t tree(const isa_tile_t &t, size_t &n, size_t &k, uint32_t a, uint32_t b) {
  const int o = t.pat.at(n++);
  if(o < 0) {
    return o == LEAF_A ? a : o == LEAF_B ? b : t.k.at(k++);
  }
  const uint32_t x = tree(t, n, k, a, b);
  return eval(static_cast<op_t>(o), x, o == SEXT8 or o == SEXT16 ? 0 : tree(t, n, k, a, b), 0, 0);
}

int main() {
  static const uint32_t C[] = {0, 1, 2, 31, 32, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000U, 0xffffff80U, 0xffff8000U, ~0U};
  std::mt19937 rng(1);
  auto val = [&]() { return rng() % 2 ? static_cast<uint32_t>(rng()) : C[rng() % 16]; };
  std::map<std::string, int> op;
  int bad = 0;
  for(auto &x : ISA_NAME) {
    op[x.second] = x.first;
  }
  op["zext8"] = op["zext16"] = -1;		/* only ever a constant form */
  for(int i = 0; i < 20000; i++) {
    const uint32_t a = val(), b = val();
    for(const isa_tile_t &t : ISA_TILES) {
      size_t n = 0, k = 0;
      bad += tree(t, n, k, a, b) != eval(static_cast<op_t>(t.op), a, b, 0, 0) or n != t.pat.size();
    }
    for(const isa_const_t &t : ISA_CONST) {
      const int o = op.at(t.name);
      const uint32_t want = eval(static_cast<op_t>(t.op), a, t.k, 0, 0);
      bad += o < 0 ? t.op != AND or t.k != (strcmp(t.name, "zext8") ? 0xffffU : 0xffU) : eval(static_cast<op_t>(o), t.z == 1 ? 0 : a, t.z == 1 ? a : 0, 0, 0) != want;
    }
  }
  printf("rvopt tables: %zu tiles, %zu constant forms, %d wrong\n", ISA_TILES.size(), ISA_CONST.size(), bad);
  return bad or ISA_TILES.size() < 10 or ISA_IMM.size() < 9;
}
