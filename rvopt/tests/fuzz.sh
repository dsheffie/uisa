# fuzz.sh KERNEL FIRST LAST: csmith programs with those seeds at four gcc levels and every gear.
# The host only generates and compiles them; they are translated and run in a KVM guest
# (guest.sh: 4 GB, 8 CPUs, a RAM disk, no host file, disk or network).  KERNEL: an x86-64
# vmlinuz.  Needs csmith, libvirt and busybox.  OUT (fuzz.out): the ok, skip and BAD lines.
set -e
H=$(cd "$(dirname "$0")" && pwd); U=$(cd $H/../.. && pwd); K=$(realpath $1); OUT=$(realpath ${OUT:-fuzz.out})
d=$(mktemp -d ${FUZZTMP:-/tmp}/rvopt.XXXXXX); trap 'rm -r $d' EXIT; r=$d/r
mkdir -p $d/c $d/e $r/bin $r/usr/bin $r/usr/lib $r/u/tools $r/u/rvopt/tests $r/u/build $r/e $r/tmp $r/proc $r/dev
cd $d						# csmith leaves a file where it runs
for s in $(seq $2 $3); do csmith --no-longlong --no-volatiles --no-packed-struct --max-funcs 6 -s $s > $d/c/s$s.c; done
CSMITH=${CSMITH:-/usr/include/csmith} bash $H/build.sh $d/e "O1 Os O2 O3" $d/c/*.c
mv $d/e/*.elf $r/e; rm -r $d/c $d/e
B=$U/build/rvopt; P=$(realpath $(command -v python3)); V=$(python3 -c 'import sys; print("python%d.%d" % sys.version_info[:2])')
cp /usr/bin/busybox $(command -v bash) $r/bin; cp $P $r/usr/bin/python3; cp -r $U/spec $r/u; cp $U/tools/*.py $r/u/tools; cp $H/../asm.py $r/u/rvopt; cp $H/check.sh $r/u/rvopt/tests
mkdir $r/u/build/rvopt; cp $B/rvopt $B/uiss $r/u/build/rvopt
for f in $(command -v bash) $P $B/rvopt $B/uiss; do ldd $f; done | grep -o '/[^ ]*\.so[^ ]*' | sort -u | while read l; do mkdir -p $r$(dirname $l); cp -Lu $l $r$l; done
tar cf - -C /usr/lib --exclude=test --exclude=__pycache__ --exclude='config-*' --exclude=idlelib --exclude=ensurepip --exclude=tkinter $V | tar xf - -C $r/usr/lib
mkdir -p $r/usr/lib/$V/yaml; cp $(dirname $(python3 -c 'import yaml; print(yaml.__file__)'))/*.py $r/usr/lib/$V/yaml
cat > $r/init <<'I'
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin:/usr/bin PYTHONDONTWRITEBYTECODE=1 TIME=6
mount -t proc proc /proc; mount -t devtmpfs dev /dev; mount -t tmpfs tmp /tmp
ls /e/*.elf | xargs -P 8 -n 1 bash /u/rvopt/tests/check.sh
echo finished; poweroff -f
I
chmod +x $r/init; (cd $r && find . | cpio -o -H newc --quiet | gzip -1) > $d/initrd
bash $H/guest.sh $OUT $K $d/initrd "console=ttyS0 quiet panic=-1 rdinit=/init" > /dev/null
grep -q "^finished" $OUT || { echo "the guest did not finish"; exit 1; }
echo "rvopt fuzz $2-$3: $(grep -c "^ok" $OUT || true) right, $(grep -c "^skip" $OUT || true) that do not end, $(grep -c "^BAD" $OUT || true) wrong or refused"
! grep "^BAD" $OUT
