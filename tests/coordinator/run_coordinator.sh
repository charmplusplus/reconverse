#!/bin/sh
# Arguments: COORDINATOR TEST_CLIENT
# Runs the test client five times, each time against a coordinator of its own
# on an OS-chosen port: the protocol run (4 initial members, --io-timeout 1),
# the descriptor run (1 member, open-file limit 32), the descriptor run
# with --io-timeout 0.0005, the run where the job ends (2 members), and
# the run where the only member gives up during a commit. Each coordinator is
# killed afterwards (it serves until killed), and its output must show every
# refusal the client expects, for the reason expected.
coord=$1; client=$2
CHARM_COORDINATOR_TOKEN=test-token-$$; export CHARM_COORDINATOR_TOKEN
rc=0

# run NAME FDLIMIT CLIENT_MODE COORDINATOR_ARGS...; output in $out
run() {
  name=$1; fdlimit=$2; mode=$3; shift 3
  out=$(mktemp -t coordinator.XXXXXX)
  ( [ -n "$fdlimit" ] && ulimit -n "$fdlimit"; exec "$coord" --port 0 "$@" ) > "$out" 2>&1 &
  cpid=$!
  port=""
  i=0
  while [ $i -lt 100 ]; do
    port=$(sed -n 's/.*listening on port \([0-9][0-9]*\).*/\1/p' "$out" | head -1)
    [ -n "$port" ] && break
    if ! kill -0 $cpid 2>/dev/null; then echo "$name: coordinator exited before listening:"; cat "$out"; rc=1; return; fi
    sleep 0.1; i=$((i+1))
  done
  if [ -z "$port" ]; then echo "$name: coordinator never printed its port:"; cat "$out"; kill -9 $cpid 2>/dev/null; rc=1; return; fi
  [ "$mode" = givenup ] && mode="givenup $cpid"
  "$client" 127.0.0.1 "$port" $mode || rc=1
  kill -0 $cpid 2>/dev/null || { echo "$name: coordinator exited during the test"; rc=1; }
  kill -9 $cpid 2>/dev/null
  wait $cpid 2>/dev/null
  echo "--- $name: coordinator output ---"; cat "$out"
}

expect() {
  grep -qF "$1" "$out" || { echo "$name: not seen: $1"; rc=1; }
}

run protocol "" "" --initial-size 4 --io-timeout 1
for why in "REGISTER_INITIAL with a wrong token" \
           "REGISTER_NEWCOMER with a wrong token" \
           "frame not complete within --io-timeout" \
           "REGISTER_INITIAL after the job started" \
           "COMMIT kills its own initiator" \
           "COMMIT from a process that is not a member" \
           "unknown message type" \
           "QUERY_WAITING with a wrong token" \
           "malformed REGISTER_NEWCOMER" \
           "REGISTER_INITIAL address longer than kMaxAddressBytes" \
           "REGISTER_NEWCOMER address longer than kMaxAddressBytes" \
           "COMMIT for another epoch" \
           "COMMIT keeps a member whose connection closed (nodeId 1)"; do
  expect "$why"
done
rm -f "$out"

run descriptors 32 fds --initial-size 1
n=$(grep -c "out of file descriptors" "$out")
[ "$n" -eq 1 ] || { echo "descriptors: out-of-fds line printed $n times, not once"; rc=1; }
rm -f "$out"

# The descriptor run again with --io-timeout 0.0005: frames sent whole are
# accepted.
run short-timeout 32 fds --initial-size 1 --io-timeout 0.0005
if grep -qF "frame not complete within --io-timeout" "$out"; then
  echo "short-timeout: a frame was refused with --io-timeout 0.0005"; rc=1
fi
rm -f "$out"

run ended "" ended --initial-size 2
expect "QUERY_WAITING after the job ended"
expect "REGISTER_NEWCOMER after the job ended"
rm -f "$out"

run givenup "" givenup --initial-size 1
expect "COMMIT from a member that has gone"
rm -f "$out"

# must_not_start DESC COMMAND...: fails the test unless COMMAND exits within
# 5 seconds with a nonzero status.
must_not_start() {
  desc=$1; shift
  "$@" > /dev/null 2>&1 &
  cpid=$!
  i=0
  while kill -0 $cpid 2>/dev/null && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
  if kill -0 $cpid 2>/dev/null; then
    echo "coordinator started $desc"; kill -9 $cpid; rc=1
  fi
  wait $cpid && { echo "coordinator exited 0 $desc"; rc=1; }
}
for t in nan inf -inf 0 -1 86401; do
  must_not_start "with --io-timeout $t" "$coord" --port 0 --initial-size 1 --io-timeout $t
done
must_not_start "without a token" env -u CHARM_COORDINATOR_TOKEN "$coord" \
  --port 0 --initial-size 1
exit $rc
