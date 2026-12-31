# The shrink/expand coordinator

This chapter covers `charm_coordinator` (`tools/coordinator/coordinator.cpp`), through which a process joins a running job. The runtime's side is in [rescale.md](rescale.md), "Processes that join". The frames are in `src/rescale/protocol.h`, and the client calls in `src/rescale/coord_client.h`.

## The protocol

Process 0 of the job, the processes that wait to join and those that have joined have a connection; process 0 has two. The coordinator keeps the address and the command line of process 0 and the list of those that wait. It does not hold the membership of the job: process 0 decides it, and sends it with the change.

| Message | From | Answer |
|---|---|---|
| `REGISTER_JOB` (token, address, arguments) | process 0, once | a reply |
| `QUERY_JOB` (token) | a process before it registers | whether the job has registered, and the address and the command line of process 0 |
| `REGISTER_NEWCOMER` (token, address) | a process that wants to join | a reply; later `INTEGRATE` |
| `QUERY_WAITING` (token) | process 0 | the id and address of each process that waits, in order of registration |
| `COMMIT` (number of processes after the change, table of addresses, ids of those to admit) | process 0 | whether it was done. If so, each one named has been sent `INTEGRATE` (its number, the number of processes, the table); they get the last numbers, in the order of the ids. If one of them no longer waits, or the job has aborted, none is admitted |
| `WATCH` (token) | process 0, on its second connection | a reply; it is a member from now on. A new process is one from the `COMMIT` that names it |
| `ABORT` (text) | a member that aborts | none |
| `LEAVE` | a member that exits or that a rescale removes; it is one no more | none |
| `JOB_ABORTED` (text) | the coordinator, to every other member, once | none |

- When a member sends `ABORT`, or its connection closes without a `LEAVE`, the coordinator sends `JOB_ABORTED` to the others, with the text of the `ABORT` or with one that says that a process ended without exiting. What the processes do then is in [rescale.md](rescale.md), "When a process ends early".
- The job has ended when process 0's first connection (`jobFd_`) closes. The coordinator then closes the connections of those that wait, and refuses every later request.
- A request is refused by closing its connection; the coordinator prints the reason.
- The second word of a frame holds `kProtocolVersion` and the message type. A frame of another version is refused as an unknown message. Raise the version with every incompatible change.

## Out of file descriptors

At startup the coordinator raises its open-file soft limit to the hard limit. It holds two connections of process 0, one of each process that waits, and one of each that has joined and not left. It can still run out of descriptors, when these are more than the limit allows (the hard limit, at most 10240).

When `accept()` fails with `EMFILE` or `ENFILE`, the connection stays in the listener's queue:

- On Linux, `poll()` then keeps reporting the listener as readable. A loop that only retries `accept()` would spin.
- macOS drops the connection inside the failed `accept()`.

The coordinator therefore keeps a spare descriptor, open on `/dev/null`. When it runs out of descriptors, it does the following:

1. It closes the spare, accepts the queued connection on the descriptor this frees, and closes that connection at once, so the client sees it refused. Then it reopens the spare. This repeats until the queue is empty.
2. If the spare cannot be reopened, because another descriptor was taken in between, nothing is left to refuse with. The coordinator then **parks** the listener: it stops polling it, and queued connections wait. A parked listener does not make `poll()` return, so the coordinator does not spin.
3. When a client closes, and once a second while the listener is parked, the coordinator tries to reopen the spare. When it succeeds, it unparks the listener.

It prints "out of file descriptors" once each time it runs out, not once per refused connection. The flag that controls this is cleared when a client closes.

## Limits on the options

- `--io-timeout S` bounds how long a client may take to send a whole frame once it has started one. It does not apply to process 0. The coordinator serves one client at a time, so a client that sends part of a frame, also one without the token, stalls the others for up to S. Keep S well below the 30 s after which the job aborts for lack of an answer. S must be a finite number greater than 0 and at most 86400 (one day). Anything else, including `0`, `nan` and `inf`, is rejected at startup with the usage message; there is no setting that never drops a client.
- `kMaxFrameBytes` (64 MiB) bounds every frame in both directions, and `kMaxAddressBytes` an address.
