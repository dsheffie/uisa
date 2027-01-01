#!/bin/sh
# guest.sh OUT KERNEL [INITRD CMDLINE]: a throwaway KVM guest under libvirt (its group may use
# KVM), with this machine's CPU, limits on memory and time, and nothing attached but a serial
# port, which goes to standard output and to OUT.  Returns when the guest powers off.
set -e
out=$1
name=rvopt-$$
g=$(mktemp -d)
trap 'virsh -q -c qemu:///system destroy $name > /dev/null 2>&1 || true; rm -rf "$g"' EXIT INT TERM
chmod 755 $g
cp $2 $g/kernel
[ -z "$3" ] || cp $3 $g/initrd
chmod 644 $g/*
python3 - $g/port > $g/log <<'PY' &
import socket, sys
s = socket.socket()
s.bind(('127.0.0.1', 0))
s.listen(1)
open(sys.argv[1], 'w').write(str(s.getsockname()[1]))
s.settimeout(60)
c = s.accept()[0]
while True:
    b = c.recv(65536)
    if not b:
        break
    sys.stdout.buffer.write(b)
    sys.stdout.buffer.flush()
PY
reader=$!
while [ ! -s $g/port ]; do sleep 0.05; done
cat > $g/vm.xml <<EOF
<domain type='kvm'>
  <name>$name</name>
  <memory unit='GiB'>${MEM:-4}</memory>
  <memtune><hard_limit unit='GiB'>$((${MEM:-4} + 1))</hard_limit></memtune>
  <vcpu>${CPUS:-8}</vcpu>
  <cputune><shares>100</shares></cputune>
  <os><type arch='x86_64' machine='pc'>hvm</type><kernel>$g/kernel</kernel>
    $([ -z "$3" ] || echo "<initrd>$g/initrd</initrd><cmdline>$4</cmdline>")</os>
  <features><acpi/></features>
  <cpu mode='host-passthrough'/>
  <on_reboot>destroy</on_reboot><on_crash>destroy</on_crash>
  <devices>
    <serial type='tcp'><source mode='connect' host='127.0.0.1' service='$(cat $g/port)'/><protocol type='raw'/><target port='0'/></serial>
    <controller type='usb' model='none'/><memballoon model='none'/>
  </devices>
</domain>
EOF
virsh -q -c qemu:///system create $g/vm.xml > $g/virsh 2>&1 || { cat $g/virsh; kill $reader; exit 1; }
timeout ${LIMIT:-900} tail -s 0.1 --pid=$reader -n +1 -f $g/log | tr -d '\r' | tee $out
