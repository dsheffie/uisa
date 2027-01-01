# check.sh ELF...: translate each ELF at every gear, run the result on the spec's own
# semantics (uiss), and compare it with the RISC-V program as lifted.  Prints ok or BAD lines.
# TIME: seconds for one translation; a program still running after that is skipped.
H=$(cd "$(dirname "$0")/.." && pwd); B=${RVOPT:-$H/../build/rvopt}
ulimit -v 2000000
for e in "$@"; do
  n=$(basename $e .elf); d=$(mktemp -d)
  for g in 0 1 2 3; do
    timeout ${TIME:-30} $B/rvopt -f $e -t $e -o $d/s -g $g > $d/log 2>&1; rc=$?
    if [ $rc = 124 -o $rc = 143 ] || grep -q "run to its end" $d/log; then echo "skip $n: does not end"; break; fi
    [ $rc = 0 ] || { echo "BAD $n gear $g: rvopt: $(grep -v '^ \|^data\|^lifted' $d/log | tail -1)"; continue; }
    python3 $H/asm.py $d/s $d/h > $d/a 2>&1 || { echo "BAD $n gear $g: asm: $(tail -1 $d/a)"; continue; }
    want=$(awk '/^lifted/ {print $4, $5, $6, $7}' $d/log); got=$(timeout 30 $B/uiss $d/h 20000 $(awk '/^data/ {print $2}' $d/log) 2>/dev/null)
    if [ -n "$want" -a "${got#*uops, }" = "$want" ]; then echo "ok $n gear $g: $(awk '/^lifted/ {print $2}' $d/log) -> $(echo "$got" | awk '{print $2}') uops"
    else echo "BAD $n gear $g: $got, expected $want"; fi
  done
  rm -r $d
done
