#ifndef __IR_HH__
#define __IR_HH__
/* The optimizer's IR: SSA over uisa operations, 32-bit values, executable
 * (interp.cc), so each pass can be checked by running the program. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#define IR_OPS(X) \
  X(ADD) X(SUB) X(AND) X(OR) X(XOR) X(SLL) X(SRL) X(SRA) X(SLT) X(SLTU) \
  X(MUL) X(MULH) X(MULHU) X(DIV) X(DIVU) X(REM) X(REMU) X(ANDN) X(ORN) \
  X(MIN) X(MAX) X(MINU) X(MAXU) X(ROL) X(ROR) X(SH1) X(SH2) X(SH3) \
  X(CZEQZ) X(CZNEZ) X(CLZ) X(CTZ) X(CPOP) X(REV8) X(SEXT8) X(SEXT16) \
  X(BFU) X(BFS) X(MRG8) X(MRG16) X(ADDW) X(SH1W) X(SH2W) X(SH3W) X(SUBW) X(SEL) \
  X(CONST) X(FADDR) X(PARAM) X(UNDEF) X(PHI) X(COPY) X(PROJ) X(LOAD) X(STORE) X(CALL) \
  X(BR) X(JMP) X(RET) X(HALT)
enum op_t {
#define X(n) n,
  IR_OPS(X)
#undef X
  NUM_OPS
};
extern const char *g_op_names[];

enum cond_t {EQ, NE, LT, GE, LTU, GEU};
enum {M8U, M8S, M16U, M16S, M32};	/* memory kinds; stores use the unsigned ones */
static inline int mem_bytes(int k) { return k <= M8S ? 1 : k <= M16S ? 2 : 4; }

struct blk_t;
struct fn_t;

/* SH1..3: s0 + (s1 << n).  BFU/BFS: field of width bb at bit aa (from bit 0) of s0.
 * SEL: cond(s0,s1) ? s2 : s3.  LOAD: [s0+imm].  STORE: [s0+imm] = s1.
 * PARAM/PROJ: register number in imm.  CALL: a0..a7, sp [, target].
 * RET: a0, a1, a2, ra [, sp, s0..s11 until the frame is cleaned up]; RV32 code leaves a2 undefined. */
struct ins_t {
  op_t op;
  std::vector<ins_t*> s;
  int64_t imm = 0;
  int aa = 0, bb = 0;		/* field position/width, memory kind in aa, condition in aa */
  fn_t *fn = nullptr;		/* FADDR, direct CALL */
  blk_t *blk = nullptr;
  ins_t *fwd = nullptr;		/* replaced by */
  int id = 0;
  uint32_t pc = 0;
  ins_t(op_t op, std::vector<ins_t*> s = {}, int64_t imm = 0) : op(op), s(std::move(s)), imm(imm) {}
  bool is_const() const { return op == CONST; }
  bool is_const(uint32_t v) const { return op == CONST and static_cast<uint32_t>(imm) == v; }
  uint32_t cval() const { return static_cast<uint32_t>(imm); }
  bool pure() const { return op <= UNDEF or op == COPY; }
  bool is_term() const { return op >= BR; }
  bool has_val() const { return op < STORE; }
};

struct blk_t {
  std::vector<ins_t*> ins;	/* phis first, terminator last */
  std::vector<blk_t*> preds, succs;	/* BR: succs[0] taken, [1] not; phi sources follow preds */
  blk_t *idom = nullptr;
  int id = 0, rpo = 0, depth = 0;
  double w = 0, wt = 0, mis = 0;	/* profile: runs, times taken, mispredicts of a model predictor */
  ins_t *term() const { return ins.back(); }
  double wsucc(size_t i) const { return succs.size() < 2 ? w : i ? w - wt : wt; }
};

struct fn_t {
  std::string name;
  uint32_t addr = 0;
  std::vector<blk_t*> blks;	/* blks[0] is the entry */
  int frame = 0;		/* bytes below the incoming sp */
  std::vector<std::pair<int, int>> frames;	/* [lo, hi) from the incoming sp: its own frame, then inlined functions' */
  std::set<int> unused;		/* words of it that held registers now saved nowhere */
  int gear = 0;			/* how hard to work on it, from the profile */
  bool addr_taken = false, dead = false;
  int in_args = 0;		/* how far above its sp it reads or writes; ALL_ARGS if it takes an address there */
  int own_args = 0;		/* 68k: bytes from its sp up that are its to write: return address, arguments */
  std::map<int, ins_t*> params;
  blk_t *entry() const { return blks.at(0); }
  blk_t *new_blk() {
    blk_t *b = new blk_t;
    blks.push_back(b);
    return b;
  }
};

static const int ALL_ARGS = 1 << 20;

struct prog_t {
  bool m68k = false;
  std::map<uint32_t, int> split;		/* 68k: pc of an access seen misaligned -> the alignment it does have */
  std::set<uint32_t> returns;			/* 68k: functions that can */
  bool resplit = false;			/* and the run found a new one */
  std::vector<uint8_t> mem, train;	/* big-endian image; the same with the training input's data */
  uint32_t text_lo = 0, text_hi = 0, data_lo = 0, data_hi = 0, ro_lo = 0, ro_hi = 0, entry = 0;
  std::map<uint32_t, std::string> funcs;	/* address -> name */
  std::map<uint32_t, uint32_t> fsize, code_ptrs;	/* data word -> text address */
  std::set<uint32_t> code_lui;	/* lui/addi whose relocation names code */
  std::map<uint32_t, uint32_t> code_lo;		/* addi pc -> text address */
  std::vector<fn_t*> fns;
  uint32_t stack = 0xffff0;			/* sp, as the entry code sets it */
  std::set<std::pair<uint32_t, uint32_t>> sps;	/* (function, sp it's entered with) in the RV32 program */
  std::set<uint32_t> end_ptrs;		/* data words that hold a function's address when it ends */
  fn_t *find(uint32_t a) const {
    for(fn_t *f : fns) {
      if(f->addr == a) {
        return f;
      }
    }
    return nullptr;
  }
};

uint32_t eval(op_t op, uint32_t a, uint32_t b, int aa, int bb);
bool cond_eval(int c, uint32_t a, uint32_t b);
bool is_comm(op_t op);

/* ir.cc */
void renumber(fn_t *f);			/* drops unreachable blocks, sets rpo order and ids */
void dominators(fn_t *f);
bool dominates(const blk_t *a, const blk_t *b);
void resolve(fn_t *f);			/* applies fwd */
bool dce(fn_t *f);
void remove_edge(blk_t *p, size_t si);	/* drops p's si-th successor edge */
void verify(const fn_t *f, const char *when);
void dump(const fn_t *f, FILE *fp);
struct loop_t {
  blk_t *head;
  std::set<blk_t*> body;
  loop_t *parent = nullptr;
};
std::vector<loop_t*> loops(fn_t *f);	/* needs dominators; innermost first */

/* elf.cc, lift.cc */
void load_elf(const char *name, prog_t &p);
void lift(prog_t &p);
void lift68k(prog_t &p, fn_t *f, uint32_t size);	/* lift68k.cc */

/* interp.cc */
struct run_t {
  uint64_t uops = 0;
  uint32_t a2 = 0, sum = 0;
  bool ok = false;
  std::vector<uint8_t> mem;	/* as the program left it */
};
/* a checksum of the data in [lo, hi), for comparing runs */
static inline uint32_t data_sum(const uint8_t *mem, uint32_t lo, uint32_t hi) {
  uint32_t sum = 0;
  for(uint32_t a = lo & ~3U; a < hi; a += 4) {
    uint32_t v = mem[a] << 24 | mem[a + 1] << 16 | mem[a + 2] << 8 | mem[a + 3];
    sum = (sum ^ v) * 0x01000193 + 1;
  }
  return sum;
}
std::vector<int> escapes(const fn_t *f);
bool pinned(const std::pair<int, int> &frame, const std::vector<int> &esc);
run_t run(prog_t &p, bool profile, bool sps = false);	/* profile: on the training data, filling w, wt, mis */

/* opt.cc, gf2.cc, mach.cc */
struct opts_t {
  int gear = 3;			/* highest gear allowed */
  bool verbose = false;
  int keep = 12;			/* registers functions called through pointers leave alone */
  double mispredict = 14;	/* cycles */
  std::string select = "tree";	/* single: RV32IM operations one at a time; tree: the spec's tiles */
  std::string cones, sketch;	/* expressions for sketch.py to write; its answers to use */
  std::set<std::string> off;	/* passes to leave out */
  std::set<std::string> whole;	/* functions to inline nothing into */
  bool on(const char *n) const { return not(off.count(n)); }
};
extern opts_t g_opt;
void optimize(prog_t &p);
bool simplify(fn_t *f, prog_t &p);
bool gf2(fn_t *f, prog_t &p);
std::set<std::string> emit(prog_t &p, const char *name);	/* returns the functions that didn't fit in their frames */
#endif
