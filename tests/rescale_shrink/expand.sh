#!/bin/sh
# expand.sh <procs> <joining> "<launcher> -n" <program> "<steps>" <coordinator>:
# starts the coordinator, runs the steps on <procs> processes and starts
# <joining> more that join the job. With a 7th argument, "gone", process 0
# kills the coordinator before the first step; with "stopped" it
# stops it, so that nothing answers and the job must abort; with "gonejoin" the
# joining process is started first, and process 0 kills it before the rescale;
# with "refused" it is started first with the option of an 8th argument, by default
# -morehandlers, for which it is refused, and the job waits for its end.
procs=$1 joining=$2 launcher=$3 prog=$4 steps=$5 coord=$6
CHARM_COORDINATOR_TOKEN=test-$$; export CHARM_COORDINATOR_TOKEN
dir=$(mktemp -d) || exit 1
$coord --port 0 --initial-size $procs 2> $dir/coord &
cpid=$!
trap 'kill -9 $cpid; wait $cpid 2>/dev/null; cat $dir/coord; rm -rf "$dir"' EXIT
port=
while [ -z "$port" ]; do
  kill -0 $cpid 2>/dev/null || { echo "the coordinator has exited"; exit 1; }
  port=$(sed -n 's/.*listening on port \([0-9]*\),.*/\1/p' $dir/coord)
  [ -n "$port" ] || sleep 0.1
done
at="+coordinator 127.0.0.1:$port"
case "$7" in
gone) at="$at -killcoord=$cpid" ;;
stopped) at="$at -stopcoord=$cpid" ;;
gonejoin)
  $prog $steps -start=$procs $at +newcomer +pe 1 &
  at="$at -killjoin=$!"
  joining=0 ;;
refused)
  $prog $steps ${8:--morehandlers} $at +newcomer +pe 1 &
  at="$at -waitexit=$!"
  joining=0 ;;
esac
$launcher $procs $prog $steps -start=$procs $at +pe $procs > $dir/job 2>&1 &
job=$!
pids=
i=0
while [ $i -lt $joining ]; do
  $prog $steps -start=$procs $at +newcomer +pe 1 & pids="$pids $!"
  i=$((i + 1))
done
wait $job
status=$?
cat $dir/job
grep -q "rescale_shrink: PASS" $dir/job || { echo "no PASS line"; status=1; }
for p in $pids; do
  [ $status -eq 0 ] || kill $p 2>/dev/null
  wait $p || { echo "a process that joined failed"; [ $status -ne 0 ] || status=1; }
done
exit $status
