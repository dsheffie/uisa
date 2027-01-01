# build.sh OUTDIR LEVELS FILE.c...: test programs as big-endian RV32 ELFs that keep their
# relocations, one per gcc optimization level.  RVGCC: a riscv64-unknown-elf-gcc.
# CSMITH: csmith's headers, for its programs.
set -e
H=$(cd "$(dirname "$0")" && pwd); O=$1; L=$2; shift 2
export H O L G=${RVGCC:-riscv64-unknown-elf-gcc} C="-march=rv32im_zba_zbb_zicond_xtheadbb -mabi=ilp32 -mbig-endian -msmall-data-limit=0 -std=gnu99 -ffreestanding -fno-stack-protector -fno-asynchronous-unwind-tables -fno-common -fno-jump-tables -fno-reorder-blocks-and-partition"
mkdir -p $O
$G -O2 $C -fno-builtin -fno-tree-loop-distribute-patterns -c $H/rt.c -o $O/rt.o
$G $C -c $H/start.S -o $O/start.o
one() {
  n=$(basename $1 .c)
  for l in $L; do
    $G -$l $C -w -DCSMITH_MINIMAL ${CSMITH:+-I$H/csmith -I$CSMITH} -c $1 -o $O/$n.$l.o
    $G $C -nostdlib -Wl,-q -Wl,--no-warn-rwx-segments -Wl,-T,$H/link.ld $O/start.o $O/$n.$l.o $O/rt.o -o $O/$n.$l.elf
    rm $O/$n.$l.o
  done
}
export -f one
printf '%s\n' "$@" | xargs -P ${JOBS:-8} -I{} bash -ec 'one {}'
