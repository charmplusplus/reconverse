#!/bin/sh
# expand.sh <procs> <joining> "<launcher> -n" <program> "<steps>": runs the
# steps on <procs> processes and starts <joining> more that join the job.
procs=$1 joining=$2 launcher=$3 prog=$4 steps=$5
dir=$(mktemp -d) || exit 1
trap 'rm -rf "$dir"' EXIT
$launcher $procs $prog $steps -start=$procs +rescale_contact $dir/contact +pe $procs &
job=$!
pids=
i=0
while [ $i -lt $joining ]; do
  $prog $steps -start=$procs +rescale_join $dir/contact +pe 1 & pids="$pids $!"
  i=$((i + 1))
done
wait $job
status=$?
for p in $pids; do
  [ $status -eq 0 ] || kill $p 2>/dev/null
  wait $p || { echo "a process that joined failed"; [ $status -ne 0 ] || status=1; }
done
exit $status
