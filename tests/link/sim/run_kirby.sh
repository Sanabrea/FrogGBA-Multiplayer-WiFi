#!/bin/bash
# Builds the real FrogGBA link sources against the mocks and runs a host and a
# guest process playing Kirby & the Amazing Mirror's link protocol (MultiSio).
# Usage: ./run_kirby.sh <seconds_of_gameplay> [loss] [delay_us] [jitter_us] [portbase]
# Works on Linux (gcc) and on Windows from Git Bash with zig (pip install ziglang).
set -e
cd "$(dirname "$0")"
SRC="$(cd ../../../source/src && pwd)"
B=$(mktemp -d)
cp $SRC/link.c $SRC/link.h $SRC/link_rel.c $SRC/link_rel.h $SRC/link_log.c $SRC/link_log.h $SRC/serial.c $SRC/serial.h $SRC/serial_proto.c $SRC/serial_msio.c $SRC/rfu.c $B/
cp mock/*.h psp_mock.c kirby_sim.c $B/
FILES="$B/kirby_sim.c $B/psp_mock.c $B/link.c $B/link_rel.c $B/link_log.c $B/serial.c $B/serial_proto.c $B/serial_msio.c $B/rfu.c"
if command -v gcc >/dev/null 2>&1 && [ "$(uname -s)" = "Linux" ]; then
  gcc -O1 -g -w -I$B -fsanitize=address,undefined -o $B/kirby_sim $FILES
  EXE=$B/kirby_sim
else
  python -m ziglang cc -target x86_64-windows-gnu -O1 -g -w -I$B -o $B/kirby_sim.exe $FILES -lws2_32 -lwinmm
  EXE=$B/kirby_sim.exe
fi
set +e
export LINK_LOSS=${2:-0} LINK_DELAY_US=${3:-3000} LINK_JITTER_US=${4:-0} LINK_PORTBASE=${5:-47200} LINK_RATE=${LINK_RATE:-0} LINK_STALL_MS=${LINK_STALL_MS:-0} LINK_STALL_EVERY_MS=${LINK_STALL_EVERY_MS:-0}
mkdir -p $B/host $B/guest
LINK_LOGDIR=$B/host LINK_ROLE=host SIM_FPS=${SIM_FPS_HOST:-60} $EXE "$1" > $B/host.log 2>&1 &
HP=$!
sleep 0.5
LINK_LOGDIR=$B/guest LINK_ROLE=guest SIM_FPS=${SIM_FPS_GUEST:-60} $EXE "$1" > $B/guest.log 2>&1 &
GP=$!
wait $HP; HR=$?
wait $GP; GR=$?
cat $B/host.log $B/guest.log
HH=$(grep -h "HASH" $B/host.log | sed 's/.*HASH //'); GH=$(grep -h "HASH" $B/guest.log | sed 's/.*HASH //')
if [ -n "$HH" ] && [ "$HH" = "$GH" ]; then echo "STATE MATCH: $HH"; else echo "STATE MISMATCH: host [$HH] guest [$GH]"; HR=1; fi
mkdir -p logs_out && cp $B/host/link_log.txt logs_out/${OUTNAME:-kirby}_host.txt 2>/dev/null; cp $B/guest/link_log.txt logs_out/${OUTNAME:-kirby}_guest.txt 2>/dev/null
rm -rf $B
exit $(( HR | GR ))
