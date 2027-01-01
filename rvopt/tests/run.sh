# run.sh: the test programs at four gcc levels and every gear
set -e
H=$(cd "$(dirname "$0")" && pwd); command -v ${RVGCC:-riscv64-unknown-elf-gcc} > /dev/null || { echo "rvopt: no RISC-V gcc (set RVGCC)"; exit 1; }
O=$(mktemp -d)
bash $H/build.sh $O "O1 Os O2 O3" $H/t_*.c
ls $O/*.elf | xargs -P ${JOBS:-8} -n 1 bash $H/check.sh | sort > $O/out
! grep BAD $O/out || exit 1
test $(grep -c "^ok" $O/out) = $((4 * $(ls $O/*.elf | wc -l)))
bash $H/build.sh $O/no "O1 Os O2 O3" $H/refuse_*.c
for e in $O/no/*.elf; do		# these must be refused, saying why, with no image left
  for g in 0 1 2 3; do
    if (cd $O/no; $H/../../build/rvopt/rvopt -f $e -o $O/no/image -g $g > /dev/null 2> $O/no/err) || [ -e $O/no/image ] || ! grep -q "can't follow how" $O/no/err; then
      echo "BAD $(basename $e) gear $g: not refused as it should be: $(tail -1 $O/no/err)"; exit 1
    fi
  done
done
echo "rvopt: $(grep -c "^ok" $O/out) translations right, $(ls $O/no/*.elf | wc -l) programs refused as they should be"
rm -r $O
