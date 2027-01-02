/* A linked big-endian RV32 ELF, with its relocations kept (ld -q): the structure
 * follows rv32-bt's loadelf.cc; the relocations tell code addresses from numbers. */
#include <cstring>
#include <elf.h>
#include <fstream>
#include <iterator>
#include "ir.hh"

static inline uint32_t be(uint32_t x) { return __builtin_bswap32(x); }
static inline uint16_t be(uint16_t x) { return __builtin_bswap16(x); }

void load_elf(const char *name, prog_t &p) {
  std::ifstream in(name, std::ios::binary);
  std::vector<char> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const Elf32_Ehdr *eh = reinterpret_cast<Elf32_Ehdr*>(buf.data());
  if(buf.size() < sizeof(*eh) or memcmp(eh->e_ident, ELFMAG, 4) or eh->e_ident[EI_DATA] != ELFDATA2MSB or (be(eh->e_machine) != EM_RISCV and be(eh->e_machine) != EM_68K)) {
    fprintf(stderr, "%s: not a big-endian RV32 or 68k ELF\n", name);
    exit(-1);
  }
  p.m68k = be(eh->e_machine) == EM_68K;
  p.mem.assign(1 << 24, 0);
  p.entry = be(eh->e_entry);
  const Elf32_Shdr *sh = reinterpret_cast<Elf32_Shdr*>(buf.data() + be(eh->e_shoff));
  const int n = be(eh->e_shnum);
  const char *names = buf.data() + be(sh[be(eh->e_shstrndx)].sh_offset);
  const Elf32_Sym *sym = nullptr;
  const char *str = nullptr;
  int nsym = 0;
  p.data_lo = ~0U;
  for(int i = 0; i < n; i++) {
    const uint32_t a = be(sh[i].sh_addr), z = be(sh[i].sh_size), ty = be(sh[i].sh_type), fl = be(sh[i].sh_flags);
    if(ty == SHT_SYMTAB) {
      sym = reinterpret_cast<const Elf32_Sym*>(buf.data() + be(sh[i].sh_offset));
      nsym = z / sizeof(Elf32_Sym);
      str = buf.data() + be(sh[be(sh[i].sh_link)].sh_offset);
    }
    if(not(fl & SHF_ALLOC) or z == 0) {
      continue;
    }
    if(ty != SHT_NOBITS) {
      memcpy(p.mem.data() + a, buf.data() + be(sh[i].sh_offset), z);
    }
    if(fl & SHF_EXECINSTR) {
      p.text_lo = a;
      p.text_hi = a + z;
    }
    else {
      p.data_lo = std::min(p.data_lo, a);
      p.data_hi = std::max(p.data_hi, a + z);
      if(strcmp(names + be(sh[i].sh_name), ".rodata") == 0) {
        p.ro_lo = a;
        p.ro_hi = a + z;
      }
    }
  }
  if(p.entry < p.text_lo or p.entry >= p.text_hi) {
    fprintf(stderr, "%s: no code at its entry point\n", name);
    exit(-1);
  }
  if(p.data_hi == 0) {				/* no data: leave room for the code to grow, and for tables */
    p.data_lo = p.data_hi = (p.text_hi + 0x18000) & ~0xfffU;
  }
  if(p.ro_hi == 0 or p.ro_lo != p.data_lo) {	/* gf2.cc puts its tables just below ro_lo, so that has to be the bottom */
    p.ro_lo = p.ro_hi = p.data_lo & ~3U;
  }
  auto in_text = [&](uint32_t a) { return a >= p.text_lo and a < p.text_hi; };
  for(int i = 0; i < nsym; i++) {
    if(ELF32_ST_TYPE(sym[i].st_info) == STT_FUNC and in_text(be(sym[i].st_value))) {
      p.funcs[be(sym[i].st_value)] = str + be(sym[i].st_name);
    }
  }
  p.funcs[p.entry] = "_start";
  for(auto it = p.funcs.begin(); it != p.funcs.end(); ++it) {
    auto nx = std::next(it);
    p.fsize[it->first] = (nx == p.funcs.end() ? p.text_hi : nx->first) - it->first;
  }
  for(int i = 0; i < n; i++) {
    if(be(sh[i].sh_type) != SHT_RELA) {
      continue;
    }
    const Elf32_Rela *r = reinterpret_cast<const Elf32_Rela*>(buf.data() + be(sh[i].sh_offset));
    for(size_t k = 0; k < be(sh[i].sh_size) / sizeof(*r); k++) {
      const uint32_t info = be(r[k].r_info), v = be(sym[ELF32_R_SYM(info)].st_value) + be(static_cast<uint32_t>(r[k].r_addend)), at = be(r[k].r_offset);
      if(not(in_text(v))) {
        continue;
      }
      if(ELF32_R_TYPE(info) == (p.m68k ? R_68K_32 : R_RISCV_32) and not(in_text(at)) and at >= p.data_lo and at < p.data_hi) {
        p.code_ptrs[at] = v;
      }
      if(ELF32_R_TYPE(info) == (p.m68k ? R_68K_32 : R_RISCV_LO12_I) and in_text(at)) {
        p.code_lo[at] = v;
      }
    }
  }
}
