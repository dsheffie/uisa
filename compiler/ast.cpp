/* ast.cpp: semantic analysis and TAC generation for the millicode C subset.
 *
 * Each AST node emits its own TAC, straight into basic blocks (no labels to
 * split on later). C's integer
 * promotions and the usual arithmetic conversions are applied here, so the
 * TAC only ever sees canonical 32-bit values.
 *
 * u64/s64 values are lowered here to pairs of 32-bit words (EV::op low,
 * EV::hi high; a variable is two source variables), so SSA construction,
 * allocation and emission need nothing new: add/sub propagate the carry with
 * sltu, mul uses mulhu, shifts by a variable count are branch-free, division
 * is an inline shift-subtract loop, and comparisons test the high words
 * first. A 64-bit argument takes two parameter registers and a 64-bit result
 * comes back in two (Call + CallRes).
 */
#include "ast.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <set>

#include "backend.h"
#include "errors.h"

int Type::words() const {
  if (ptr) return 1;
  if (arr) return std::max(arrLen, 0) * sub->words();   // an array field's elements
  if (isVoid) return 0;
  if (sd) {
    int n = 0;
    for (auto &f : sd->fields) n += f.second.words();
    return n;
  }
  return bits == 64 ? 2 : 1;
}

std::string Type::str() const {
  if (ptr) return sub->str() + " *";
  if (arr) return sub->str() + "[" + (arrLen < 0 ? std::string() : std::to_string(arrLen)) + "]";
  if (isVoid) return "void";
  if (sd) return "struct " + sd->name;
  return std::string(sign ? "s" : "u") + std::to_string(bits);
}

static int alignUp(int v, int a) { return (v + a - 1) / a * a; }

int alignOf(const Type &t) {
  if (t.ptr) return 4;
  if (t.arr) return alignOf(*t.sub);
  if (t.sd) {
    int a = 1;
    for (auto &f : t.sd->fields) a = std::max(a, alignOf(f.second));
    return a;
  }
  if (t.isVoid) return 1;
  return std::min(t.bits / 8, 4);
}

int sizeOf(const Type &t) {
  if (t.ptr) return 4;
  if (t.arr) return std::max(t.arrLen, 0) * sizeOf(*t.sub);
  if (t.sd) {
    int off = 0;
    for (auto &f : t.sd->fields) off = alignUp(off, alignOf(f.second)) + sizeOf(f.second);
    return alignUp(off, alignOf(t));
  }
  if (t.isVoid) return 1;
  return t.bits / 8;
}

static int fieldOffset(const StructDef *sd, int k) {
  int off = 0;
  for (int i = 0; i <= k; i++) {
    off = alignUp(off, alignOf(sd->fields[i].second));
    if (i < k) off += sizeOf(sd->fields[i].second);
  }
  return off;
}

bool hasArray(const Type &t) {
  if (t.arr) return true;
  if (!t.isStruct()) return false;
  for (auto &f : t.sd->fields)
    if (hasArray(f.second)) return true;
  return false;
}

// Aggregates as values: a struct is its fields; an array (only ever a struct
// field when it is a value) is its elements.
static bool isAggregate(const Type &t) { return t.isStruct() || t.isArray(); }
static int nParts(const Type &t) { return t.isStruct() ? (int)t.sd->fields.size() : std::max(t.arrLen, 0); }
static const Type &partType(const Type &t, int k) { return t.isStruct() ? t.sd->fields[k].second : *t.sub; }
static int partOffset(const Type &t, int k) { return t.isStruct() ? fieldOffset(t.sd, k) : k * sizeOf(*t.sub); }
static std::string partName(const Type &t, int k) {
  return t.isStruct() ? "." + t.sd->fields[k].first : "[" + std::to_string(k) + "]";
}

// ---------------------------------------------------------------------------
// code generation context
// ---------------------------------------------------------------------------
struct Sym {
  Reg *var = nullptr;
  Reg *varHi = nullptr;     // 64-bit variables: the high word
  Type ty;
  bool isConst = false;
  uint64_t cval = 0;        // constants: the value, extended per its type
  std::vector<Sym> fields;  // struct variables: one per field
  Sym *alias = nullptr;     // reference parameters: the caller's variable
  // program mode: an object in memory (globals, arrays, address-taken
  // locals) at the absolute address `addr` or in frame object `fobj`
  bool mem = false;
  int32_t addr = 0;
  int fobj = -1;
};

// Program-mode features in millicode: report and tell the caller to stop.
static bool progOnly(int line, const char *what) {
  if (g_program) return false;
  error(line, "%s: only available with --program", what);
  return true;
}

// One inline expansion in progress.
struct InlineFrame {
  FnDecl *fd;
  Sym ret;                  // where `return` puts the value
  BasicBlock *join;         // where `return` goes
};

// goto labels of one function body or one inline expansion
struct LabelInfo { BasicBlock *b = nullptr; bool defined = false; int line = 0; };
using LabelMap = std::map<std::string, LabelInfo>;
static void checkLabels(LabelMap &m);

struct SwitchCtx {
  std::map<CaseLabel *, BasicBlock *> blocks;
};

class CG {
 public:
  Program *prog = nullptr;
  FnDecl *fd = nullptr;
  Function *fn = nullptr;
  BasicBlock *cur = nullptr;
  std::vector<std::map<std::string, Sym>> scopes;
  std::map<std::string, FnDecl *> fns;
  std::vector<BasicBlock *> breaks, conts;
  std::vector<SwitchCtx *> switches;
  std::vector<InlineFrame *> inl;   // inline expansions, innermost last
  FnDecl *rootFd = nullptr;         // the function being compiled (inline bodies included)
  size_t floor = 1;                 // innermost scope a body may see (below it: only globals)
  LabelMap *labels = nullptr;       // goto labels of the body being generated
  int line = 0;
  std::map<FnDecl *, std::set<std::string>> addrTaken;   // program mode: locals whose address is taken
  Reg *sretPtr = nullptr;           // program mode: where a large result goes

  Instr *emit(Instr *i) {
    i->line = line;
    if (!fn) {
      error(line, "not a constant expression");
      return i;
    }
    if (cur->terminated()) cur = fn->newBlock("dead");
    cur->ins.push_back(i);
    return i;
  }
  BasicBlock *block(const char *n) { return fn->newBlock(n); }
  void jmp(BasicBlock *t) {
    if (!fn) return;
    if (cur->terminated()) return;
    Instr *i = new Instr(Op::Jmp);
    i->t = t;
    emit(i);
  }
  void br(Cond c, Operand a, Operand b, BasicBlock *t, BasicBlock *f) {
    if (a.isImm() && b.isImm()) {
      jmp(evalCond(c, a.imm, b.imm) ? t : f);
      return;
    }
    Instr *i = new Instr(Op::Br);
    i->cond = c;
    i->a = {a, b};
    i->t = t;
    i->f = f;
    emit(i);
  }
  Reg *temp() { return fn->newReg("t"); }
  Reg *var(const std::string &n) {
    Reg *r = fn->newReg(n);
    r->isVar = true;
    return r;
  }
  Operand bin(Op op, Operand a, Operand b) {
    Instr *i = new Instr(op);
    i->dst = temp();
    i->a = {a, b};
    emit(i);
    return Operand::reg(i->dst);
  }
  void copy(Reg *dst, Operand src) {
    Instr *i = new Instr(Op::Copy);
    i->dst = dst;
    i->a = {src};
    emit(i);
  }
  // An inlined body sees its own scopes and the globals, not its caller's.
  Sym *lookup(const std::string &n) {
    for (int i = (int)scopes.size() - 1; i >= 0; i--) {
      if (i > 0 && (size_t)i < floor) i = 0;
      auto it = scopes[i].find(n);
      if (it != scopes[i].end()) {
        Sym *s = &it->second;
        while (s->alias) s = s->alias;
        return s;
      }
    }
    return nullptr;
  }
  void declare(const std::string &n, const Sym &s, int ln) {
    if (scopes.back().count(n)) error(ln, "'%s' redeclared in the same scope", n.c_str());
    scopes.back()[n] = s;
  }
  void endWithDeadBlock() {
    if (fn) cur = fn->newBlock("dead");
  }
};

static Type promote(Type t) { return t.bits < 32 ? Type::s32() : t; }
// C's usual arithmetic conversions; s64 holds every u32, so s64 op u32 is s64
static Type common(Type a, Type b) {
  a = promote(a);
  b = promote(b);
  if (a.is64() || b.is64()) return Type(64, !((a.is64() && !a.sign) || (b.is64() && !b.sign)));
  return (!a.sign || !b.sign) ? Type::u32() : Type::s32();
}

static int32_t canon(uint32_t v, Type t) {
  if (t.bits >= 32) return (int32_t)v;
  uint32_t m = (1u << t.bits) - 1;
  v &= m;
  if (t.sign && (v >> (t.bits - 1))) v |= ~m;
  return (int32_t)v;
}

static void needValue(const EV &v, int line) {
  if (v.ty.isVoid) error(line, "void value used in an expression");
  else if (v.ty.isStruct()) error(line, "%s value used as a number", v.ty.str().c_str());
}

// The value of a constant, extended to 64 bits according to its type.
static uint64_t cvalOf(const EV &v) {
  if (v.ty.is64()) return ((uint64_t)(uint32_t)v.hi.imm << 32) | (uint32_t)v.op.imm;
  return v.ty.sign ? (uint64_t)(int64_t)v.op.imm : (uint64_t)(uint32_t)v.op.imm;
}
// A constant of type t (truncated and kept canonical).
static EV constOf(uint64_t v, Type t) {
  if (t.is64()) return EV{Operand::cst((int32_t)(uint32_t)v), t, Operand::cst((int32_t)(uint32_t)(v >> 32))};
  return EV{Operand::cst(canon((uint32_t)v, t)), t};
}

// Convert a value to type `to`, keeping it canonical.
static EV constOf(uint64_t v, Type t);
static EV zeroOf(Type t);
static Type declType(CG &cg, Type t, const DeclItem &d);
static EV convert(CG &cg, EV v, Type to) {
  if (to.isStruct() || v.ty.isStruct()) {   // structs convert only to themselves
    if (!(to == v.ty)) {
      error(cg.line, "cannot convert %s to %s", v.ty.str().c_str(), to.str().c_str());
      return zeroOf(to);
    }
    return v;
  }
  if (to.isPtr() || v.ty.isPtr()) {   // program mode: pointers are 32-bit words
    if (to.isPtr()) {
      if (v.ty.isPtr()) return EV{v.op, to};
      needValue(v, cg.line);
      return EV{convert(cg, v, Type::u32()).op, to};
    }
    if (to.isVoid) return v;
    return convert(cg, EV{v.op, Type::u32()}, to);
  }
  needValue(v, cg.line);
  if (to.isVoid) return v;
  if (v.ty.isVoid) return constOf(0, to);
  if (v.isConst()) return constOf(cvalOf(v), to);
  if (to.is64()) {
    if (v.ty.is64()) return EV{v.op, to, v.hi};
    // narrower values are canonical 32-bit words: the high word is the sign
    Operand hi = v.ty.sign ? cg.bin(Op::Sar, v.op, Operand::cst(31)) : Operand::cst(0);
    return EV{v.op, to, hi};
  }
  Type s = v.ty.is64() ? Type::u32() : v.ty;   // 64 -> narrower: the low word, then narrow it
  if (to.bits == 32) return EV{v.op, to};
  if ((s.bits < to.bits && (!s.sign || to.sign)) || (s.bits == to.bits && s.sign == to.sign)) return EV{v.op, to};
  Op op = to.sign ? (to.bits == 8 ? Op::Sext8 : Op::Sext16) : (to.bits == 8 ? Op::Zext8 : Op::Zext16);
  Instr *i = new Instr(op);
  i->dst = cg.temp();
  i->a = {v.op};
  cg.emit(i);
  return EV{Operand::reg(i->dst), to};
}

// A 32-bit word that is nonzero exactly when the value is.
static Operand truth(CG &cg, const EV &v) {
  if (!v.ty.is64()) return v.op;
  if (v.isConst()) return Operand::cst(cvalOf(v) != 0);
  if (v.hi.isImm() && v.hi.imm == 0) return v.op;
  return cg.bin(Op::Or, v.op, v.hi);
}

static bool foldBin(Op op, uint32_t a, uint32_t b, uint32_t *r, int line) {
  int32_t sa = (int32_t)a, sb = (int32_t)b;
  switch (op) {
    case Op::Add: *r = a + b; return true;
    case Op::Sub: *r = a - b; return true;
    case Op::Mul: *r = a * b; return true;
    case Op::And: *r = a & b; return true;
    case Op::Or: *r = a | b; return true;
    case Op::Xor: *r = a ^ b; return true;
    case Op::Shl: *r = a << (b & 31); return true;
    case Op::Shr: *r = a >> (b & 31); return true;
    case Op::Sar: *r = (uint32_t)(sa >> (b & 31)); return true;
    case Op::Div: case Op::DivU: case Op::Rem: case Op::RemU:
      if (b == 0) {
        error(line, "division by zero in a constant expression");
        *r = 0;
        return true;
      }
      if (op == Op::DivU) *r = a / b;
      else if (op == Op::RemU) *r = a % b;
      else if (sa == INT32_MIN && sb == -1) *r = op == Op::Div ? a : 0;
      else *r = op == Op::Div ? (uint32_t)(sa / sb) : (uint32_t)(sa % sb);
      return true;
    default: return false;
  }
}

// ---------------------------------------------------------------------------
// 64-bit arithmetic on word pairs
// ---------------------------------------------------------------------------
// One 32-bit operation, folded when both operands are constants.
static Operand W(CG &cg, Op op, Operand a, Operand b) {
  if (a.isImm() && b.isImm()) {
    uint32_t r;
    if (foldBin(op, a.imm, b.imm, &r, cg.line)) return Operand::cst((int32_t)r);
  }
  bool comm = op == Op::Add || op == Op::Mul || op == Op::And || op == Op::Or || op == Op::Xor;
  if (comm && a.isImm()) std::swap(a, b);
  if (b.isImm()) {
    int32_t k = b.imm;
    if (k == 0 && (op == Op::Add || op == Op::Sub || op == Op::Or || op == Op::Xor || op == Op::Shl ||
                   op == Op::Shr || op == Op::Sar))
      return a;
    if (k == 0 && (op == Op::Mul || op == Op::And)) return Operand::cst(0);
    if (k == -1 && op == Op::And) return a;
  }
  return cg.bin(op, a, b);
}
// dst = (a cond b) as 0/1, folded when both are constants.
static Operand S(CG &cg, Cond c, Operand a, Operand b) {
  if (a.isImm() && b.isImm()) return Operand::cst(evalCond(c, a.imm, b.imm));
  Instr *i = new Instr(Op::Set);
  i->cond = c;
  i->dst = cg.temp();
  i->a = {a, b};
  cg.emit(i);
  return Operand::reg(i->dst);
}
static Operand mulhu(CG &cg, Operand a, Operand b) {
  if (a.isImm() && b.isImm()) return Operand::cst((int32_t)(((uint64_t)(uint32_t)a.imm * (uint32_t)b.imm) >> 32));
  if ((a.isImm() && (a.imm == 0 || a.imm == 1)) || (b.isImm() && (b.imm == 0 || b.imm == 1))) return Operand::cst(0);
  static const IntrinsicDesc *d = findIntrinsic("__mulhu");
  if (!d) fatal(cg.line, "internal: the ISA has no mulhu");
  Instr *i = new Instr(Op::Intrin);
  i->in = d;
  i->dst = cg.temp();
  i->a = {a, b};
  cg.emit(i);
  return Operand::reg(i->dst);
}

static EV pair(Operand lo, Operand hi, Type t) { return EV{lo, t, hi}; }

// C++ leaves the order of a call's arguments unspecified (GCC and clang pick
// differently), so a call never takes two arguments that emit code, e.g.
// pair(W(..), W(..)): the instruction order, and from it the register
// allocation, would depend on the compiler that built ucc. Emit into named
// temporaries first, in source order.

static EV add64(CG &cg, EV a, EV b) {
  Operand lo = W(cg, Op::Add, a.op, b.op);
  Operand c = (b.op.isImm() && b.op.imm == 0) ? Operand::cst(0) : S(cg, Cond::LTU, lo, b.op);
  return pair(lo, W(cg, Op::Add, W(cg, Op::Add, a.hi, b.hi), c), a.ty);
}
static EV sub64(CG &cg, EV a, EV b) {
  Operand bw = (b.op.isImm() && b.op.imm == 0) ? Operand::cst(0) : S(cg, Cond::LTU, a.op, b.op);
  Operand lo = W(cg, Op::Sub, a.op, b.op);
  return pair(lo, W(cg, Op::Sub, W(cg, Op::Sub, a.hi, b.hi), bw), a.ty);
}
static EV xor64(CG &cg, EV a, Operand m) {
  Operand lo = W(cg, Op::Xor, a.op, m);
  Operand hi = W(cg, Op::Xor, a.hi, m);
  return pair(lo, hi, a.ty);
}

// Shift a word pair by n (mod 64). Op is Shl, Shr or Sar.
static EV shift64(CG &cg, Op op, EV a, Operand n) {
  Operand lo = a.op, hi = a.hi;
  if (n.isImm()) {
    int k = n.imm & 63;
    if (k == 0) return a;
    if (op == Op::Shl) {
      if (k >= 32) return pair(Operand::cst(0), W(cg, Op::Shl, lo, Operand::cst(k - 32)), a.ty);
      Operand l = W(cg, Op::Shl, lo, Operand::cst(k));
      Operand h1 = W(cg, Op::Shl, hi, Operand::cst(k));
      Operand h2 = W(cg, Op::Shr, lo, Operand::cst(32 - k));
      return pair(l, W(cg, Op::Or, h1, h2), a.ty);
    }
    Operand fill = op == Op::Sar ? W(cg, Op::Sar, hi, Operand::cst(31)) : Operand::cst(0);
    if (k >= 32) return pair(W(cg, op, hi, Operand::cst(k - 32)), fill, a.ty);
    Operand l1 = W(cg, Op::Shr, lo, Operand::cst(k));
    Operand l2 = W(cg, Op::Shl, hi, Operand::cst(32 - k));
    Operand l = W(cg, Op::Or, l1, l2);
    return pair(l, W(cg, op, hi, Operand::cst(k)), a.ty);
  }
  // Branch-free. The word shifts use n mod 32 (uisa shifts mask the count);
  // (x >> 1) >> (n ^ 31) is x >> (32 - n) without the n = 0 problem; then
  // bit 5 of n selects the "moved a whole word" result.
  Operand inv = W(cg, Op::Xor, n, Operand::cst(31));
  Operand bit5 = W(cg, Op::And, W(cg, Op::Shr, n, Operand::cst(5)), Operand::cst(1));
  Operand mask = W(cg, Op::Sub, Operand::cst(0), bit5);   // all ones when n >= 32
  Operand keep = W(cg, Op::Add, bit5, Operand::cst(-1));  // all ones when n < 32
  auto sel = [&](Operand x, Operand y) {                  // n < 32 ? x : y
    return W(cg, Op::Xor, x, W(cg, Op::And, W(cg, Op::Xor, x, y), mask));
  };
  if (op == Op::Shl) {
    Operand l = W(cg, Op::Shl, lo, n);
    Operand h1 = W(cg, Op::Shl, hi, n);
    Operand h2 = W(cg, Op::Shr, W(cg, Op::Shr, lo, Operand::cst(1)), inv);
    Operand h = W(cg, Op::Or, h1, h2);
    Operand rlo = W(cg, Op::And, l, keep);
    Operand rhi = sel(h, l);
    return pair(rlo, rhi, a.ty);
  }
  Operand l1 = W(cg, Op::Shr, lo, n);
  Operand l2 = W(cg, Op::Shl, W(cg, Op::Shl, hi, Operand::cst(1)), inv);
  Operand l = W(cg, Op::Or, l1, l2);
  Operand h = W(cg, op, hi, n);
  Operand rlo = sel(l, h);
  if (op == Op::Shr) return pair(rlo, W(cg, Op::And, h, keep), a.ty);
  Operand sign = W(cg, Op::Sar, hi, Operand::cst(31));
  return pair(rlo, sel(h, sign), a.ty);
}

static void br64(CG &cg, Cond c, EV a, EV b, BasicBlock *t, BasicBlock *f);
static Cond unsignedCond(Cond c);

static Operand intrin(CG &cg, const char *name, std::vector<Operand> args) {
  const IntrinsicDesc *d = findIntrinsic(name);
  if (!d) fatal(cg.line, "internal: the ISA has no %s", name);
  Instr *i = new Instr(Op::Intrin);
  i->in = d;
  i->dst = cg.temp();
  i->a = std::move(args);
  cg.emit(i);
  return Operand::reg(i->dst);
}

// (u1:u0) / v for u1 < v: a 32-bit quotient and remainder (Hacker's Delight
// divlu, Knuth's algorithm D with 16-bit digits). v is normalized so its top
// bit is set; each quotient digit is estimated with one divu by the top half
// of v and corrected at most twice.
static void divlu(CG &cg, Operand u1, Operand u0, Operand v, Operand *q, Operand *r) {
  const Operand B = Operand::cst(0x10000), M = Operand::cst(0xffff), K16 = Operand::cst(16);
  Operand s = intrin(cg, "__clz", {v});
  Operand vn = W(cg, Op::Shl, v, s);
  Operand vn1 = W(cg, Op::Shr, vn, K16), vn0 = W(cg, Op::And, vn, M);
  // u >> (32 - s) without the s = 0 problem, as in shift64
  Operand u1s = W(cg, Op::Shl, u1, s);
  Operand u0h = W(cg, Op::Shr, u0, Operand::cst(1));
  Operand sinv = W(cg, Op::Xor, s, Operand::cst(31));
  Operand un32 = W(cg, Op::Or, u1s, W(cg, Op::Shr, u0h, sinv));
  Operand un10 = W(cg, Op::Shl, u0, s);
  Operand un1 = W(cg, Op::Shr, un10, K16), un0 = W(cg, Op::And, un10, M);
  // one quotient digit of (top / vn), with un the next dividend digit
  auto digit = [&](Operand top, Operand un, const char *nm) {
    Reg *qd = cg.var(nm), *rhat = cg.var("rhat");
    cg.copy(qd, W(cg, Op::DivU, top, vn1));
    cg.copy(rhat, W(cg, Op::Sub, top, W(cg, Op::Mul, Operand::reg(qd), vn1)));
    BasicBlock *L = cg.block("qtest"), *C = cg.block("qtest2"), *F = cg.block("qfix"), *D = cg.block("qok");
    cg.jmp(L);
    cg.cur = L;
    cg.br(Cond::GEU, Operand::reg(qd), B, F, C);
    cg.cur = C;
    Operand qv = W(cg, Op::Mul, Operand::reg(qd), vn0);
    Operand rb = W(cg, Op::Add, W(cg, Op::Shl, Operand::reg(rhat), K16), un);
    cg.br(Cond::GTU, qv, rb, F, D);
    cg.cur = F;
    cg.copy(qd, W(cg, Op::Add, Operand::reg(qd), Operand::cst(-1)));
    cg.copy(rhat, W(cg, Op::Add, Operand::reg(rhat), vn1));
    cg.br(Cond::LTU, Operand::reg(rhat), B, L, D);
    cg.cur = D;
    // the partial remainder: top * b + un - digit * vn
    Operand tb = W(cg, Op::Add, W(cg, Op::Shl, top, K16), un);
    Operand qn = W(cg, Op::Mul, Operand::reg(qd), vn);
    return std::make_pair(Operand::reg(qd), W(cg, Op::Sub, tb, qn));
  };
  auto d1 = digit(un32, un1, "q1");
  auto d0 = digit(d1.second, un0, "q0");
  *q = W(cg, Op::Or, W(cg, Op::Shl, d1.first, K16), d0.first);
  *r = W(cg, Op::Shr, d0.second, s);
}

// Unsigned 64-bit division: quotient and remainder, without a bit loop
// (Hacker's Delight divdu). A divisor that fits 32 bits takes one divu for
// the high word and divlu for the rest; a wider divisor is normalized with
// clz, divlu on the shifted dividend estimates the (32-bit) quotient, and one
// multiply-subtract corrects it. Both paths share one copy of divlu.
static void udivmod64(CG &cg, EV n, EV d, EV *q, EV *r) {
  Type u = Type(64, false);
  bool dSmall = d.hi.isImm() && d.hi.imm == 0;    // known at compile time
  bool dWide = d.hi.isImm() && d.hi.imm != 0;
  if (dSmall && n.hi.isImm() && n.hi.imm == 0) {
    Operand qo = W(cg, Op::DivU, n.op, d.op);
    *q = pair(qo, Operand::cst(0), u);
    Operand ro = W(cg, Op::RemU, n.op, d.op);
    *r = pair(ro, Operand::cst(0), u);
    return;
  }
  Reg *ql = cg.var("q"), *qh = cg.var("q.hi"), *rl = cg.var("r"), *rh = cg.var("r.hi");
  // divlu's inputs and what each path needs after it
  Reg *x1 = cg.var("x1"), *x0 = cg.var("x0"), *xv = cg.var("xv"), *wide = cg.var("wide");
  Reg *qtop = cg.var("qtop"), *sh = cg.var("sh");
  BasicBlock *J = cg.block("divend"), *D = cg.block("divlu");
  BasicBlock *narrow = dWide ? nullptr : cg.block("div64by32");
  BasicBlock *big = dSmall ? nullptr : cg.block("div64by64");
  if (!dSmall && !dWide) cg.br(Cond::NE, d.hi, Operand::cst(0), big, narrow);
  else cg.jmp(dSmall ? narrow : big);
  if (narrow) {
    cg.cur = narrow;
    BasicBlock *fast = cg.block("div32"), *two = cg.block("div2step");
    cg.br(Cond::EQ, n.hi, Operand::cst(0), fast, two);
    cg.cur = fast;
    cg.copy(ql, W(cg, Op::DivU, n.op, d.op));
    cg.copy(qh, Operand::cst(0));
    cg.copy(rl, W(cg, Op::RemU, n.op, d.op));
    cg.copy(rh, Operand::cst(0));
    cg.jmp(J);
    cg.cur = two;
    cg.copy(qtop, W(cg, Op::DivU, n.hi, d.op));
    cg.copy(x1, W(cg, Op::RemU, n.hi, d.op));
    cg.copy(x0, n.op);
    cg.copy(xv, d.op);
    cg.copy(wide, Operand::cst(0));
    cg.copy(sh, Operand::cst(0));
    cg.jmp(D);
  }
  if (big) {
    cg.cur = big;
    Operand s = intrin(cg, "__clz", {d.hi});
    EV dn = shift64(cg, Op::Shl, d, s);            // top bit of the high word set
    EV n1 = shift64(cg, Op::Shr, n, Operand::cst(1));
    cg.copy(sh, s);
    cg.copy(x1, n1.hi);
    cg.copy(x0, n1.op);
    cg.copy(xv, dn.hi);
    cg.copy(wide, Operand::cst(1));
    cg.copy(qtop, Operand::cst(0));
    cg.jmp(D);
  }
  cg.cur = D;
  Operand dq, dr;
  divlu(cg, Operand::reg(x1), Operand::reg(x0), Operand::reg(xv), &dq, &dr);
  BasicBlock *post32 = narrow ? cg.block("div2done") : nullptr, *post64 = big ? cg.block("div64done") : nullptr;
  if (narrow && big) cg.br(Cond::EQ, Operand::reg(wide), Operand::cst(0), post32, post64);
  else cg.jmp(narrow ? post32 : post64);
  if (post32) {
    cg.cur = post32;
    cg.copy(ql, dq);
    cg.copy(qh, Operand::reg(qtop));
    cg.copy(rl, dr);
    cg.copy(rh, Operand::cst(0));
    cg.jmp(J);
  }
  if (post64) {
    cg.cur = post64;
    // q0 = (dq << sh) >> 31, at most one too big: back off by one, then the
    // remainder tells whether that was one too small
    Operand q0 = W(cg, Op::Shr, dq, W(cg, Op::Xor, Operand::reg(sh), Operand::cst(31)));
    q0 = W(cg, Op::Sub, q0, S(cg, Cond::NE, q0, Operand::cst(0)));
    Operand plo = W(cg, Op::Mul, q0, d.op);
    Operand ph1 = mulhu(cg, q0, d.op);
    Operand ph2 = W(cg, Op::Mul, q0, d.hi);
    EV prod = pair(plo, W(cg, Op::Add, ph1, ph2), u);
    EV rem = sub64(cg, n, prod);
    Reg *qq = cg.var("q0"), *r0 = cg.var("r0"), *r1 = cg.var("r0.hi");
    cg.copy(qq, q0);
    cg.copy(r0, rem.op);
    cg.copy(r1, rem.hi);
    BasicBlock *fix = cg.block("divfix"), *done = cg.block("divfixed");
    br64(cg, Cond::GEU, rem, d, fix, done);
    cg.cur = fix;
    cg.copy(qq, W(cg, Op::Add, Operand::reg(qq), Operand::cst(1)));
    EV r2 = sub64(cg, rem, d);
    cg.copy(r0, r2.op);
    cg.copy(r1, r2.hi);
    cg.jmp(done);
    cg.cur = done;
    cg.copy(ql, Operand::reg(qq));
    cg.copy(qh, Operand::cst(0));
    cg.copy(rl, Operand::reg(r0));
    cg.copy(rh, Operand::reg(r1));
    cg.jmp(J);
  }
  cg.cur = J;
  *q = pair(Operand::reg(ql), Operand::reg(qh), u);
  *r = pair(Operand::reg(rl), Operand::reg(rh), u);
}

static bool foldBin64(int op, bool sign, uint64_t a, uint64_t b, uint64_t *r, int line) {
  int64_t sa = (int64_t)a, sb = (int64_t)b;
  switch (op) {
    case '+': *r = a + b; return true;
    case '-': *r = a - b; return true;
    case '*': *r = a * b; return true;
    case '&': *r = a & b; return true;
    case '|': *r = a | b; return true;
    case '^': *r = a ^ b; return true;
    case 'L': *r = a << (b & 63); return true;
    case 'R': *r = sign ? (uint64_t)(sa >> (b & 63)) : a >> (b & 63); return true;
    case '/': case '%':
      if (b == 0) {
        error(line, "division by zero in a constant expression");
        *r = 0;
      } else if (!sign) {
        *r = op == '/' ? a / b : a % b;
      } else if (sa == INT64_MIN && sb == -1) {
        *r = op == '/' ? a : 0;
      } else {
        *r = op == '/' ? (uint64_t)(sa / sb) : (uint64_t)(sa % sb);
      }
      return true;
  }
  return false;
}

static EV arith64(CG &cg, int op, EV a, EV b, Type ct) {
  bool shift = op == 'L' || op == 'R';
  a = convert(cg, a, ct);
  if (!shift) b = convert(cg, b, ct);
  if (a.isConst() && b.isConst()) {
    uint64_t r = 0;
    foldBin64(op, ct.sign, cvalOf(a), shift ? (uint32_t)b.op.imm : cvalOf(b), &r, cg.line);
    return constOf(r, ct);
  }
  auto bitwise = [&](Op o) {
    Operand lo = W(cg, o, a.op, b.op);
    Operand hi = W(cg, o, a.hi, b.hi);
    return pair(lo, hi, ct);
  };
  switch (op) {
    case '&': return bitwise(Op::And);
    case '|': return bitwise(Op::Or);
    case '^': return bitwise(Op::Xor);
    case '+': return add64(cg, a, b);
    case '-': return sub64(cg, a, b);
    case '*': {
      Operand h1 = mulhu(cg, a.op, b.op);
      Operand h2 = W(cg, Op::Mul, a.op, b.hi);
      Operand h12 = W(cg, Op::Add, h1, h2);
      Operand h3 = W(cg, Op::Mul, a.hi, b.op);
      Operand hi = W(cg, Op::Add, h12, h3);
      return pair(W(cg, Op::Mul, a.op, b.op), hi, ct);
    }
    case 'L': return shift64(cg, Op::Shl, a, b.op);   // the count's low word (mod 64)
    case 'R': return shift64(cg, ct.sign ? Op::Sar : Op::Shr, a, b.op);
    case '/': case '%': {
      if (b.isConst() && cvalOf(b) == 0) error(cg.line, "division by zero");
      if (!ct.sign && b.isConst() && cvalOf(b) && !(cvalOf(b) & (cvalOf(b) - 1))) {   // power of two
        int k = __builtin_ctzll(cvalOf(b));
        if (op == '/') return shift64(cg, Op::Shr, a, Operand::cst(k));
        return arith64(cg, '&', a, constOf(cvalOf(b) - 1, ct), ct);
      }
      EV q, r;
      if (!ct.sign) {
        udivmod64(cg, a, b, &q, &r);
        return op == '/' ? q : r;
      }
      // signed: divide the magnitudes; the quotient is negative when the
      // signs differ, the remainder takes the dividend's sign (C truncation)
      Operand sa = W(cg, Op::Sar, a.hi, Operand::cst(31)), sb = W(cg, Op::Sar, b.hi, Operand::cst(31));
      EV ua = sub64(cg, xor64(cg, a, sa), pair(sa, sa, ct));
      EV ub = sub64(cg, xor64(cg, b, sb), pair(sb, sb, ct));
      udivmod64(cg, ua, ub, &q, &r);
      if (op == '/') {
        Operand sq = W(cg, Op::Xor, sa, sb);
        return sub64(cg, xor64(cg, pair(q.op, q.hi, ct), sq), pair(sq, sq, ct));
      }
      return sub64(cg, xor64(cg, pair(r.op, r.hi, ct), sa), pair(sa, sa, ct));
    }
  }
  fatal(cg.line, "internal: operator %c", op);
}

// a < b on word pairs, as 0/1
static Operand lt64(CG &cg, EV a, EV b, bool sign) {
  Operand hl = S(cg, sign ? Cond::LT : Cond::LTU, a.hi, b.hi);
  Operand he = S(cg, Cond::EQ, a.hi, b.hi);
  return W(cg, Op::Or, hl, W(cg, Op::And, he, S(cg, Cond::LTU, a.op, b.op)));
}
static Operand cmp64(CG &cg, Cond c, EV a, EV b) {
  switch (c) {
    case Cond::EQ: case Cond::NE: {
      Operand xl = W(cg, Op::Xor, a.op, b.op);
      Operand xh = W(cg, Op::Xor, a.hi, b.hi);
      return S(cg, c, W(cg, Op::Or, xl, xh), Operand::cst(0));
    }
    case Cond::LT: case Cond::LTU: return lt64(cg, a, b, c == Cond::LT);
    case Cond::GT: case Cond::GTU: return lt64(cg, b, a, c == Cond::GT);
    case Cond::GE: case Cond::GEU: return W(cg, Op::Xor, lt64(cg, a, b, c == Cond::GE), Operand::cst(1));
    case Cond::LE: case Cond::LEU: return W(cg, Op::Xor, lt64(cg, b, a, c == Cond::LE), Operand::cst(1));
  }
  return Operand::cst(0);
}
// Branch on a comparison of word pairs: the high words decide unless equal.
static void br64(CG &cg, Cond c, EV a, EV b, BasicBlock *t, BasicBlock *f) {
  BasicBlock *m = cg.block("hieq");
  if (c == Cond::EQ) {
    cg.br(Cond::NE, a.hi, b.hi, f, m);
    cg.cur = m;
    cg.br(Cond::EQ, a.op, b.op, t, f);
    return;
  }
  if (c == Cond::NE) {
    cg.br(Cond::NE, a.hi, b.hi, t, m);
    cg.cur = m;
    cg.br(Cond::NE, a.op, b.op, t, f);
    return;
  }
  bool sign = c == Cond::LT || c == Cond::LE || c == Cond::GT || c == Cond::GE;
  bool less = c == Cond::LT || c == Cond::LE || c == Cond::LTU || c == Cond::LEU;
  Cond strict = less ? (sign ? Cond::LT : Cond::LTU) : (sign ? Cond::GT : Cond::GTU);
  BasicBlock *m2 = cg.block("hine");
  cg.br(strict, a.hi, b.hi, t, m2);
  cg.cur = m2;
  cg.br(Cond::NE, a.hi, b.hi, f, m);
  cg.cur = m;
  cg.br(unsignedCond(c), a.op, b.op, t, f);
}

static EV arith(CG &cg, int op, EV a, EV b);

// Program mode: p + i, i + p, p - i (scaled by the pointee's size), p - q.
static EV ptrArith(CG &cg, int op, EV a, EV b) {
  if (op == '+' && b.ty.isPtr() && !a.ty.isPtr()) std::swap(a, b);
  if (!a.ty.isPtr() || (op != '+' && op != '-') || (op == '+' && b.ty.isPtr())) {
    error(cg.line, "invalid operands to '%c' (%s and %s)", op == 'L' ? '<' : op == 'R' ? '>' : op,
          a.ty.str().c_str(), b.ty.str().c_str());
    return a;
  }
  int sz = a.ty.target().isVoid ? 1 : sizeOf(a.ty.target());
  if (b.ty.isPtr()) {   // p - q: elements between them
    Operand d = W(cg, Op::Sub, a.op, b.op);
    if (sz > 1) d = arith(cg, '/', EV{d, Type::s32()}, EV{Operand::cst(sz), Type::s32()}).op;
    return EV{d, Type::s32()};
  }
  needValue(b, cg.line);
  Operand i = convert(cg, b, b.ty.sign ? Type::s32() : Type::u32()).op;
  Operand scaled = W(cg, Op::Mul, i, Operand::cst(sz));
  return EV{W(cg, op == '+' ? Op::Add : Op::Sub, a.op, scaled), a.ty};
}

// Arithmetic shared by BinaryExpr and compound assignment.
static EV arith(CG &cg, int op, EV a, EV b) {
  if (a.ty.isPtr() || b.ty.isPtr()) return ptrArith(cg, op, a, b);
  needValue(a, cg.line);
  needValue(b, cg.line);
  Type ct = (op == 'L' || op == 'R') ? promote(a.ty) : common(a.ty, b.ty);
  if (ct.is64()) return arith64(cg, op, a, b, ct);
  a = convert(cg, a, ct);       // only the low word of a 64-bit operand matters
  if (op != 'L' && op != 'R') b = convert(cg, b, ct);
  Op o;
  switch (op) {
    case '+': o = Op::Add; break;
    case '-': o = Op::Sub; break;
    case '*': o = Op::Mul; break;
    case '/': o = ct.sign ? Op::Div : Op::DivU; break;
    case '%': o = ct.sign ? Op::Rem : Op::RemU; break;
    case '&': o = Op::And; break;
    case '|': o = Op::Or; break;
    case '^': o = Op::Xor; break;
    case 'L': o = Op::Shl; break;
    case 'R': o = ct.sign ? Op::Sar : Op::Shr; break;
    default: fatal(cg.line, "internal: operator %c", op);
  }
  if (a.isConst() && b.isConst()) {
    uint32_t r;
    foldBin(o, a.op.imm, b.op.imm, &r, cg.line);
    return EV{Operand::cst((int32_t)r), ct};
  }
  if ((o == Op::Div || o == Op::DivU || o == Op::Rem || o == Op::RemU) && b.isConst() && b.op.imm == 0)
    error(cg.line, "division by zero");
  return EV{cg.bin(o, a.op, b.op), ct};
}

static Cond unsignedCond(Cond c) {
  switch (c) {
    case Cond::LT: return Cond::LTU;
    case Cond::GE: return Cond::GEU;
    case Cond::GT: return Cond::GTU;
    case Cond::LE: return Cond::LEU;
    default: return c;
  }
}

// ---------------------------------------------------------------------------
// expressions
// ---------------------------------------------------------------------------
void Expr::genCond(CG &cg, BasicBlock *t, BasicBlock *f) {
  EV v = gen(cg);
  needValue(v, line);
  cg.line = line;
  cg.br(Cond::NE, truth(cg, v), Operand::cst(0), t, f);
}

EV IntLit::gen(CG &cg) {
  (void)cg;
  return constOf(value, ty);
}

static EV symValue(Sym *s) {
  if (s->isConst) return constOf(s->cval, s->ty);
  if (isAggregate(s->ty)) {
    EV v{Operand(), s->ty};
    for (Sym &f : s->fields) v.fields.push_back(symValue(&f));
    return v;
  }
  if (s->ty.is64()) return EV{Operand::reg(s->var), s->ty, Operand::reg(s->varHi)};
  return EV{Operand::reg(s->var), s->ty};
}

// The 32-bit words of a value / variable, in order (64-bit: low, high;
// structs: their fields in declaration order). Calls pass and return these.
static void evWords(const EV &v, std::vector<Operand> &out) {
  if (isAggregate(v.ty)) {
    for (const EV &f : v.fields) evWords(f, out);
  } else {
    out.push_back(v.op);
    if (v.ty.is64()) out.push_back(v.hi);
  }
}
static void symWords(Sym &s, std::vector<Reg *> &out) {
  if (isAggregate(s.ty)) {
    for (Sym &f : s.fields) symWords(f, out);
  } else {
    out.push_back(s.var);
    if (s.ty.is64()) out.push_back(s.varHi);
  }
}
static EV evFromWords(Type t, const std::vector<Operand> &w, size_t &k) {
  if (isAggregate(t)) {
    EV v{Operand(), t};
    for (int i = 0; i < nParts(t); i++) v.fields.push_back(evFromWords(partType(t, i), w, k));
    return v;
  }
  EV v{w[k++], t};
  if (t.is64()) v.hi = w[k++];
  return v;
}
// A zero of any type (error recovery).
static EV zeroOf(Type t) {
  if (isAggregate(t)) {
    EV v{Operand(), t};
    for (int i = 0; i < nParts(t); i++) v.fields.push_back(zeroOf(partType(t, i)));
    return v;
  }
  return t.isVoid ? EV{Operand(), t} : constOf(0, t);
}

// Assign a value already converted to the variable's type. The words are
// copied one after the other, so when the value still names one of the
// target's own variables (d = d << 32 makes the new high word the old low
// variable) it is read into temporaries first.
static void assignSym(CG &cg, Sym *s, EV v) {
  std::vector<Reg *> dst;
  std::vector<Operand> src;
  symWords(*s, dst);
  evWords(v, src);
  if (dst.size() != src.size()) return;   // a type error, already reported
  std::set<Reg *, BySeq> mine(dst.begin(), dst.end());
  bool overlap = false;
  for (size_t k = 1; k < src.size(); k++)
    if (src[k].isReg() && mine.count(src[k].r)) overlap = true;
  if (overlap)
    for (auto &o : src)
      if (o.isReg()) {
        Reg *t = cg.temp();
        cg.copy(t, o);
        o = Operand::reg(t);
      }
  for (size_t k = 0; k < dst.size(); k++) cg.copy(dst[k], src[k]);
}
static Sym newVar(CG &cg, Type t, const std::string &name) {
  Sym s;
  s.ty = t;
  if (isAggregate(t)) {
    for (int i = 0; i < nParts(t); i++) s.fields.push_back(newVar(cg, partType(t, i), name + partName(t, i)));
    return s;
  }
  s.var = cg.var(name);
  if (t.is64()) s.varHi = cg.var(name + ".hi");
  return s;
}

// ---------------------------------------------------------------------------
// program mode: objects in memory
// ---------------------------------------------------------------------------
LV Expr::lvalue(CG &cg) {
  (void)cg;
  error(line, "expression is not an object (no address)");
  return LV();
}

static LV symLV(Sym *s) {
  LV l;
  l.ty = s->ty;
  l.ok = true;
  if (!s->mem) {
    l.sym = s;
  } else if (s->fobj >= 0) {
    l.fobj = s->fobj;
  } else {
    l.off = s->addr;
  }
  return l;
}

static void setAddr(Instr *i, const LV &l, int32_t extra) {
  int32_t off = l.off + extra;
  if (l.fobj >= 0) {
    i->a.push_back(Operand::preg(0));
    i->fobj = l.fobj;
    i->disp = off;
  } else if (l.base.isReg()) {
    i->a.push_back(l.base);
    i->disp = off;
  } else {
    i->a.push_back(Operand::cst(off));   // absolute (legalize splits it)
  }
}
static Operand loadWord(CG &cg, const LV &l, int32_t extra, int bytes, bool sign) {
  Instr *i = new Instr(Op::Load);
  i->dst = cg.temp();
  i->memBytes = bytes;
  i->memSigned = sign;
  setAddr(i, l, extra);
  cg.emit(i);
  return Operand::reg(i->dst);
}
static void storeWord(CG &cg, const LV &l, int32_t extra, int bytes, Operand v) {
  Instr *i = new Instr(Op::Store);
  i->memBytes = bytes;
  setAddr(i, l, extra);
  i->a.push_back(v);
  cg.emit(i);
}

// The address of an object, as a pointer value (a constant for globals).
static Operand addrOfLV(CG &cg, const LV &l, int32_t extra = 0) {
  if (l.fobj >= 0) {
    Instr *i = new Instr(Op::FrameAddr);
    i->dst = cg.temp();
    i->fobj = l.fobj;
    i->disp = l.off + extra;
    cg.emit(i);
    return Operand::reg(i->dst);
  }
  if (l.base.isReg()) return W(cg, Op::Add, l.base, Operand::cst(l.off + extra));
  return Operand::cst(l.off + extra);
}

// `part`: t is a field of a struct being loaded or stored whole, so an
// array is its elements (elsewhere an array decays to a pointer, and cannot
// be assigned).
static EV loadTyped(CG &cg, const LV &l, const Type &t, int32_t extra, bool part = false) {
  if (t.isArray() && !part) return EV{addrOfLV(cg, l, extra), Type::ptrTo(t.target())};   // arrays decay
  if (isAggregate(t)) {
    EV v{Operand(), t};
    for (int k = 0; k < nParts(t); k++) v.fields.push_back(loadTyped(cg, l, partType(t, k), extra + partOffset(t, k), true));
    return v;
  }
  if (t.isVoid) {
    error(cg.line, "dereferencing a void pointer");
    return EV{Operand::cst(0), Type::s32()};
  }
  if (t.is64()) {   // big-endian: the high word first
    Operand hi = loadWord(cg, l, extra, 4, false);
    return EV{loadWord(cg, l, extra + 4, 4, false), t, hi};
  }
  int bytes = t.isPtr() ? 4 : t.bits / 8;
  return EV{loadWord(cg, l, extra, bytes, t.isInt() && t.sign && bytes < 4), t};
}
static void storeTyped(CG &cg, const LV &l, const Type &t, int32_t extra, const EV &v, bool part = false) {
  if (t.isArray() && !part) {
    error(cg.line, "assignment to an array");
    return;
  }
  if (isAggregate(t)) {
    if ((int)v.fields.size() != nParts(t)) return;   // a type error, already reported
    for (int k = 0; k < nParts(t); k++) storeTyped(cg, l, partType(t, k), extra + partOffset(t, k), v.fields[k], true);
    return;
  }
  if (t.is64()) {
    storeWord(cg, l, extra, 4, v.hi);
    storeWord(cg, l, extra + 4, 4, v.op);
    return;
  }
  storeWord(cg, l, extra, t.isPtr() ? 4 : t.bits / 8, v.op);
}

static EV loadLV(CG &cg, const LV &l) {
  if (l.sym) return symValue(l.sym);
  return loadTyped(cg, l, l.ty, 0);
}
static void storeLV(CG &cg, const LV &l, const EV &v) {
  if (l.sym) assignSym(cg, l.sym, v);
  else storeTyped(cg, l, l.ty, 0, v);
}

// A new object of type t in the frame (program mode), word-aligned and
// sized so that it can be cleared a word at a time.
static Sym frameSym(CG &cg, const Type &t) {
  Sym s;
  s.ty = t;
  s.mem = true;
  s.fobj = cg.fn->addFrameObj(Function::FrameObj::Local, alignUp(std::max(sizeOf(t), 1), 4), std::max(alignOf(t), 4));
  return s;
}

EV VarRef::gen(CG &cg) {
  cg.line = line;
  Sym *s = cg.lookup(name);
  if (!s) {
    error(line, "undeclared identifier '%s'", name.c_str());
    return EV{Operand::cst(0), Type::s32()};
  }
  if (s->mem) return loadLV(cg, symLV(s));
  return symValue(s);
}

LV VarRef::lvalue(CG &cg) {
  Sym *s = cg.lookup(name);
  if (!s) {
    error(line, "undeclared identifier '%s'", name.c_str());
    return LV();
  }
  if (s->isConst) {
    error(line, "'%s' is a constant: it has no address and cannot be assigned", name.c_str());
    return LV();
  }
  return symLV(s);
}

Sym *VarRef::lvalueSym(CG &cg) {
  Sym *s = cg.lookup(name);
  if (!s) error(line, "undeclared identifier '%s'", name.c_str());
  else if (s->isConst) error(line, "assignment to constant '%s'", name.c_str());
  else return s;
  return nullptr;
}

static int fieldIndex(const Type &t, const std::string &f, int line) {
  if (!t.isStruct()) {
    error(line, "'.%s' applied to %s, not a struct", f.c_str(), t.str().c_str());
    return -1;
  }
  int k = t.sd->find(f);
  if (k < 0) error(line, "%s has no field '%s'", t.str().c_str(), f.c_str());
  return k;
}

LV MemberExpr::lvalue(CG &cg) {
  LV b = base->lvalue(cg);
  cg.line = line;
  if (!b.ok) return b;
  int k = fieldIndex(b.ty, field, line);
  if (k < 0) return LV();
  if (b.sym) return symLV(&b.sym->fields[k]);
  b.off += fieldOffset(b.ty.sd, k);
  b.ty = b.ty.sd->fields[k].second;
  return b;
}

EV MemberExpr::gen(CG &cg) {
  if (g_program && base->isLvalue()) {   // only the field is read
    LV l = lvalue(cg);
    return l.ok ? loadLV(cg, l) : EV{Operand::cst(0), Type::s32()};
  }
  EV b = base->gen(cg);
  cg.line = line;
  int k = fieldIndex(b.ty, field, line);
  if (k < 0) return EV{Operand::cst(0), Type::s32()};
  if (b.ty.sd->fields[k].second.isArray()) {   // f().a: the array decays, so the struct needs an address
    Sym m = frameSym(cg, b.ty);
    storeTyped(cg, symLV(&m), b.ty, 0, b);
    return EV{addrOfLV(cg, symLV(&m), fieldOffset(b.ty.sd, k)), Type::ptrTo(b.ty.sd->fields[k].second.target())};
  }
  return b.fields[k];
}

Sym *MemberExpr::lvalueSym(CG &cg) {
  Sym *b = base->lvalueSym(cg);
  if (!b) return nullptr;
  int k = fieldIndex(b->ty, field, line);
  return k < 0 ? nullptr : &b->fields[k];
}

LV DerefExpr::lvalue(CG &cg) {
  if (progOnly(line, "pointers")) return LV();
  EV v = e->gen(cg);
  cg.line = line;
  LV l;
  if (!v.ty.isPtr()) {
    error(line, "'*' applied to %s, not a pointer", v.ty.str().c_str());
    return l;
  }
  l.ty = v.ty.target();
  l.ok = true;
  if (v.op.isImm()) l.off = v.op.imm;   // a constant address
  else l.base = v.op;
  return l;
}

EV DerefExpr::gen(CG &cg) {
  LV l = lvalue(cg);
  return l.ok ? loadLV(cg, l) : EV{Operand::cst(0), Type::s32()};
}

EV AddrOfExpr::gen(CG &cg) {
  if (progOnly(line, "pointers")) return EV{Operand::cst(0), Type::u32()};
  if (auto *d = dynamic_cast<DerefExpr *>(e)) {   // &*p is p
    EV v = d->e->gen(cg);
    if (!v.ty.isPtr()) error(line, "'*' applied to %s, not a pointer", v.ty.str().c_str());
    return v;
  }
  if (!e->isLvalue()) {
    error(line, "'&' needs an object");
    return EV{Operand::cst(0), Type::ptrTo(Type::s32())};
  }
  LV l = e->lvalue(cg);
  cg.line = line;
  if (!l.ok) return EV{Operand::cst(0), Type::ptrTo(Type::s32())};
  if (l.sym) fatal(line, "internal: address of a register variable");
  return EV{addrOfLV(cg, l), Type::ptrTo(l.ty)};
}

LV IndexExpr::lvalue(CG &cg) {
  if (progOnly(line, "arrays")) return LV();
  EV p = a->gen(cg);
  EV k = i->gen(cg);
  cg.line = line;
  EV q = arith(cg, '+', p, k);
  LV l;
  if (!q.ty.isPtr()) {
    error(line, "subscript of %s, not an array or pointer", p.ty.str().c_str());
    return l;
  }
  l.ty = q.ty.target();
  l.ok = true;
  if (q.op.isImm()) l.off = q.op.imm;
  else l.base = q.op;
  return l;
}

EV IndexExpr::gen(CG &cg) {
  LV l = lvalue(cg);
  return l.ok ? loadLV(cg, l) : EV{Operand::cst(0), Type::s32()};
}

EV CommaExpr::gen(CG &cg) {
  progOnly(line, "the comma operator");
  l->gen(cg);
  return r->gen(cg);
}

// The operand's type comes from generating it into a block nothing reaches
// (pruned later), so it has no effect; an object's own type is used so that
// arrays do not decay.
EV SizeofExpr::gen(CG &cg) {
  cg.line = line;
  if (progOnly(line, "sizeof")) return EV{Operand::cst(0), Type::u32()};
  Type ty;
  if (!e && dims.empty()) {
    ty = t;
  } else if (!e) {
    DeclItem d{"sizeof operand", nullptr, line};
    d.dims = dims;
    ty = declType(cg, t, d);
  } else if (auto *v = dynamic_cast<VarRef *>(e)) {
    Sym *sym = cg.lookup(v->name);
    if (!sym) error(line, "undeclared identifier '%s'", v->name.c_str());
    ty = sym ? sym->ty : Type::s32();
  } else {
    if (!cg.fn) {
      error(line, "sizeof an expression outside a function");
      return EV{Operand::cst(0), Type::u32()};
    }
    BasicBlock *save = cg.cur;
    BasicBlock *scratch = cg.block("sizeof");
    cg.cur = scratch;
    if (e->isLvalue()) {
      LV l = e->lvalue(cg);
      ty = l.ok ? l.ty : Type::s32();
    } else {
      ty = e->gen(cg).ty;
    }
    cg.jmp(scratch);
    cg.cur = save;
  }
  cg.line = line;
  if (ty.isVoid) error(line, "sizeof void");
  return EV{Operand::cst((int32_t)sizeOf(ty)), Type::u32()};
}

EV UnaryExprNode::gen(CG &cg) {
  EV v = e->gen(cg);
  cg.line = line;
  needValue(v, line);
  Type pt = promote(v.ty);
  switch (op) {
    case '+': return convert(cg, v, pt);
    case '-': return arith(cg, '-', constOf(0, pt), convert(cg, v, pt));
    case '~': return arith(cg, '^', convert(cg, v, pt), constOf(~0ull, pt));
    case '!': {
      if (v.isConst()) return EV{Operand::cst(cvalOf(v) == 0), Type::s32()};
      return EV{S(cg, Cond::EQ, truth(cg, v), Operand::cst(0)), Type::s32()};
    }
  }
  fatal(line, "internal: unary %c", op);
}

void UnaryExprNode::genCond(CG &cg, BasicBlock *t, BasicBlock *f) {
  if (op == '!') e->genCond(cg, f, t);
  else Expr::genCond(cg, t, f);
}

EV BinaryExpr::gen(CG &cg) {
  EV a = l->gen(cg);
  EV b = r->gen(cg);
  cg.line = line;
  return arith(cg, op, a, b);
}

// Pointer comparisons compare the addresses as unsigned words.
static void ptrCompare(EV &a, EV &b) {
  if (!a.ty.isPtr() && !b.ty.isPtr()) return;
  a.ty = Type::u32();
  b.ty = Type::u32();
}

EV CompareExpr::gen(CG &cg) {
  EV a = l->gen(cg);
  EV b = r->gen(cg);
  cg.line = line;
  ptrCompare(a, b);
  needValue(a, line);
  needValue(b, line);
  Type ct = common(a.ty, b.ty);
  Cond cc = ct.sign ? c : unsignedCond(c);
  a = convert(cg, a, ct);
  b = convert(cg, b, ct);
  if (ct.is64()) {
    if (a.isConst() && b.isConst()) {
      uint64_t x = cvalOf(a), y = cvalOf(b);
      bool r;
      switch (cc) {
        case Cond::EQ: r = x == y; break;
        case Cond::NE: r = x != y; break;
        case Cond::LT: r = (int64_t)x < (int64_t)y; break;
        case Cond::GE: r = (int64_t)x >= (int64_t)y; break;
        case Cond::GT: r = (int64_t)x > (int64_t)y; break;
        case Cond::LE: r = (int64_t)x <= (int64_t)y; break;
        case Cond::LTU: r = x < y; break;
        case Cond::GEU: r = x >= y; break;
        case Cond::GTU: r = x > y; break;
        default: r = x <= y; break;
      }
      return EV{Operand::cst(r), Type::s32()};
    }
    return EV{cmp64(cg, cc, a, b), Type::s32()};
  }
  if (a.isConst() && b.isConst()) return EV{Operand::cst(evalCond(cc, a.op.imm, b.op.imm)), Type::s32()};
  Instr *i = new Instr(Op::Set);
  i->cond = cc;
  i->dst = cg.temp();
  i->a = {a.op, b.op};
  cg.emit(i);
  return EV{Operand::reg(i->dst), Type::s32()};
}

void CompareExpr::genCond(CG &cg, BasicBlock *t, BasicBlock *f) {
  EV a = l->gen(cg);
  EV b = r->gen(cg);
  cg.line = line;
  ptrCompare(a, b);
  needValue(a, line);
  needValue(b, line);
  Type ct = common(a.ty, b.ty);
  if (ct.is64()) {
    EV ca = convert(cg, a, ct);
    EV cb = convert(cg, b, ct);
    br64(cg, ct.sign ? c : unsignedCond(c), ca, cb, t, f);
    return;
  }
  a = convert(cg, a, ct);
  b = convert(cg, b, ct);
  cg.br(ct.sign ? c : unsignedCond(c), a.op, b.op, t, f);
}

void LogicalExpr::genCond(CG &cg, BasicBlock *t, BasicBlock *f) {
  BasicBlock *mid = cg.block(op == '&' ? "and" : "or");
  if (op == '&') l->genCond(cg, mid, f);
  else l->genCond(cg, t, mid);
  cg.cur = mid;
  r->genCond(cg, t, f);
}

EV LogicalExpr::gen(CG &cg) {
  cg.line = line;
  if (!cg.fn) {   // constant expression
    EV a = l->gen(cg), b = r->gen(cg);
    if (a.isConst() && b.isConst())
      return EV{Operand::cst(op == '&' ? (cvalOf(a) && cvalOf(b)) : (cvalOf(a) || cvalOf(b))), Type::s32()};
    error(line, "not a constant expression");
    return EV{Operand::cst(0), Type::s32()};
  }
  // the value is computed on two paths through a source variable;
  // SSA construction turns it into a phi
  Reg *v = cg.var("lv");
  BasicBlock *T = cg.block("lt"), *F = cg.block("lf"), *J = cg.block("lj");
  genCond(cg, T, F);
  cg.cur = T;
  cg.copy(v, Operand::cst(1));
  cg.jmp(J);
  cg.cur = F;
  cg.copy(v, Operand::cst(0));
  cg.jmp(J);
  cg.cur = J;
  return EV{Operand::reg(v), Type::s32()};
}

EV CondExprNode::gen(CG &cg) {
  cg.line = line;
  if (!cg.fn) {
    EV cv = c->gen(cg), av = a->gen(cg), bv = b->gen(cg);
    Type ct = common(av.ty, bv.ty);
    if (cv.isConst() && av.isConst() && bv.isConst()) return constOf(cvalOf(cvalOf(cv) ? av : bv), ct);
    error(line, "not a constant expression");
    return EV{Operand::cst(0), Type::s32()};
  }
  BasicBlock *T = cg.block("ct"), *F = cg.block("cf"), *J = cg.block("cj");
  c->genCond(cg, T, F);
  cg.cur = T;
  EV av = a->gen(cg);
  BasicBlock *endT = cg.cur;
  cg.cur = F;
  EV bv = b->gen(cg);
  BasicBlock *endF = cg.cur;
  Type ct;
  if (av.ty.isStruct() || bv.ty.isStruct()) {   // both must be the same struct
    ct = av.ty.isStruct() ? av.ty : bv.ty;
  } else if (av.ty.isPtr() || bv.ty.isPtr()) {
    ct = av.ty.isPtr() ? av.ty : bv.ty;
  } else {
    needValue(av, line);
    needValue(bv, line);
    ct = common(av.ty, bv.ty);
  }
  Sym v = newVar(cg, ct, "cv");
  cg.cur = endT;
  assignSym(cg, &v, convert(cg, av, ct));
  cg.jmp(J);
  cg.cur = endF;
  assignSym(cg, &v, convert(cg, bv, ct));
  cg.jmp(J);
  cg.cur = J;
  return symValue(&v);
}

static Sym *lvalueVar(CG &cg, Expr *e, int line) {
  if (!dynamic_cast<VarRef *>(e) && !dynamic_cast<MemberExpr *>(e)) {
    error(line, "assignment to something that is not a variable");
    return nullptr;
  }
  return e->lvalueSym(cg);
}

EV AssignExpr::gen(CG &cg) {
  cg.line = line;
  if (g_program) {
    if (!lhs->isLvalue()) {
      error(line, "assignment to something that is not an object");
      return rhs->gen(cg);
    }
    LV l = lhs->lvalue(cg);
    EV v = rhs->gen(cg);
    cg.line = line;
    if (!l.ok) return v;
    if (op) v = arith(cg, op, loadLV(cg, l), v);
    EV o = convert(cg, v, l.ty);
    storeLV(cg, l, o);
    return o;
  }
  Sym *s = lvalueVar(cg, lhs, line);
  EV v = rhs->gen(cg);
  cg.line = line;
  if (!s) return v;
  if (op) v = arith(cg, op, symValue(s), v);
  EV o = convert(cg, v, s->ty);
  assignSym(cg, s, o);
  return o;
}

EV IncDecExpr::gen(CG &cg) {
  cg.line = line;
  if (g_program && !(dynamic_cast<VarRef *>(e) || dynamic_cast<MemberExpr *>(e)) && e->isLvalue()) {
    LV l = e->lvalue(cg);   // *p, a[i]: memory, so the old value is a load
    cg.line = line;
    if (!l.ok || !l.ty.isScalar()) {
      if (l.ok) error(line, "++/-- on %s", l.ty.str().c_str());
      return EV{Operand::cst(0), Type::s32()};
    }
    EV old = loadLV(cg, l);
    EV n = convert(cg, arith(cg, op, old, EV{Operand::cst(1), Type::s32()}), l.ty);
    storeLV(cg, l, n);
    return prefix ? n : old;
  }
  if (g_program) {
    LV l = e->lvalue(cg);
    cg.line = line;
    if (!l.ok) return EV{Operand::cst(0), Type::s32()};
    if (!l.sym) {
      if (!l.ty.isScalar()) {
        error(line, "++/-- on %s", l.ty.str().c_str());
        return EV{Operand::cst(0), Type::s32()};
      }
      EV old = loadLV(cg, l);
      EV n = convert(cg, arith(cg, op, old, EV{Operand::cst(1), Type::s32()}), l.ty);
      storeLV(cg, l, n);
      return prefix ? n : old;
    }
  }
  Sym *s = lvalueVar(cg, e, line);
  if (!s) return EV{Operand::cst(0), Type::s32()};
  if (s->ty.isStruct()) {
    error(line, "++/-- on a struct");
    return EV{Operand::cst(0), Type::s32()};
  }
  EV old = symValue(s);
  if (!prefix) {   // the old value outlives the assignment
    Reg *t = cg.temp();
    cg.copy(t, old.op);
    old.op = Operand::reg(t);
    if (s->ty.is64()) {
      Reg *th = cg.temp();
      cg.copy(th, old.hi);
      old.hi = Operand::reg(th);
    }
  }
  EV nv = arith(cg, op, old, EV{Operand::cst(1), Type::s32()});
  EV n = convert(cg, nv, s->ty);
  assignSym(cg, s, n);
  return prefix ? n : old;
}

EV CastExpr::gen(CG &cg) {
  if (t.isPtr() && progOnly(line, "pointers")) return EV{Operand::cst(0), Type::u32()};
  EV v = e->gen(cg);
  cg.line = line;
  EV r = convert(cg, v, t);
  r.ty = t;
  return r;
}

EV CallExpr::gen(CG &cg) {
  cg.line = line;
  if (name.compare(0, 2, "__") == 0) {
    if (const EntryReg *er = findEntryReg(name)) {
      if (!args.empty()) error(line, "%s takes no arguments", name.c_str());
      if (!cg.fn || !cg.rootFd->entry) {
        error(line, "%s is only available in an entry function", name.c_str());
        return EV{Operand::cst(0), Type::u32()};
      }
      for (Reg *r : cg.fn->entryRegs)
        if (r->precolor == er->reg) return EV{Operand::reg(r), Type::u32()};
      Reg *r = cg.fn->newReg(name.substr(2));
      r->precolor = er->reg;
      cg.fn->entryRegs.push_back(r);
      return EV{Operand::reg(r), Type::u32()};
    }
    const IntrinsicDesc *d = findIntrinsic(name);
    if (!d) {
      error(line, "unknown intrinsic '%s'", name.c_str());
      return EV{Operand::cst(0), Type::u32()};
    }
    return genIntrinsic(cg, d);
  }
  auto it = cg.fns.find(name);
  if (it == cg.fns.end()) {
    error(line, "call to undeclared function '%s'", name.c_str());
    return EV{Operand::cst(0), Type::s32()};
  }
  FnDecl *callee = it->second;
  if (callee->entry) return genJump(cg, callee);
  if (callee->proto) {
    error(line, "'%s' is declared but never defined", name.c_str());
    return zeroOf(callee->ret);
  }
  if (callee->params.size() != args.size()) {
    error(line, "'%s' takes %zu arguments, %zu given", name.c_str(), callee->params.size(), args.size());
    return zeroOf(callee->ret);
  }
  if (!cg.fn) {
    error(line, "not a constant expression");
    return zeroOf(callee->ret);
  }
  if (callee->isInline) return genInline(cg, callee);
  std::vector<Operand> ops;   // every argument's words: 64-bit low first, structs field by field
  Sym sres;
  if (callee->sret) {   // the result is written to a frame object whose address goes first
    sres = frameSym(cg, callee->ret);
    ops.push_back(addrOfLV(cg, symLV(&sres)));
  }
  for (size_t i = 0; i < args.size(); i++) {
    EV v = args[i]->gen(cg);
    cg.line = line;
    evWords(convert(cg, v, callee->params[i].t), ops);
  }
  if (callee->fn->isAsm && callee->fn->params.size() > (size_t)callee->fn->asmArgs) {
    // the entry-ABI registers a hand-written routine reads: passed implicitly, in place
    if (!cg.rootFd->entry) {
      error(line, "'%s' reads entry-ABI registers, so only entry functions can call it", name.c_str());
    } else {
      for (size_t k = callee->fn->asmArgs; k < callee->fn->params.size(); k++) {
        int reg = callee->fn->params[k]->precolor;
        Reg *r = nullptr;
        for (Reg *e : cg.fn->entryRegs)
          if (e->precolor == reg) r = e;
        if (!r) {
          static const char *entryNames[] = {"", "opword", "ext01", "ext23", "next_pc"};   // as __opword() etc. name them
          r = cg.fn->newReg(entryNames[reg]);
          r->precolor = reg;
          cg.fn->entryRegs.push_back(r);
        }
        ops.push_back(Operand::reg(r));
      }
    }
  }
  Instr *c = new Instr(Op::Call);
  c->callee = callee->fn;
  c->a = ops;
  int rw = callee->sret ? 0 : callee->ret.words();
  if (rw) c->dst = cg.temp();
  cg.emit(c);
  cg.fn->callees.insert(callee->fn);
  if (callee->sret) return loadLV(cg, symLV(&sres));
  if (!rw) return EV{Operand(), Type::voidType()};
  std::vector<Operand> res = {Operand::reg(c->dst)};
  if (rw == 2) {
    Instr *h = new Instr(Op::CallRes);
    h->callee = callee->fn;
    h->dst = cg.temp();
    cg.emit(h);
    res.push_back(Operand::reg(h->dst));
  }
  size_t k = 0;
  return evFromWords(callee->ret, res, k);
}

// A call to an entry function: a jump, since an entry function never returns.
// The arguments are the entry-ABI values it reads (__opword() = x1 first).
EV CallExpr::genJump(CG &cg, FnDecl *callee) {
  if (args.size() > 4) error(line, "'%s' is an entry function: at most 4 arguments (__opword() .. __next_pc())", name.c_str());
  Instr *c = new Instr(Op::Call);
  c->callee = callee->fn;
  for (auto &x : args) {
    EV v = x->gen(cg);
    cg.line = line;
    evWords(convert(cg, v, Type::u32()), c->a);
  }
  if (g_errors) c->a.resize(std::min(c->a.size(), (size_t)4));
  cg.emit(c);
  cg.emit(new Instr(Op::Stop));
  cg.endWithDeadBlock();
  return EV{Operand(), Type::voidType()};
}

// An inline call: the callee's body is generated here, with its parameters
// bound to new variables (or, for reference parameters, to the caller's
// variables) and `return` assigning the result and jumping to the end.
EV CallExpr::genInline(CG &cg, FnDecl *callee) {
  for (InlineFrame *f : cg.inl)
    if (f->fd == callee) {
      error(line, "inline function '%s' calls itself (recursion is not allowed in millicode)", name.c_str());
      return zeroOf(callee->ret);
    }
  // arguments are evaluated in the caller's scope
  std::vector<EV> vals(args.size());
  std::vector<Sym *> refs(args.size(), nullptr);
  for (size_t i = 0; i < args.size(); i++) {
    const Param &p = callee->params[i];
    if (p.ref) {
      refs[i] = lvalueVar(cg, args[i], line);
      if (refs[i] && !(refs[i]->ty == p.t))
        error(line, "argument %zu of '%s' is a reference to %s, but %s was passed", i + 1, name.c_str(),
              p.t.str().c_str(), refs[i]->ty.str().c_str());
    } else {
      vals[i] = args[i]->gen(cg);
    }
  }
  cg.line = line;
  InlineFrame fr;
  fr.fd = callee;
  fr.join = cg.block("inl");
  if (!callee->ret.isVoid) fr.ret = newVar(cg, callee->ret, callee->name + ".ret");
  size_t savedFloor = cg.floor;
  FnDecl *savedFd = cg.fd;
  std::vector<BasicBlock *> savedBreaks, savedConts;
  std::vector<SwitchCtx *> savedSwitches;
  std::swap(savedBreaks, cg.breaks);
  std::swap(savedConts, cg.conts);
  std::swap(savedSwitches, cg.switches);
  cg.scopes.emplace_back();
  cg.floor = cg.scopes.size() - 1;
  for (size_t i = 0; i < args.size(); i++) {
    const Param &p = callee->params[i];
    Sym s;
    if (p.ref) {
      if (!refs[i] || !(refs[i]->ty == p.t)) s = newVar(cg, p.t, p.name);   // error recovery
      else {
        s.ty = p.t;
        s.alias = refs[i];
      }
    } else {
      s = newVar(cg, p.t, p.name);
      assignSym(cg, &s, convert(cg, vals[i], p.t));
    }
    cg.declare(p.name, s, callee->line);
  }
  cg.fd = callee;
  cg.inl.push_back(&fr);
  LabelMap labels, *savedLabels = cg.labels;
  cg.labels = &labels;
  callee->body->gen(cg);
  checkLabels(labels);
  cg.labels = savedLabels;
  cg.line = callee->line;
  if (!cg.cur->terminated()) {
    if (callee->ret.isVoid) {
      cg.jmp(fr.join);
    } else {   // reported later, and only if reachable
      Instr *i = new Instr(Op::Stop);
      i->falloff = true;
      cg.emit(i);
    }
  }
  cg.inl.pop_back();
  cg.fd = savedFd;
  cg.scopes.pop_back();
  cg.floor = savedFloor;
  std::swap(savedBreaks, cg.breaks);
  std::swap(savedConts, cg.conts);
  std::swap(savedSwitches, cg.switches);
  cg.cur = fr.join;
  cg.line = line;
  if (callee->ret.isVoid) return EV{Operand(), Type::voidType()};
  return symValue(&fr.ret);
}

// Program mode keeps to the uisa base operations: no guest state, flags,
// memory spaces or millicode control.
static bool programIntrinsic(const IntrinsicDesc *d) {
  if (d->side_effects || d->noreturn || d->flags || d->tied >= 0) return false;
  if (strpbrk(d->args, "mt")) return false;
  std::string m(d->asmfmt, strcspn(d->asmfmt, " "));
  if (m.find('.') != std::string::npos) return false;   // guest-sized and memory ops
  static const char *excluded[] = {"rdg", "rdccr", "csrr", "irqack", "s", "sel"};
  for (const char *x : excluded)
    if (m == x) return false;
  return true;
}

EV CallExpr::genIntrinsic(CG &cg, const IntrinsicDesc *d) {
  if (g_program && !programIntrinsic(d)) {
    error(line, "%s is not available in program mode (only uisa base operations are)", d->name);
    return EV{Operand::cst(0), Type::u32()};
  }
  size_t n = strlen(d->args);
  if (args.size() != n) {
    error(line, "%s takes %zu arguments, %zu given", d->name, n, args.size());
    return EV{Operand::cst(0), Type::u32()};
  }
  std::vector<EV> vals;
  for (Expr *e : args) {
    vals.push_back(e->gen(cg));
    needValue(vals.back(), line);
  }
  cg.line = line;
  // constant guest register index -> name the register directly
  if (!strcmp(d->name, "__rdg") && vals[0].isConst()) {
    int idx = vals[0].op.imm;
    if (idx < 0 || idx > 17) error(line, "__rdg: guest register index %d out of range", idx);
    Instr *i = new Instr(Op::Copy);
    i->dst = cg.temp();
    i->a = {Operand::preg(32 + (idx & 31))};
    cg.emit(i);
    return EV{Operand::reg(i->dst), Type::u32()};
  }
  if (!strcmp(d->name, "__wrg") && vals[0].isConst()) {
    int idx = vals[0].op.imm;
    if (idx < 0 || idx > 17) error(line, "__wrg: guest register index %d out of range", idx);
    Instr *i = new Instr(Op::PWrite);
    i->phys = 32 + (idx & 31);
    i->a = {vals[1].op};
    cg.emit(i);
    return EV{Operand(), Type::voidType()};
  }
  Instr *i = new Instr(Op::Intrin);
  i->in = d;
  for (size_t k = 0; k < n; k++) {
    if (d->args[k] == 'i') {
      if (!vals[k].isConst()) {
        error(line, "%s: argument %zu must be a constant", d->name, k + 1);
        i->a.push_back(Operand::cst(0));
        continue;
      }
      int32_t v = vals[k].op.imm;
      if (v < d->range[k].lo || v > d->range[k].hi || v % d->range[k].scale)
        error(line, "%s: argument %zu (%d) out of range [%d, %d]", d->name, k + 1, v, d->range[k].lo, d->range[k].hi);
      i->a.push_back(Operand::cst(v));
    } else {
      i->a.push_back(vals[k].op);
    }
  }
  if (d->has_result) i->dst = cg.temp();
  cg.emit(i);
  if (d->noreturn) {
    Instr *s = new Instr(Op::Stop);
    cg.emit(s);
    cg.endWithDeadBlock();
  }
  if (!d->has_result) return EV{Operand(), Type::voidType()};
  return EV{Operand::reg(i->dst), Type::u32()};
}

// ---------------------------------------------------------------------------
// statements
// ---------------------------------------------------------------------------
void Block::gen(CG &cg) {
  cg.scopes.emplace_back();
  for (Stmt *s : stmts) s->gen(cg);
  cg.scopes.pop_back();
}

// The declared type: the pointers and array dimensions of the declarator
// applied to the base type; `[]` takes its length from the initializer.
static Type declType(CG &cg, Type t, const DeclItem &d) {
  if (d.ptrs) progOnly(d.line, "pointers");
  if (!d.dims.empty()) progOnly(d.line, "arrays");
  if (d.list) progOnly(d.line, "braced initializers");
  for (int k = 0; k < d.ptrs; k++) t = Type::ptrTo(t);
  for (int k = (int)d.dims.size() - 1; k >= 0; k--) {
    int n = -1;
    if (d.dims[k]) {
      EV v = d.dims[k]->gen(cg);
      if (!v.isConst() || (int64_t)cvalOf(v) <= 0 || cvalOf(v) > 0x1000000)
        error(d.line, "array dimension of '%s' must be a positive constant", d.name);
      else n = (int)cvalOf(v);
    } else if (k != 0 || !d.list) {
      error(d.line, "array '%s' needs a dimension", d.name);
    } else {
      n = (int)d.list->items.size();
    }
    if (t.isVoid) error(d.line, "array of void");
    t = Type::arrayOf(t, std::max(n, 1));
  }
  if (t.isVoid) error(d.line, "variable '%s' declared void", d.name);
  return t;
}

// Write a constant of type t into the data section at byte offset off.
static void putData(std::vector<uint8_t> &data, size_t off, const Type &t, const EV &v, int line) {
  if (!v.isConst()) {
    error(line, "initializer of a global is not a constant expression");
    return;
  }
  uint64_t x = cvalOf(v);
  int n = t.isPtr() ? 4 : t.bits / 8;
  for (int k = 0; k < n; k++) data[off + k] = (uint8_t)(x >> (8 * (n - 1 - k)));
}

// Initialize an object (or part of one, at `extra` bytes): with stores, or
// in the data section when `data` is given (constants only).
static void initObject(CG &cg, const LV &l, const Type &t, int32_t extra, Expr *e, InitList *list,
                       std::vector<uint8_t> *data, int line) {
  if (list) {
    if (t.isArray()) {
      if ((int)list->items.size() > t.arrLen) error(line, "too many initializers for %s", t.str().c_str());
      int sz = sizeOf(t.target());
      for (size_t k = 0; k < list->items.size() && (int)k < t.arrLen; k++)
        initObject(cg, l, t.target(), extra + (int32_t)k * sz, list->items[k].first, list->items[k].second, data, line);
    } else if (t.isStruct()) {
      if (list->items.size() > t.sd->fields.size()) error(line, "too many initializers for %s", t.str().c_str());
      for (size_t k = 0; k < list->items.size() && k < t.sd->fields.size(); k++)
        initObject(cg, l, t.sd->fields[k].second, extra + fieldOffset(t.sd, (int)k), list->items[k].first,
                   list->items[k].second, data, line);
    } else if (list->items.size() == 1) {
      initObject(cg, l, t, extra, list->items[0].first, list->items[0].second, data, line);
    } else {
      error(line, "braced initializer for %s", t.str().c_str());
    }
    return;
  }
  if (t.isArray() || (data && t.isStruct())) {
    error(line, "%s needs a braced initializer", t.str().c_str());
    return;
  }
  EV v = e->gen(cg);
  cg.line = line;
  v = convert(cg, v, t);
  if (data) {
    size_t off = (size_t)(l.off - (int32_t)PROG_DATA_BASE + extra);
    if (t.is64()) {
      putData(*data, off, Type::u32(), EV{v.hi, Type::u32()}, line);
      putData(*data, off + 4, Type::u32(), EV{v.op, Type::u32()}, line);
    } else {
      putData(*data, off, t, v, line);
    }
  } else {
    storeTyped(cg, l, t, extra, v);
  }
}

void DeclStmt::gen(CG &cg) {
  if (g_program) {
    for (auto &it : items) {
      cg.line = it.line;
      Type ty = declType(cg, t, it);
      bool mem = hasArray(ty) || it.list || cg.addrTaken[cg.fd].count(it.name);
      Sym s;
      if (mem) {
        s = frameSym(cg, ty);
        LV l = symLV(&s);
        if (it.list)   // the elements not named are zero
          for (int w = 0; w < sizeOf(ty); w += 4) storeWord(cg, l, w, 4, Operand::cst(0));
        if (it.init || it.list) initObject(cg, l, ty, 0, it.init, it.list, nullptr, it.line);
      } else {
        s = newVar(cg, ty, it.name);
        if (it.init) {
          EV v = it.init->gen(cg);
          cg.line = it.line;
          assignSym(cg, &s, convert(cg, v, ty));
        }
      }
      cg.declare(it.name, s, it.line);
    }
    return;
  }
  for (auto &it : items) {
    cg.line = it.line;
    if (it.ptrs || !it.dims.empty() || it.list) declType(cg, t, it);   // reports them
    Sym s;
    s.ty = t;
    if (isConst) {
      if (!it.init) error(it.line, "constant '%s' needs a value", it.name);
      EV v = it.init ? it.init->gen(cg) : constOf(0, t);
      if (!v.isConst()) error(it.line, "initializer of constant '%s' is not a constant expression", it.name);
      s.isConst = true;
      s.cval = v.isConst() ? cvalOf(constOf(cvalOf(v), t)) : 0;
      cg.declare(it.name, s, it.line);
      continue;
    }
    s = newVar(cg, t, it.name);
    if (it.init) {
      EV v = it.init->gen(cg);
      cg.line = it.line;
      assignSym(cg, &s, convert(cg, v, t));
    }
    cg.declare(it.name, s, it.line);   // C scope starts after the declarator
  }
}

void ExprStmt::gen(CG &cg) { e->gen(cg); }

void IfStmt::gen(CG &cg) {
  cg.line = line;
  BasicBlock *T = cg.block("then"), *J = cg.block("endif");
  BasicBlock *E = e ? cg.block("else") : J;
  c->genCond(cg, T, E);
  cg.cur = T;
  t->gen(cg);
  cg.jmp(J);
  if (e) {
    cg.cur = E;
    e->gen(cg);
    cg.jmp(J);
  }
  cg.cur = J;
}

void WhileStmt::gen(CG &cg) {
  cg.line = line;
  BasicBlock *H = cg.block("while"), *B = cg.block("body"), *X = cg.block("wend");
  cg.jmp(H);
  cg.cur = H;
  c->genCond(cg, B, X);
  cg.cur = B;
  cg.breaks.push_back(X);
  cg.conts.push_back(H);
  body->gen(cg);
  cg.breaks.pop_back();
  cg.conts.pop_back();
  cg.jmp(H);
  cg.cur = X;
}

void DoWhileStmt::gen(CG &cg) {
  cg.line = line;
  BasicBlock *B = cg.block("do"), *C = cg.block("dcond"), *X = cg.block("dend");
  cg.jmp(B);
  cg.cur = B;
  cg.breaks.push_back(X);
  cg.conts.push_back(C);
  body->gen(cg);
  cg.breaks.pop_back();
  cg.conts.pop_back();
  cg.jmp(C);
  cg.cur = C;
  c->genCond(cg, B, X);
  cg.cur = X;
}

void ForStmt::gen(CG &cg) {
  cg.line = line;
  cg.scopes.emplace_back();
  if (init) init->gen(cg);
  BasicBlock *H = cg.block("for"), *B = cg.block("fbody"), *S = cg.block("fstep"), *X = cg.block("fend");
  cg.jmp(H);
  cg.cur = H;
  if (c) c->genCond(cg, B, X);
  else cg.jmp(B);
  cg.cur = B;
  cg.breaks.push_back(X);
  cg.conts.push_back(S);
  body->gen(cg);
  cg.breaks.pop_back();
  cg.conts.pop_back();
  cg.jmp(S);
  cg.cur = S;
  if (step) step->gen(cg);
  cg.jmp(H);
  cg.cur = X;
  cg.scopes.pop_back();
}

// A literal or a named constant's value, without generating code.
static bool constValue(CG &cg, Expr *x, uint64_t &out) {
  if (auto *l = dynamic_cast<IntLit *>(x)) { out = l->value; return true; }
  if (auto *r = dynamic_cast<VarRef *>(x)) {
    Sym *s = cg.lookup(r->name);
    if (s && s->isConst) { out = s->cval; return true; }
  }
  return false;
}

// Switch lowering. Three or more cases with small values become an n-way
// bx: `switch ((x >> k) & (2^w - 1))` indexes the table with that field of x
// directly; any other switch whose cases lie in 0..63 checks the range first.
// Otherwise a compare chain.
void SwitchStmt::gen(CG &cg) {
  cg.line = line;
  Expr *field = nullptr;   // x of (x >> k) & mask
  int lsb = 0, fw = 0, ncase = 0;
  for (Stmt *s : body->stmts)
    if (auto *cl = dynamic_cast<CaseLabel *>(s))
      if (cl->value) ncase++;
  if (auto *be = ncase >= 3 ? dynamic_cast<BinaryExpr *>(e) : nullptr) {
    uint64_t m, k;
    if (be->op == '&' && constValue(cg, be->r, m) && m && m <= 0x7fff && !(m & (m + 1))) {
      fw = __builtin_popcountll(m);
      field = be->l;
      auto *sh = dynamic_cast<BinaryExpr *>(be->l);
      if (sh && sh->op == 'R' && constValue(cg, sh->r, k) && k > 0 && k + fw <= 32) {
        lsb = (int)k;
        field = sh->l;
      }
    }
  }
  EV v, fv;
  if (field) {
    fv = field->gen(cg);
    needValue(fv, line);
    if (fv.ty.is64() || fv.isConst()) {   // not for bx: rebuild the plain value
      field = nullptr;
      v = e->gen(cg);
    } else {
      v = EV{fv.op, promote(fv.ty)};
    }
  } else {
    v = e->gen(cg);
  }
  needValue(v, line);
  Type st = promote(v.ty);
  SwitchCtx ctx;
  BasicBlock *X = cg.block("swend"), *def = nullptr;
  std::map<uint64_t, BasicBlock *> cases;
  std::vector<std::pair<uint64_t, BasicBlock *>> order;
  EV sv = convert(cg, v, st);
  for (Stmt *s : body->stmts) {
    CaseLabel *cl = dynamic_cast<CaseLabel *>(s);
    if (!cl) continue;
    BasicBlock *b = cg.block(cl->value ? "case" : "default");
    ctx.blocks[cl] = b;
    if (!cl->value) {
      if (def) error(cl->line, "duplicate default label");
      def = b;
      continue;
    }
    EV k = cl->value->gen(cg);
    if (!k.isConst()) {
      error(cl->line, "case label is not a constant expression");
      continue;
    }
    uint64_t kv = cvalOf(constOf(cvalOf(k), st));
    if (cases.count(kv)) error(cl->line, "duplicate case value %lld", (long long)kv);
    cases[kv] = b;
    order.push_back({kv, b});
  }
  cg.line = line;
  uint64_t maxv = 0;
  for (auto &p : order) maxv = std::max(maxv, p.first);
  int tw = 0;                                // table index width
  if (field) tw = fw;
  else if (!st.is64() && maxv < 64) while ((1ull << tw) <= maxv) tw++;
  if (order.size() >= 3 && tw > 0) {
    BasicBlock *other = def ? def : X;
    Operand x = field ? fv.op : sv.op;
    if (!field) {                            // out of the table's range: default
      BasicBlock *in = cg.block("swtable");
      cg.br(Cond::GEU, x, Operand::cst(1 << tw), other, in);
      cg.cur = in;
    }
    Instr *s = new Instr(Op::Switch);
    s->a = {x};
    s->swLsb = lsb;
    s->swWidth = tw;
    for (uint64_t n = 0; n < (1ull << tw); n++) s->targets.push_back(cases.count(n) ? cases[n] : other);
    cg.emit(s);
    order.clear();                           // no compare chain
    cg.endWithDeadBlock();
  }
  for (auto &p : order) {
    BasicBlock *next = cg.block("swnext");
    if (st.is64()) br64(cg, Cond::EQ, sv, constOf(p.first, st), p.second, next);
    else cg.br(Cond::EQ, sv.op, constOf(p.first, st).op, p.second, next);
    cg.cur = next;
  }
  cg.jmp(def ? def : X);
  cg.endWithDeadBlock();
  cg.breaks.push_back(X);
  cg.switches.push_back(&ctx);
  body->gen(cg);
  cg.switches.pop_back();
  cg.breaks.pop_back();
  cg.jmp(X);
  cg.cur = X;
}

void CaseLabel::gen(CG &cg) {
  cg.line = line;
  if (cg.switches.empty() || !cg.switches.back()->blocks.count(this)) {
    error(line, "case label not directly inside a switch body");
    return;
  }
  BasicBlock *b = cg.switches.back()->blocks[this];
  cg.jmp(b);
  cg.cur = b;
}

void ReturnStmt::gen(CG &cg) {
  cg.line = line;
  FnDecl *fd = cg.fd;
  if (fd->entry) {
    error(line, "entry function '%s' cannot return; end it with __gexit() or __gfault()", fd->name.c_str());
    return;
  }
  EV rv;
  if (e) {
    EV v = e->gen(cg);
    cg.line = line;
    if (fd->ret.isVoid) error(line, "void function '%s' returns a value", fd->name.c_str());
    else rv = convert(cg, v, fd->ret);
  } else if (!fd->ret.isVoid) {
    error(line, "function '%s' must return a value", fd->name.c_str());
    rv = zeroOf(fd->ret);
  }
  if (!cg.inl.empty()) {   // inside an inline expansion: assign the result, go to the end
    InlineFrame *fr = cg.inl.back();
    if (!fd->ret.isVoid) assignSym(cg, &fr->ret, rv);
    cg.jmp(fr->join);
    cg.endWithDeadBlock();
    return;
  }
  Instr *r = new Instr(Op::Ret);
  if (fd->sret) {
    LV l;
    l.ty = fd->ret;
    l.ok = true;
    l.base = Operand::reg(cg.sretPtr);
    storeLV(cg, l, rv);
  } else if (!fd->ret.isVoid) {
    evWords(rv, r->a);
  }
  cg.emit(r);
  cg.endWithDeadBlock();
}

static BasicBlock *labelBlock(CG &cg, const std::string &n, int line) {
  LabelInfo &l = (*cg.labels)[n];
  if (!l.b) {
    l.b = cg.block(n.c_str());
    l.line = line;
  }
  return l.b;
}

// Every goto names a label of the same body.
static void checkLabels(LabelMap &m) {
  for (auto &l : m)
    if (!l.second.defined) error(l.second.line, "goto to undefined label '%s'", l.first.c_str());
}

void GotoStmt::gen(CG &cg) {
  cg.line = line;
  cg.jmp(labelBlock(cg, label, line));
  cg.endWithDeadBlock();
}

void LabelStmt::gen(CG &cg) {
  cg.line = line;
  LabelInfo &l = (*cg.labels)[label];
  if (l.defined) error(line, "label '%s' defined twice", label.c_str());
  BasicBlock *b = labelBlock(cg, label, line);
  (*cg.labels)[label].defined = true;
  cg.jmp(b);
  cg.cur = b;
  s->gen(cg);
}

void BreakStmt::gen(CG &cg) {
  cg.line = line;
  if (cg.breaks.empty()) error(line, "break outside a loop or switch");
  else cg.jmp(cg.breaks.back());
  cg.endWithDeadBlock();
}

void ContinueStmt::gen(CG &cg) {
  cg.line = line;
  if (cg.conts.empty()) error(line, "continue outside a loop");
  else cg.jmp(cg.conts.back());
  cg.endWithDeadBlock();
}

// ---------------------------------------------------------------------------
// translation unit
// ---------------------------------------------------------------------------
// extern RET name(PARAMS) asm("ARGS -> RESULTS; reads R...; clobbers R...; depth N"):
// a hand-written routine (millicode/*.s) called with a fixed register
// contract. ARGS and RESULTS list one x register per word; `reads` names
// entry-ABI registers (x1-x4) it reads, passed implicitly (so only entry
// functions may call it); `clobbers` lists the other registers it may write
// (xA-xB ranges allowed); `depth` is the return-stack entries it uses, its
// own call included (default 1). Its argument, result and clobbered
// registers are all treated as written by the call.
static void declareAsm(FnDecl *fd) {
  Function *f = fd->fn;
  f->isAsm = true;
  std::vector<int> args, rets, reads, clobbers;
  std::string spec = fd->asmSpec;
  auto bad = [&](const std::string &why) {
    error(fd->line, "asm contract of '%s': %s", fd->name.c_str(), why.c_str());
  };
  auto regList = [&](const std::string &txt, std::vector<int> &out) {
    size_t i = 0;
    while (i < txt.size()) {
      if (isspace((unsigned char)txt[i]) || txt[i] == ',') { i++; continue; }
      size_t j = i;
      while (j < txt.size() && !isspace((unsigned char)txt[j]) && txt[j] != ',') j++;
      std::string tok = txt.substr(i, j - i);
      i = j;
      int a, b;
      char x1, x2;
      if (sscanf(tok.c_str(), "%c%d-%c%d", &x1, &a, &x2, &b) == 4 && x1 == 'x' && x2 == 'x') {
      } else if (sscanf(tok.c_str(), "%c%d", &x1, &a) == 2 && x1 == 'x' && tok == "x" + std::to_string(a)) {
        b = a;
      } else {
        bad("'" + tok + "' is not a register (x1-x31) or range");
        continue;
      }
      if (a < 1 || b > numColors() || a > b) { bad("bad register '" + tok + "'"); continue; }
      for (int r = a; r <= b; r++) out.push_back(r);
    }
  };
  size_t pos = 0;
  bool first = true;
  while (pos <= spec.size()) {
    size_t semi = spec.find(';', pos);
    std::string part = spec.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
    pos = semi == std::string::npos ? spec.size() + 1 : semi + 1;
    size_t k = part.find_first_not_of(" \t");
    if (k == std::string::npos) { first = false; continue; }
    part = part.substr(k);
    if (first) {
      size_t arrow = part.find("->");
      regList(part.substr(0, arrow), args);
      if (arrow != std::string::npos) regList(part.substr(arrow + 2), rets);
    } else if (part.compare(0, 6, "reads ") == 0) {
      regList(part.substr(6), reads);
    } else if (part.compare(0, 9, "clobbers ") == 0) {
      regList(part.substr(9), clobbers);
    } else if (part.compare(0, 6, "depth ") == 0) {
      f->asmDepth = atoi(part.c_str() + 6);
      if (f->asmDepth < 1) bad("bad depth");   // the return-stack limit is checked with the call graph
    } else {
      bad("unknown clause '" + part + "'");
    }
    first = false;
  }
  int words = 0;
  for (auto &p : fd->params) {
    if (p.ref) bad("reference parameters are not allowed");
    words += p.t.words();
  }
  if ((int)args.size() != words)
    bad(std::to_string(args.size()) + " argument registers for " + std::to_string(words) + " argument words");
  if ((int)rets.size() != fd->ret.words())
    bad(std::to_string(rets.size()) + " result registers for " + std::to_string(fd->ret.words()) + " result words");
  for (int r : reads)
    if (r > 4) bad("reads x" + std::to_string(r) + ": only the entry-ABI registers x1-x4 can be read implicitly");
  std::set<int> written;
  auto fixed = [&](int r, const char *n) {
    Reg *v = f->newReg(n);
    v->precolor = v->color = r;
    return v;
  };
  for (int r : args) { f->params.push_back(fixed(r, "arg")); written.insert(r); }
  f->asmArgs = (int)args.size();
  for (int r : reads) f->params.push_back(fixed(r, "in"));
  for (int r : rets) {
    if (!written.insert(r).second && std::find(args.begin(), args.end(), r) == args.end())
      bad("x" + std::to_string(r) + " returns two result words");
    f->retRegs.push_back(fixed(r, "ret"));
  }
  for (int r : clobbers)
    if (written.insert(r).second) f->clobberRegs.push_back(fixed(r, "clobber"));
}

// Program mode: the local variables (and parameters) of a body whose
// address is taken (`&x`, `&x.f`); they live in the frame, not in registers.
static void addrTakenE(Expr *e, std::set<std::string> &out);
static void addrTakenS(Stmt *s, std::set<std::string> &out) {
  if (!s) return;
  if (auto *b = dynamic_cast<Block *>(s)) {
    for (Stmt *x : b->stmts) addrTakenS(x, out);
  } else if (auto *d = dynamic_cast<DeclStmt *>(s)) {
    for (auto &it : d->items) {
      addrTakenE(it.init, out);
      std::vector<InitList *> todo{it.list};
      while (!todo.empty()) {
        InitList *l = todo.back();
        todo.pop_back();
        if (!l) continue;
        for (auto &x : l->items) {
          addrTakenE(x.first, out);
          todo.push_back(x.second);
        }
      }
    }
  } else if (auto *x = dynamic_cast<ExprStmt *>(s)) {
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<IfStmt *>(s)) {
    addrTakenE(x->c, out);
    addrTakenS(x->t, out);
    addrTakenS(x->e, out);
  } else if (auto *x = dynamic_cast<WhileStmt *>(s)) {
    addrTakenE(x->c, out);
    addrTakenS(x->body, out);
  } else if (auto *x = dynamic_cast<DoWhileStmt *>(s)) {
    addrTakenS(x->body, out);
    addrTakenE(x->c, out);
  } else if (auto *x = dynamic_cast<ForStmt *>(s)) {
    addrTakenS(x->init, out);
    addrTakenE(x->c, out);
    addrTakenE(x->step, out);
    addrTakenS(x->body, out);
  } else if (auto *x = dynamic_cast<SwitchStmt *>(s)) {
    addrTakenE(x->e, out);
    addrTakenS(x->body, out);
  } else if (auto *x = dynamic_cast<ReturnStmt *>(s)) {
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<LabelStmt *>(s)) {
    addrTakenS(x->s, out);
  }
}
static void addrTakenE(Expr *e, std::set<std::string> &out) {
  if (!e) return;
  if (auto *x = dynamic_cast<AddrOfExpr *>(e)) {
    Expr *r = x->e;
    while (auto *m = dynamic_cast<MemberExpr *>(r)) r = m->base;
    if (auto *v = dynamic_cast<VarRef *>(r)) out.insert(v->name);
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<MemberExpr *>(e)) {
    addrTakenE(x->base, out);
  } else if (auto *x = dynamic_cast<UnaryExprNode *>(e)) {
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<BinaryExpr *>(e)) {
    addrTakenE(x->l, out);
    addrTakenE(x->r, out);
  } else if (auto *x = dynamic_cast<CompareExpr *>(e)) {
    addrTakenE(x->l, out);
    addrTakenE(x->r, out);
  } else if (auto *x = dynamic_cast<LogicalExpr *>(e)) {
    addrTakenE(x->l, out);
    addrTakenE(x->r, out);
  } else if (auto *x = dynamic_cast<CondExprNode *>(e)) {
    addrTakenE(x->c, out);
    addrTakenE(x->a, out);
    addrTakenE(x->b, out);
  } else if (auto *x = dynamic_cast<AssignExpr *>(e)) {
    addrTakenE(x->lhs, out);
    addrTakenE(x->rhs, out);
  } else if (auto *x = dynamic_cast<IncDecExpr *>(e)) {
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<CastExpr *>(e)) {
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<CallExpr *>(e)) {
    for (Expr *a : x->args) addrTakenE(a, out);
  } else if (auto *x = dynamic_cast<DerefExpr *>(e)) {
    addrTakenE(x->e, out);
  } else if (auto *x = dynamic_cast<IndexExpr *>(e)) {
    addrTakenE(x->a, out);
    addrTakenE(x->i, out);
  } else if (auto *x = dynamic_cast<CommaExpr *>(e)) {
    addrTakenE(x->l, out);
    addrTakenE(x->r, out);
  }
}

Program *generateTAC(TransUnit *tu) {
  CG cg;
  cg.prog = new Program();
  cg.scopes.emplace_back();
  for (const auto &c : g_program ? std::vector<NamedConst>() : specConsts()) {
    Sym s;
    s.ty = Type::s32();
    s.isConst = true;
    s.cval = (uint64_t)(int64_t)c.value;
    cg.scopes.back()[c.name] = s;
  }
  // program mode: `const` declarators with pointers, dimensions or braces are
  // read-only data, i.e. ordinary globals
  std::vector<GlobalDecl *> globals;
  for (ConstDecl *c : tu->consts)
    if (g_program && (c->item.ptrs || !c->item.dims.empty() || c->item.list)) {
      globals.push_back(new GlobalDecl(c->t, {c->item}));
      c->item.name = nullptr;
    }
  for (ConstDecl *c : tu->consts) {
    if (!c->item.name) continue;
    cg.line = c->line;
    if (c->item.ptrs || !c->item.dims.empty() || c->item.list) declType(cg, c->t, c->item);   // reports them
    EV v = c->item.init ? c->item.init->gen(cg) : constOf(0, c->t);
    if (!v.isConst()) error(c->item.line, "initializer of constant '%s' is not a constant expression", c->item.name);
    Sym s;
    s.ty = c->t;
    s.isConst = true;
    s.cval = v.isConst() ? cvalOf(constOf(cvalOf(v), c->t)) : 0;
    cg.declare(c->item.name, s, c->item.line);
  }
  // program mode: global variables, laid out in the data section in order
  globals.insert(globals.end(), tu->globals.begin(), tu->globals.end());
  for (GlobalDecl *g : globals) {
    if (!g_program) {
      error(g->line, "global variables are only available with --program (millicode globals must be const)");
      continue;
    }
    for (auto &it : g->items) {
      cg.line = it.line;
      Type ty = declType(cg, g->t, it);
      std::vector<uint8_t> &data = cg.prog->data;
      size_t off = alignUp((int)data.size(), alignOf(ty));
      data.resize(off + sizeOf(ty), 0);
      Sym s;
      s.ty = ty;
      s.mem = true;
      s.addr = (int32_t)(PROG_DATA_BASE + off);
      cg.declare(it.name, s, it.line);
      if (it.init || it.list) initObject(cg, symLV(cg.lookup(it.name)), ty, 0, it.init, it.list, &data, it.line);
    }
  }
  // prototypes (program mode) stand in for functions defined nowhere
  for (FnDecl *fd : tu->fns)
    if (fd->proto) progOnly(fd->line, "function declarations without a body");
  for (FnDecl *fd : tu->fns) {
    if (fd->proto) continue;
    if (fd->name.compare(0, 2, "__") == 0) error(fd->line, "names starting with __ are reserved for intrinsics");
    if (cg.fns.count(fd->name)) error(fd->line, "function '%s' defined twice", fd->name.c_str());
    if (fd->entry && g_program) error(fd->line, "entry functions are millicode; a program starts at main");
    if (!g_program) {
      bool ptr = fd->ret.isPtr();
      for (auto &p : fd->params) ptr |= p.t.isPtr();
      if (ptr) progOnly(fd->line, "pointers");
    }
    if (fd->asmSpec && g_program) error(fd->line, "asm contracts are millicode only");
    if (fd->entry && (!fd->ret.isVoid || !fd->params.empty()))
      error(fd->line, "entry function '%s' must be declared `entry void %s(void)`", fd->name.c_str(), fd->name.c_str());
    cg.fns[fd->name] = fd;
    if (fd->isInline) continue;   // expanded where it is called; no code of its own
    for (auto &p : fd->params)
      if (p.ref) error(fd->line, "reference parameter '%s': only inline functions take references", p.name);
    if (fd->ret.words() > 2 && g_program)
      fd->sret = true;
    else if (fd->ret.words() > 2)
      error(fd->line, "'%s' returns %s (%d words); only inline functions return more than two words",
            fd->name.c_str(), fd->ret.str().c_str(), fd->ret.words());
    fd->fn = new Function(fd->name);
    fd->fn->isEntry = fd->entry;
    fd->fn->returnsValue = !fd->ret.isVoid && !fd->sret;
    fd->fn->retWords = fd->sret ? 0 : fd->ret.words();
    fd->fn->line = fd->line;
    if (fd->asmSpec) declareAsm(fd);
    cg.prog->funcs.push_back(fd->fn);
  }
  for (FnDecl *fd : tu->fns)
    if (fd->proto && !cg.fns.count(fd->name)) cg.fns[fd->name] = fd;
  if (g_program) {
    auto m = cg.fns.find("main");
    if (m == cg.fns.end() || m->second->proto || m->second->isInline)
      error(0, "a program needs a main function");
    else if (m->second->ret.isVoid || !m->second->ret.isInt() || m->second->ret.is64())
      error(m->second->line, "main must return int (its result is the program's result)");
    for (FnDecl *fd : tu->fns)
      if (fd->body) addrTakenS(fd->body, cg.addrTaken[fd]);
  }
  for (FnDecl *fd : tu->fns) {
    if (fd->isInline || fd->asmSpec || fd->proto) continue;
    cg.fd = fd;
    cg.rootFd = fd;
    cg.fn = fd->fn;
    cg.cur = cg.fn->newBlock("entry");
    cg.scopes.emplace_back();
    cg.floor = 1;
    cg.sretPtr = nullptr;
    if (fd->sret) {   // the hidden first parameter
      cg.sretPtr = cg.var("sret");
      cg.fn->paramVars.push_back(cg.sretPtr);
    }
    for (auto &p : fd->params) {
      Sym s = newVar(cg, p.t, p.name);
      symWords(s, cg.fn->paramVars);
      if (g_program && (cg.addrTaken[fd].count(p.name) || hasArray(p.t))) {   // needs an address: copy it to the frame
        Sym m = frameSym(cg, p.t);
        cg.line = fd->line;
        storeLV(cg, symLV(&m), symValue(&s));
        s = m;
      }
      cg.declare(p.name, s, fd->line);
    }
    LabelMap labels;
    cg.labels = &labels;
    fd->body->gen(cg);
    checkLabels(labels);
    cg.line = fd->line;
    if (!cg.cur->terminated()) {
      // falling off the end: fine for void helpers, an error otherwise
      // (reported later, and only if the end is reachable)
      Instr *i = new Instr(fd->ret.isVoid && !fd->entry ? Op::Ret : Op::Stop);
      i->falloff = !(fd->ret.isVoid && !fd->entry);
      cg.emit(i);
    }
    cg.scopes.pop_back();
  }
  return cg.prog;
}
