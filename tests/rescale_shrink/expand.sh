#!/bin/sh
# expand.sh <procs> <joining> "<launcher> -n" <program> "<steps>" <coordinator>:
# starts the coordinator, runs the steps on <procs> processes and starts
# <joining> more that join the job. With a 7th argument, "gone", process 0
# kills the coordinator before the first step; with "stopped" it
# stops it, so that nothing answers and the job must abort; with "gonejoin" the
# joining process is started first, and process 0 kills it before the rescale;
# with "refused" it is started first with the option of an 8th argument, by default
# -morehandlers, for which it is refused; it must end with status 1, and the job
# waits for its end. The program of that process is $REFUSED_PROG, if set.
# With "options" the job gets the argument -joboption, and those that join
# -ownoption instead; with "ownmap" each has its own +pemap; with "devices"
# only the job has +lci_ndevices 2; with "providerhint" only the job has the
# option -providerhint; with "affinity" only the job has
# +setcpuaffinity, and those that join the 8th argument. With "badtoken" only one process that wants
# to join runs, with a wrong token.
# With "stopjoin" one is started first and stopped by process 0 while it waits;
# it is killed once the coordinator has admitted it. The outputs are checked as
# with "dies".
# With "dies" a process ends early (-die in the steps): every launch must end by
# itself with a failure, the 8th argument must match the job's output, and the 9th
# that of each process that joined, which has its exit status at the end.
procs=$1 joining=$2 launcher=$3 prog=$4 steps=$5 coord=$6
CHARM_COORDINATOR_TOKEN=test-$$; export CHARM_COORDINATOR_TOKEN
dir=$(mktemp -d) || exit 1
verbose=
case "$7" in stopjoin|refused) verbose=--verbose ;; esac
$coord --port 0 $verbose 2> $dir/coord &
cpid=$!
stopped=
trap 'kill -9 $cpid $stopped; wait $cpid 2>/dev/null; cat $dir/coord; rm -rf "$dir"' EXIT
port=
while [ -z "$port" ]; do
  kill -0 $cpid 2>/dev/null || { echo "the coordinator has exited"; exit 1; }
  port=$(sed -n 's/.*listening on port \([0-9]*\),.*/\1/p' $dir/coord)
  [ -n "$port" ] || sleep 0.1
done
at="+coordinator 127.0.0.1:$port"
jobopt= ownopt=
[ "$7" = options ] && jobopt=-joboption ownopt=-ownoption
[ "$7" = providerhint ] && jobopt=-providerhint
[ "$7" = devices ] && jobopt="+lci_ndevices 2"
[ "$7" = affinity ] && jobopt=+setcpuaffinity ownopt=$8
[ "$7" = ownmap ] && jobopt="+pemap 0-1" ownopt="+pemap 2"
if [ "$7" = badtoken ]; then
  CHARM_COORDINATOR_TOKEN=wrong $prog $steps $at +newcomer +pe 1
  exit
fi
pids=
refused=
case "$7" in
gone) at="$at -killcoord=$cpid" ;;
stopped) at="$at -stopcoord=$cpid" ;;
gonejoin)
  $prog $steps -start=$procs $at +newcomer +pe 1 &
  at="$at -killjoin=$!"
  joining=0 ;;
stopjoin)
  $prog $steps -start=$procs $at +newcomer +pe 1 > $dir/join0 2>&1 &
  pids=$!
  stopped=$pids
  at="$at -stopjoin=$!"
  joining=0 ;;
refused)
  ${REFUSED_PROG:-$prog} $steps ${8:--morehandlers} $at +newcomer +pe 1 &
  refused=$!
  at="$at -waitexit=$!"
  joining=0 ;;
esac
$launcher $procs $prog $steps $jobopt -start=$procs $at +pe $procs > $dir/job 2>&1 &
job=$!
if [ "$7" = stopjoin ]; then
  while ! grep -q "COMMIT .*: done" $dir/coord; do
    kill -0 $job 2>/dev/null || { echo "no COMMIT"; cat $dir/job; exit 1; }
    sleep 0.1
  done
  kill -9 $stopped
  stopped=
fi
i=0
while [ $i -lt $joining ]; do
  if [ "$7" = dies ]; then
    $prog $steps -start=$procs $at +newcomer +pe 1 > $dir/join$i 2>&1 &
  else
    $prog $steps $ownopt -start=$procs $at +newcomer +pe 1 &
  fi
  pids="$pids $!"
  i=$((i + 1))
done
wait $job
status=$?
cat $dir/job
if [ "$7" = dies ] || [ "$7" = stopjoin ]; then
  rc=0
  [ $status -ne 0 ] || { echo "the job ended with status 0"; rc=1; }
  grep -Eq "$8" $dir/job || { echo "not in the job's output: $8"; rc=1; }
  i=0
  for p in $pids; do
    wait $p
    echo "status $?" >> $dir/join$i
    cat $dir/join$i
    ! grep -q "^status 0" $dir/join$i || { echo "join$i ended with status 0"; rc=1; }
    grep -Eq "$9" $dir/join$i || { echo "not in join$i: $9"; rc=1; }
    i=$((i + 1))
  done
  exit $rc
fi
grep -q "rescale_shrink: PASS" $dir/job || { echo "no PASS line"; status=1; }
for p in $pids; do
  [ $status -eq 0 ] || kill $p 2>/dev/null
  wait $p || { echo "a process that joined failed"; [ $status -ne 0 ] || status=1; }
done
if [ -n "$refused" ]; then
  wait $refused
  rc=$?
  [ $rc -eq 1 ] || { echo "the refused process ended with status $rc"; status=1; }
fi
# no process may be taken for one that failed
! grep -q "the job has aborted" $dir/coord || { echo "a false abort"; status=1; }
echo "expand.sh: exit $status"
exit $status
