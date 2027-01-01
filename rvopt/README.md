# rvopt: RV32 and 68k programs to optimized uisa

`rvopt` turns a linked RV32 or 68k program into a native uisa one.  It knows the whole
program and has run it, so it can do what a compiler with a profile does:
allocate registers across calls, inline, and spend its effort where the time goes.

    make rvopt                                       # needs capstone, libunwind, boost; fetches rv64analyzer
    build/rvopt/rvopt -f prog.elf -t train.elf -o prog.s
    python3 rvopt/asm.py prog.s prog.hex             # an image, and a listing in prog.hex.lst
    build/rvopt/uiss prog.hex DATA_LO DATA_HI        # runs it on the spec's semantics

`-t` is the same program with the data to profile on; without it, the profile
comes from the program's own run.

## What it accepts

- big-endian RV32IM, with Zba, Zbb, Zicond and T-Head's `th.ext`/`th.extu`
- linked with `-q`: relocations are how it tells code pointers from numbers
- compiled with `-fno-jump-tables`, and with function symbols
- bare metal: no CSRs, devices or interrupts.  The program runs in the first
  16 MB, with its stack where its entry code puts it, and ends with `ebreak`, its result in `a2`
- it has to run to that `ebreak`: the profile and the checks come from running it

A big-endian 68k ELF (`-m68040`, linked with `-q`, integer code only, ending with `bkpt`) goes
through `lift68k.cc` instead, and then the same passes. What differs:

- condition codes are made only where something reads them
- gcc's word and byte operations keep a register's upper bits; the "bits" pass works out, across
  calls, which bits anything reads, and drops the merges and extensions that make the others
- arguments come on the stack; the "args" pass passes them in registers to functions whose callers
  are all known. The words stay where they were, and the callee may spill in them
- a block reached with the stack at different depths (gcc pops arguments late) is lifted once for each
- a misaligned access seen in the run is split to the alignment it had
- not lifted: X-flag rotates, `movep`, 64-bit dividends, memory `addx`/`subx`, `dbcc` in rare forms,
  variable bit fields, floating point. Code that reaches one stops there; code that never runs may hold them

Stack frames over 8 KB are refused.

`tests/start.S`, `tests/link.ld` and `tests/build.sh` make such a program.
Anything it can't follow, it refuses with a message. That includes `longjmp`.

The stack is laid out exactly as gcc laid it out: every frame keeps its size, every variable
its place, and every function is entered with the `sp` it had in the RV32 program, also when
its callers were inlined into each other. A slot no pointer can reach may live in a register
instead. Spills use words of gcc's frame that hold nothing any more, and past that, words at
address 0, which the program doesn't have (a recursive function that runs out is translated again
with nothing inlined into it, and refused if that isn't enough).
`uiss` checks the `sp` of every call.

## Gears

Each function gets a gear from its share of the profile; `-g` caps it.

| gear | for | adds |
|---|---|---|
| 0 | code that never ran | stack slots to registers, covering, register allocation |
| 1 | the last 0.1% of the work | redundant loads, unread bits, 68k arguments in registers |
| 2 | the next 0.9% | loop invariants, scheduling, post-increments |
| 3 | 99% of the work | inlining, jump threading, unrolling, if-conversion, GF(2) cones (CRCs) as tables |

Folding, value numbering and known-bits simplification run at every gear.
`--off PASS...` leaves passes out, `-v` counts uops after each.

## Instruction selection

By default the instructions' own expressions cover the program's, largest first, and a later
pass folds pointer steps into loads and stores. Two other ways are there to compare with it:

- `--select single` breaks combined operations up, so each simple one becomes one instruction
- a sketch: `--cones FILE` writes the expressions selected, with the bits each input can have
  set. `sketch.py FILE -o TABLE` asks Z3 to fill in a shorter sequence whose operations,
  operands and constants are all holes, or to prove there is none, and `--sketch TABLE` uses
  the answers. It sees up to seven operations of one block, and no loads or stores

      build/rvopt/rvopt -f prog.elf -t train.elf -o prog.s --cones cones
      python3 rvopt/sketch.py cones -o table       # minutes; needs z3's Python module
      build/rvopt/rvopt -f prog.elf -t train.elf -o prog.s --sketch table

The idea is Solar-Lezama's sketching (ASPLOS 2006): solve on a few inputs, prove for all,
add the counterexample, repeat.

Post-increment loads (`ld.N.post`) are new in the spec. A core without them needs
`--off postinc`, which leaves out the stores' form as well.

## How it works

| file | |
|---|---|
| `elf.cc`, `lift.cc` | the ELF; rv64analyzer's SSA form to the IR |
| `lift68k.cc` | 68k code to the IR |
| `ir.cc`, `ir.hh`, `interp.cc` | the IR, and an interpreter for it |
| `opt.cc`, `gf2.cc` | the passes |
| `mach.cc` | covering, constants, scheduling, post-increments, allocation, layout |
| `sketch.py` | shorter sequences for the expressions selected, or proofs there are none |
| `gen_isa.py` | what it knows about uisa, from `spec/uisa.yaml` |

The IR can be run, and is: after every pass the program runs again, and its
result and final data must match the original's.  The passes work on what the
program does, not only on what the profile saw; the runs are a check on them.

An IR operation means what its uisa instruction's `sem` says: `gen_isa.py`
copies the expression into `eval()`.  It also takes the expressions apart: `r =
a + (b << 1);` becomes the pattern by which `sh1add` covers an add and a shift,
and with `a` as `x0` it is a shift.  A new instruction whose `sem` is made of
simple operations needs one line in `gen_isa.py` and one in `ir.hh`.

The decoder, control flow graph and SSA construction are
[rv64analyzer](https://github.com/dsheffie/rv64analyzer)'s (BSD-3-Clause), fetched
at a fixed commit; `rv64analyzer.patch` adds calls with the ABI's register
effects, and the T-Head instructions.

`ucc`'s emitter makes the constants and the parallel copies.  The back ends are
otherwise separate: `ucc` allocates one function at a time from its own
three-address code, `rvopt` the whole program from SSA, with what each callee
changes known to its callers.

## Tests

- `make test` checks the generated patterns against the instructions' semantics
- `make rvopt-test RVGCC=...`: small programs at four gcc levels and every gear,
  each translation run by `uiss` and compared with the original
- `rvopt/tests/fuzz.sh KERNEL FIRST LAST`: the same for csmith programs, in a KVM guest
