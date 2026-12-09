#!/bin/bash
# Test: large opening batches must not deadlock Open_To_All.
#
# Reproducer for the deadlock fixed in this PR. It opens
# 267 x 1024 = 273,408 secret-shared values in a single batch
# (vstartopen/vstopopen), which exceeds the transport buffer capacity
# of a single blocking message and deadlocked all parties before the
# fix (observed: players abort with "terminate called recursively"
# after a peer is killed by an external timeout).
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

mkdir -p Programs/pb_bigopen
python3 - <<'EOF'
N, SZ = 267, 1024   # values in one opening batch
lines = ["# pb_bigopen-0--0"]
for i in range(N):
    lines.append("vldsi %d, s%d, 1 # %d" % (SZ, i * SZ, len(lines) - 1))
regs  = ", ".join("s%d" % (i * SZ) for i in range(N))
cregs = ", ".join("c%d" % (i * SZ) for i in range(N))
lines.append("vstartopen %d, %d, %s # %d" % (SZ, N, regs, len(lines) - 1))
lines.append("vstopopen %d, %d, %s # %d" % (SZ, N, cregs, len(lines) - 1))
lines.append("print_reg c0 # %d" % (len(lines) - 1))
lines.append("print_char 10 # %d" % (len(lines) - 1))
open("Programs/pb_bigopen/pb_bigopen.asm", "w").write("\n".join(lines) + "\n")
EOF

./scasm Programs/pb_bigopen -- --hide-warnings

for i in 0 1 2; do
  ./Player.x "$i" Programs/pb_bigopen &
done
wait
