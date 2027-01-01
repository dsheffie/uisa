# q800sim beside this checkout: its FPU is the FPU tests' reference
Q800SIM ?= ../q800sim
# Regenerate everything from spec/uisa.yaml and run the checks.
# Verilator's generated makefiles cannot live under a path containing spaces.
VMDIR ?= /tmp/uisa_obj_tb_$(USER)
# ucc flags for millicode written in C: -O0 greedy register allocation for
# everyday builds, -O2 the z3 search for deploy builds (`make release`)
UCCFLAGS ?= -O0
export UCCFLAGS
GEN := build/uisa_pkg.sv build/uisa_csr.vh build/uisa.h build/uisa_sem.inc doc/uisa.md build/vectors.hex

all: test

$(GEN): spec/uisa.yaml doc/intro.md tools/gen.py tools/uisa.py
	python3 tools/gen.py

gen: $(GEN)

# the guest-op semantics (spec guest_ops `sem`) as SystemVerilog, for an RTL
# implementation (superdupersparc's `make uisa-gen` copies it)
build/uisa_gop.sv: spec/uisa.yaml tools/gen_sv.py tools/gen_smt.py tools/uisa.py
	python3 tools/gen_sv.py

gen-sv: build/uisa_gop.sv

.PHONY: gen-sv

# PLA flow coverage against a recorded NeXTSTEP histogram
doc/flows.md: spec/flows.yaml spec/uisa.yaml tools/flows.py tools/m68kdec.py data/ns22_boot_desktop.hist
	python3 tools/flows.py report data/ns22_boot_desktop.hist --top 45 -o $@

flows: doc/flows.md

# the PDF reference manual (needs pdflatex with tikz, listings, enumitem,
# fancyhdr, titlesec, changepage, longtable and hyperref); not part of `test`
# (built every time: its footer has the git commit and the date)
pdf:
	python3 tools/gen_pdf.py

# the millicode C compiler (compiler/, CMake; needs flex and bison; the first
# build downloads and builds z3)
compiler:
	cmake -S compiler -B build/compiler -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
	cmake --build build/compiler --target ucc -j8 >/dev/null

# the RV32-to-uisa translator (rvopt/, CMake; fetches rv64analyzer), and its
# tests, which need a RISC-V gcc (RVGCC=).  `test` only checks its tables.
rvopt: $(GEN)
	cmake -S rvopt -B build/rvopt >/dev/null
	cmake --build build/rvopt -j8 >/dev/null

rvopt-test: rvopt
	bash rvopt/tests/run.sh

test: $(GEN) compiler
	python3 tests/selftest.py
	python3 tests/test_m68kdec.py
	python3 tools/flows.py check
	c++ -std=c++17 -O1 -Wall -Wextra -Ibuild -o build/test_cxx tests/test_cxx.cc
	./build/test_cxx
	python3 rvopt/gen_isa.py build/rvopt_isa.inc
	c++ -std=c++17 -O1 -Wall -Wextra -Ibuild -Irvopt -o build/test_rvopt_isa rvopt/tests/test_isa.cc
	./build/test_rvopt_isa
	python3 compiler/tests/test_ucc.py
	python3 compiler/prog/test_prog.py 100
	python3 tools/gen_model.py >/dev/null
	python3 tools/gen_millicode.py >/dev/null
	python3 tools/check_millicode.py -q
	python3 tests/test_check_millicode.py
	c++ -std=c++17 -O1 -Ibuild -Imodel -o build/test_shadow tests/test_shadow.cc model/uisa_shadow.cc model/uisa_machine.cc
	./build/test_shadow
	c++ -std=c++17 -O1 -Ibuild -Imodel -o build/test_engine tests/test_engine.cc model/uisa_engine.cc model/uisa_machine.cc
	./build/test_engine
	c++ -std=c++17 -O2 -w -Ibuild -Imodel -I$(Q800SIM) -o build/test_fpd tests/fpd/test_fpd.cc model/uisa_engine.cc model/uisa_machine.cc \
		$(addprefix $(Q800SIM)/,cpu.cc ops.cc fpu.cc disasm.cc) -lcapstone
	./build/test_fpd 300000
	verilator --binary -Wall -Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM --top-module tb_decode \
		--Mdir $(VMDIR) build/uisa_pkg.sv tests/tb_decode.sv -o tb_decode >/dev/null
	$(VMDIR)/tb_decode

# deploy build: millicode compiled with the optimal (z3) register allocation
release:
	$(MAKE) UCCFLAGS=-O2 test

clean:
	rm -rf build $(VMDIR)

.PHONY: all gen flows pdf compiler rvopt rvopt-test test release clean
