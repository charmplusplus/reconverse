#!/bin/sh
# Arguments: COORDINATOR TEST_CLIENT [coordinator options...]
# Starts the coordinator on an OS-chosen port for 4 initial members, reads
# the port from its output, runs the test client against it, then kills the
# coordinator (it serves until killed). --push-reconfig, if given, goes to
# both.
coord=$1; client=$2; shift 2
push=""
for a in "$@"; do [ "$a" = "--push-reconfig" ] && push="--push-reconfig"; done
out=$(mktemp -t coordinator.XXXXXX)
"$coord" --port 0 --initial-size 4 "$@" > "$out" 2>&1 &
cpid=$!
port=""
i=0
while [ $i -lt 100 ]; do
  port=$(sed -n 's/.*listening on port \([0-9][0-9]*\).*/\1/p' "$out" | head -1)
  [ -n "$port" ] && break
  if ! kill -0 $cpid 2>/dev/null; then echo "coordinator exited before listening:"; cat "$out"; exit 1; fi
  sleep 0.1; i=$((i+1))
done
if [ -z "$port" ]; then echo "coordinator never printed its port:"; cat "$out"; kill -9 $cpid 2>/dev/null; exit 1; fi
"$client" 127.0.0.1 "$port" $push
rc=$?
kill -0 $cpid 2>/dev/null || { echo "coordinator exited during the test"; rc=1; }
kill -9 $cpid 2>/dev/null
wait $cpid 2>/dev/null
echo "--- coordinator output ---"; cat "$out"; rm -f "$out"
exit $rc
