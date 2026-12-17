#!/bin/sh
# Runs "$@" (a launcher command line of exit_inflight_rma with
# +lci_send_stats), streaming its output, and judges the line each process
# prints at exit. Fails if the run failed, if not both processes printed it,
# or if a local completion ran after a process's drain; passes if some
# process had local completions during its drain (something was in flight
# when exit began); otherwise the run checked nothing, and it exits 77
# (skipped).
out=$(mktemp "${TMPDIR:-/tmp}/exit_rma.XXXXXX") || exit 1
trap 'rm -f "$out" "$out.rc"' EXIT
{ "$@" 2>&1; echo $? > "$out.rc"; } | tee "$out"
rc=$(cat "$out.rc")
if [ "$rc" != 0 ]; then
  echo "exit_inflight_rma: the run's exit status is $rc"
  exit 1
fi
n=$(grep -c 'completions after the drain' "$out")
if [ "$n" != 2 ]; then
  echo "exit_inflight_rma: $n processes, not 2, reported their completions"
  exit 1
fi
if grep -Eq '[1-9][0-9]* completions after the drain' "$out"; then
  exit 1
fi
if grep -Eq '[1-9][0-9]* completions during the drain' "$out"; then
  exit 0
fi
echo "exit_inflight_rma: nothing was in flight at exit; the run checked nothing"
exit 77
