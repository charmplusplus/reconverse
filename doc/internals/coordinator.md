# The shrink/expand coordinator

This chapter covers parts of `charm_coordinator` (`tools/coordinator/coordinator.cpp`), the process that holds the membership of a job that can shrink and expand. It describes how the coordinator handles running out of file descriptors and the limits on its options. The wire protocol is in `src/rescale/protocol.h`.

## Out of file descriptors

The coordinator keeps one TCP connection per process of the job. At startup it raises its open-file soft limit to the hard limit, and it exits if that limit leaves fewer than `--initial-size` + 16 descriptors. A job can still reach the limit later, for example when newcomers connect during an expand.

When `accept()` fails with `EMFILE` or `ENFILE`, the connection stays in the listener's queue:

- On Linux, `poll()` then keeps reporting the listener as readable. A loop that only retries `accept()` would spin.
- macOS drops the connection inside the failed `accept()`.

The coordinator therefore keeps a spare descriptor, open on `/dev/null`. When it runs out of descriptors, it does the following:

1. It closes the spare, accepts the queued connection on the descriptor this frees, and closes that connection at once, so the client sees it refused. Then it reopens the spare. This repeats until the queue is empty.
2. If the spare cannot be reopened, because another descriptor was taken in between, nothing is left to refuse with. The coordinator then **parks** the listener: it stops polling it, and queued connections wait. A parked listener does not make `poll()` return, so the coordinator does not spin.
3. When a client closes, and once a second while the listener is parked, the coordinator tries to reopen the spare. When it succeeds, it unparks the listener.

It prints "out of file descriptors" once each time it runs out, not once per refused connection. The flag that controls this is cleared when a client closes.

## Limits on the options

- `--io-timeout S` bounds how long a client may take to send a whole frame once it has started one. It does not apply to members of the job. The coordinator serves one client at a time, so a client that sends part of a frame, also one without the token, stalls the others for up to S. Keep S well below the 30 s after which the job aborts for lack of an answer. S must be a finite number greater than 0 and at most 86400 (one day). Anything else, including `0`, `nan` and `inf`, is rejected at startup with the usage message; there is no setting that never drops a client.
- `kMaxFrameBytes` bounds every frame in both directions. A membership message the coordinator would send is built first. If it is larger than this bound (64 MiB; a membership message holds about `kMaxFrameBytes / (8 + address bytes)` members, about 16,000 with 4 KiB addresses, see `src/rescale/protocol.h`), the coordinator closes the connections it was meant for and prints a line naming the message type, the number of members and the size. It does not send a frame the clients would reject.
