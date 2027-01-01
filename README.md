# uisa
The micro-op instruction set and millicode of an out-of-order 68040-compatible core:
the specification (`spec/`), a functional model (`model/`), the millicode
(`millicode/`) and the C compiler that builds it (`compiler/`).  `rvopt/` turns
RV32 and 68k programs into native uisa ones, and is built separately (`make rvopt`).
`make` generates everything and runs the tests; start with `doc/intro.md`.

## Acknowledgments
Thank you to the people whose work this learned from:

- **Previous** (Andreas Grabher and contributors), and the emulators its 68040 comes
  from: **WinUAE** and UAE (Toni Wilen, Herman ten Brugge, Peter Keunecke), **Hatari**,
  and **ARAnyM** (Milan Jurik).  Previous was the reference the millicode was first
  checked against, instruction by instruction, and showed us which instructions
  NeXTSTEP really uses.
- John R. Hauser for **Berkeley SoftFloat**, which the FPU millicode was first tested against.
- Leonardo de Moura, Nikolaj Bjørner and the **Z3** developers: the compiler's
  register allocator is built on it.
