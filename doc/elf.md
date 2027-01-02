# uisa ELF files

Native uisa programs are 32-bit big-endian ELF (`ELFCLASS32`, `ELFDATA2MSB`).

`e_machine` is **0x7569** ("ui").  The number is our own, not a registered one.

## Relocations

S is the symbol, A the addend, P the place.  Branch offsets count words from the
instruction itself.

| Number | Name | Value | Field |
|---|---|---|---|
| 0 | `R_UISA_NONE` | | |
| 1 | `R_UISA_32` | S + A | word |
| 2 | `R_UISA_16` | S + A | half |
| 3 | `R_UISA_8` | S + A | byte |
| 4 | `R_UISA_PC32` | S + A - P | word |
| 5 | `R_UISA_HI20` | (S + A + 0x800) >> 12 | `lui` |
| 6 | `R_UISA_LO_I` | the low 12 bits of S + A, signed | `addi`'s 14-bit immediate |
| 7 | `R_UISA_LO_M` | the low 12 bits of S + A, signed | a load's or store's 12-bit offset |
| 8 | `R_UISA_BR11` | (S + A - P) >> 2 | compare and branch |
| 9 | `R_UISA_J20` | (S + A - P) >> 2 | `jal` |
| 10 | `R_UISA_L26` | (S + A - P) >> 2 | `call` |
| 11 | `R_UISA_C22` | (S + A - P) >> 2 | flag branches |
