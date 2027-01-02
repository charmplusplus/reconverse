# Shrink/expand: the rescale point and the second pass through ConverseInit

This chapter describes the Converse part of no-restart shrink/expand, built with `RECONVERSE_SHRINK_EXPAND` (`CMK_SHRINK_EXPAND` in `converse_config.h`). A rescale keeps every process (the no-op), removes some, takes in processes that were started later, or both removes and takes in. How a program uses it (the calls, the messages it prints, the rules for exit and reductions) is in the top-level `README.md`, section "No-restart rescale".

A rescale has two parts. The **rescale point** (`ConverseCleanup`, `src/rescale/rescale.cpp`) stops every PE at a moment when no message is in flight between processes and no reduction is open. It then jumps back (`longjmp`) into `ConverseInitRescalable`, which calls `ConverseInit` a second time. That second call is the **survivor pass** (`ConverseInitSurvivor` and `converseResumePe`, `src/convcore.cpp`). It keeps the process's state and runs the program's start function again. A process that the rescale removes runs no survivor pass: it returns from `ConverseInitRescalable` (see "Membership change").

The pieces are in these files:

| File | What it holds for rescale |
|---|---|
| `src/rescale/rescale.cpp` | `ConverseInitRescalable`, the rescale point, the membership change, the refusals, the exit vote |
| `src/convcore.cpp` | the message counts, the survivor pass, the handler replay, the exit checks, `CmiRescaleNonemptyQueues`, `CmiRescaleSetNodes` and `CmiRescaleLeave` |
| `src/collectives.cpp` | `CmiReductionsPointState`, the reduction state the rescale point reads |
| `src/comm_backend/` | `canAllreduce`, `allreduceSumLong`, `canReconfigure` and `reconfigure`; LCI implements them |
| `src/conv-topology.cpp`, `src/cpuaffinity.cpp` | topology and binding on a survivor pass |
| `src/rescale/join.cpp` | the connection to `charm_coordinator` of process 0 and of the processes that wait to join |
| `include/converse.h` | the API, `_Cmi_rescalePass` and `CpvInitialize` |

## The rescale point

`ConverseCleanup` returns 0 at once unless `CmiSetRescalePending(1)` was called on this process. Otherwise it runs flush rounds, checks the reductions, changes the membership if the request does, and jumps.

### Message counts

Each process counts two numbers, in `src/convcore.cpp`:

- `Cmi_amSent`: active messages it handed to the backend for another process. The count is taken at the five places that call `comm_backend::issueAm`: `CmiSyncSendAndFreeNoPersistent`, `CmiInterSyncSendAndFree`, `CmiSyncNodeSendAndFree` and `CmiInterSyncNodeSendAndFree` in `src/convcore.cpp`, and `CmiSignal` in `src/conv-region.cpp`, which sends through its own handler (`g_signalAm`), through `CmiRescaleCountAmSent`.
- `Cmi_amArrived`: active messages from another process, counted in `CommRemoteHandler` when the message is queued, and in `signalAmHandler` (through `CmiRescaleCountAmArrived`) before it applies the signal.

Both are counted only in a rescalable run (`_Cmi_rescalable`).

A completed send means that the backend handed the message to the network, not that it arrived. A barrier after `flushSends` therefore does not show that nothing is in flight. The counts do: when the job's sums of sent and arrived messages are equal, every message sent between processes has arrived.

A message counts as arrived when it is queued, not when it runs (a signal is applied when it arrives). The survivor pass keeps the queues, so a message queued at the rescale point runs after it. When processes leave or join, no scheduler queue may hold a message (see "Queued messages").

### Sends the counts do not cover

The counts see active messages only. A program must not reach the rescale point while one of these is in progress, and the rescale point does not detect them:

- One-sided transfers (zerocopy puts and gets, `CmiPut` and `CmiGet` that go by the network). The data, and a put's signal, move by `issueRput`, `issueRputSignal` or `issueRget`, which are not counted.
- Device copies through a CUDA or HIP IPC mapping of a host peer's allocation (`CmiPut` and `CmiGet` on device memory, `src/conv-region-device.cpp`), and their decrements of the owner's counter through the shared counter area. They are one-sided, outside active messages, and exist only with `+ipc`, which a rescalable run refuses, so the rescale point never meets them.
- Device puts and gets to another process through the network (`CmiPut` and `CmiGet` on a device region without the IPC path, `putDeviceNetwork` and `getDeviceNetwork` in `src/conv-region.cpp`). They use `issueRputSignal` and `issueRget`, as host ones do, between processes of one host as well when there is no `+ipc`, so a rescalable run (which refuses `+ipc`) meets them; until its batch's completion issues it, such a transfer waits on the PE's device batch, which no handler at the rescale point completes. They are covered by the rule that a rescale needs every region, counter and target torn down. The process's registration cache of device sources and destinations (`src/conv-region-device.cpp`) is not torn down: nothing deregisters it at the rescale point, which suits a no-op rescale. The cache holds backend registrations (`SourceReg::mr`, which `registerMemory` also enters in the backend's `m_liveMrs`), and the backend's exit (`deregisterAllMemory`) releases every one of them: a transfer after a change that re-created the network backend would then use a freed registration. The membership change does not re-create the backend: a process that stays keeps its LCI devices and their registrations (see "Membership change"), and only a process that leaves runs the backend's exit. Device transfers after a membership change are not tested.
- The copies of staged device puts and gets (`CmiPut` and `CmiGet` on a device region where the network has no one-sided transfers or no put with signal; "Staging through host memory" in persistent-family.md). Their messages (`PutDataMsg`, `GetRequestMsg`, `GetReplyMsg`) go by `CmiSyncSendAndFree` and are counted; but a put waits on the origin PE's device batch before its message is sent, and its arrival, a get's copy out of the region and a reply into device memory wait on a device batch of the owner's or the reader's PE, which no handler at the rescale point completes. They are covered by the rule that a rescale needs every region, counter and target torn down. The process's pool of pinned buffers is not torn down; it holds no backend registration.
- Sends on a persistent channel (`CmiSyncSendAndFree` with a handle from `CmiUsePersistentHandle`), in `src/persist-comm.cpp`. `writeToBuffer` sends the payload by `issueRput`, which is not counted; the counted notification is sent only from `persistentPutDone`, when the put completes. A send that finds no free buffer, or a channel whose setup has not finished, waits in `slot->pending` until a handler (the buffer release or the setup reply) runs, and no handler runs at the rescale point. The sums can therefore be equal and stable for two rounds while such a send is in flight or not yet sent. In a no-op rescale the message is still delivered on the survivor pass; when processes leave it can be lost, or reach a process of another number.

These paths are not counted when processes leave either, and Reconverse does not detect them: a program that removes processes must have none in progress. A layer above can refuse a rescale while channels exist: `CmiPersistentHandleCount()` (`src/persist-comm.cpp`) returns the size of the PE's two channel tables, the send ends it holds and the receive ends whose buffers it holds. A channel from `CmiCreatePersistent` to a PE of the same node (same process) has no receive end and counts on the sender only; every other channel counts on both PEs. A receive end leaves the table when the sender's destroy message is handled, so the count can drop on a PE while other PEs tear channels down; summed over all PEs it is above 0 while any channel exists.

### Flush rounds

Each round does the following:

1. `comm_backend::flushSends(false)` posts what the backend still holds.
2. `comm_backend::barrier()`.
3. The process reads its two counts, its reduction state, a hash of the requested membership (`planHash`, 0 for the no-op) with its square and, if processes are to leave, the number of its scheduler queues that hold a message into the first `kVoteLen` longs of a vector of `kVoteTotal`, with `kAtPoint` set to 1, and the layer above's check, if one is set, fills the rest (see "The layer above's check").
4. `comm_backend::allreduceSumLong` sums the vector over the job.

The processes must have been given the same request: if the hashes are not all equal (`allEqual`, see "Reductions and postponement"), the rescale point aborts.

The flush ends when the summed sent and arrived counts are equal and are the same as in the previous round.

No Converse handler runs during the flush: the rescale point does not call the scheduler. LCI's `barrier()` and `allreduceSumLong` wait by calling `progress()`, so messages keep arriving and are queued, and network completion callbacks run. Some of these callbacks send counted messages: `persistentPutDone` (`src/persist-comm.cpp`) sends the notification of a persistent-channel message, and `CommRputLocalHandler` and `CommRgetLocalHandler` (`src/conv-rdma.cpp`) send the zerocopy acks.

If nothing were sent during the flush, one round would be enough. Every process reads its counts after the round's barrier, so the sent sum would be final, and arrivals only raise the arrived sum toward it. The second round is needed because completion callbacks can send during the flush: a message sent after one process's read can arrive before another process's read, and the sums can then be equal while a counted send has not arrived. Two rounds with the same equal sums exclude this. The counts only grow during the flush, so no process counted a send or an arrival between its last two reads. A message sent after its sender's final read was sent after the final round's barrier, and so after every process's read of the previous round; had it arrived before its receiver's final read, that receiver's arrived count would have changed between its two reads. Every message counted as arrived in the final round was therefore counted as sent in it, and since the sums are equal, every message counted in the final round was counted on both sides.

A message is counted as sent before it can arrive. If more messages arrived than were sent, and the sums are the same in two rounds, the rescale point aborts with the counts. This means a message sent on a path the counts miss, for example from a thread that is not a PE, or a fault in the counting.

### The time limit

If the job is not quiet `kFlushLimitSeconds` (120 s) after the first round, the rescale point aborts with the round number and the counts. The clock starts when the first round's allreduce returns, that is, when every process is at the rescale point, so a process still finishing a long handler does not use up the limit. Each process checks its own clock, and the first one past the limit ends the job. A wait inside `barrier()` or `allreduceSumLong()` is not covered by the limit.

### After the flush

Once the job is quiet, each process subtracts from its counts the values it read in the final round (`CmiRescaleSubtractAmCounts`). Every message counted in the final round was counted on both sides (see "Flush rounds"), so the amounts subtracted pair up over the job. What remains on a process is what it counted after its final read: sends made by completion callbacks during the rest of the rescale point, and arrivals. These sends and arrivals pair up with each other at the next rescale point. Setting the counts to zero instead would lose such a send or arrival on one side only: the next rescale point would abort with more messages arrived than sent, or never become quiet and stop at the time limit.

The counts therefore stay small: after each rescale point they hold only what was counted after the final read. A process that leaves in a membership change takes those counts with it, which is correct only if no counted message is sent after the final read; the rule that no one-sided transfer and no persistent send is in progress covers this.

A `comm_backend::barrier()` follows. No process starts its survivor pass until every process has finished the rescale point. The counts do not need this barrier: a message from a process already in its survivor pass that arrives at a process still at the rescale point is counted after the receiver's final read and stays in its count. `ConverseCleanup` then clears the pending flag, increments `_Cmi_rescalePass`, sets `_Cmi_rescaleMembershipChanged`, changes the membership if the request does (next section) and jumps to the landing point (see "The resume path").

## Membership change

`CmiRescaleRequest(availVector, numOldNodes, targetNumNodes)` takes one byte per process, nonzero for one that stays. The target is the number that stay plus the number that join (next section). Every process gives the same arguments, and computes from them `g_survivors`: `g_survivors[i]` is the current number of the process that becomes process i.

**The numbering rule.** The processes that stay keep their order and are numbered from 0 without gaps; those that join get the numbers after them. When processes 1 and 3 of 4 leave, 0 stays 0 and 2 becomes 1. `CmiRescaleNewNode(old)` gives the number after the last rescale of the process that had the number `old` before it, or -1 if that process left; `CmiRescaleMembershipChanged()` tells whether the last rescale changed the membership.

**Queued messages.** When processes are to leave or join, a message in a scheduler queue postpones the rescale point: a message queued on a leaving process would be lost, and a broadcast that is part way down its tree would continue on a tree of another size. `CmiRescaleNonemptyQueues` counts, on the PE, the queues that hold one: its own and its urgent queue, the node queue, `CsdSchedQueue`, `CsdNodeQueue`, the seed balancer's queue and, with `CMK_TASKQUEUE`, `CsdTaskQueue`. This is checked after the Converse reductions and the layer above's check, and the warning reads `K scheduler queues hold messages, and the set of processes is to change`. The seed balancer's load reports are messages too: soon after the last seeds have run, one can wait in a queue and postpone the point once more. A program reaches the rescale point with its queues empty, for example from a handler run after every PE has reported that it has handled its messages. In a no-op rescale the queues are not looked at.

**The change.** After the barrier at the end of the rescale point, every process, those that leave included, calls `comm_backend::reconfigure(survivors, newNodeId)`. LCI's (`CommBackendLCI::reconfigure`) does the following:

1. For each LCI device, an allgather over the current processes of the device's endpoint address (`lci::get_endpoint_address`, `lci::allgather_x`).
2. A barrier, and then `progress()` until no device has an operation posted (`lci::test_drained_x`) and Reconverse's own list of waiting operations is empty. A process that leaves is done here (`m_left`).
3. Each process that stays calls `lci::reconfigure_peers` on every device with the addresses of the processes that stay, in their new order, and its new rank, and sizes the tables indexed by rank again (`resetRankTables`).
4. `CommBackendLCI::meetNewPeers`, a barrier under the new ranks of those that stay and those that join. Without it a message from a process that has the new ranks could reach one that still has the old ones. Every process sends an empty message to every lower rank; when a process has one from every higher rank, it answers them. The messages match by tag alone.
Where the completion data of the libfabric provider holds less than 8 bytes (efa), LCI derives the sender's rank from its source address, so a process that still has the old ranks receives such a message with the sender's old rank, or with none if the sender is joining. `LCI_OFI_RANK_FROM_SRC=1` makes LCI do so with any provider; the `-srcrank` test entries use it.

**Connections.** On a provider that connects processes when they first exchange a message, `meetNewPeers` leaves a connection between every two processes, each opened by the higher rank only. This order is needed with libfabric's `tcp` provider, versions 1.18 to 2.5 at least. When two processes connect to each other at the same time, the provider drops one of the two connections. It decides by the process id it stored with the connection (`remote_pid` in `prov/tcp/src/xnet_rdm_cm.c`), and `xnet_alloc_conn` does not clear that field when it reuses the record of a closed connection. After a process has left, the record can hold the id of that process; the provider then takes the second request for one from a restarted peer and closes the connection that is in use, and the message on it is lost. A job without a rescale does not reuse records.

`comm_backend::reconfigure` then reads the new node id and count from the backend, and `CmiRescaleSetNodes` sets `Cmi_mynode` and `Cmi_numnodes`; the survivor pass sets the numbers derived from them. The devices, the packet pools and the memory registrations of a process that stays are kept.

**A process that leaves.** `CmiRescaleLeave` runs `CmiNodeTeardown`, as `ConverseExit` does: it shuts the backend down and frees the queues and the handler tables. `CommBackendLCI::exit` skips its barrier when `m_left` is set, so the process waits for no other. The process then jumps to the landing point with the value 2, and `ConverseInitRescalable` returns to its caller, usually `main`. The process has no Converse state left, and may not call Converse functions that need it. The exit hook (`CmiSetExitHook`) and the exit vote do not run in it, and its exit status is what the program makes it.

## Processes that join

A rescalable job started with `+coordinator <host>:<port>` can take in processes that are started later, each on its own, as the same program with the same `+coordinator` and `+newcomer`. No launcher and no PMI connects the two: both register with `charm_coordinator` (`tools/coordinator/coordinator.cpp`, [its chapter](coordinator.md)), and only at the rescale does the new process become a peer in LCI. `src/rescale/join.cpp` is the runtime's side of it, on top of `coord_client.h`.

**Arguments.** `ConverseInit` calls `CmiRescaleJoinOptions` before it reads any option. A process of the job keeps its command line there (`g_arguments`), and process 0 sends it when it registers. A new process asks the coordinator for it (`rescale_join::jobArguments`, `QUERY_JOB`), waits until the job has registered, and goes on with it instead of its own. The options that belong to one process are its own: its size (`+pe`, `+p`, `+ppn`) and its CPUs (`+pemap`); `takeOwnOptions` lists them. `+setcpuaffinity` is the job's: it alone decides whether `CmiInitCPUAffinity` gathers the topology, which registers handlers (tests: `rescale_expand-setcpuaffinity`, `-jobaffinity`). An option for the whole job needs no entry anywhere. If the rest differs from the job's, the process prints the job's (tests: `rescale_expand-options`, and `-devices` for an option that the backend reads).

**Registration.** When its start function has returned, process 0 registers the job (`REGISTER_JOB`), and a new process registers as a newcomer (`REGISTER_NEWCOMER`), each with an address: a magic number, its identity, and its LCI address. The identity is text with one item a line: the number of handlers registered at the start, the libfabric provider in use (LCI's `ofi_provider_name`, which names it in the commit of `RECONVERSE_RESCALE_LCI2_TAG`; an LCI without that change gives the hint, so a process can be refused that differs only in the hint, and a different provider is not seen without one), the size of the LCI address, the size of LCI's eager messages, which follows from `LCI_ATTR_PACKET_SIZE` in each process's environment, what the start function gave to `CmiRescaleSetIdentity` (Charm++ gives its build and the program's registrations), and the build id (`buildId`). That is the id which the linker writes into the executable, `LC_UUID` on macOS and the `NT_GNU_BUILD_ID` note on Linux, and the one of the library that holds Reconverse if that is another file. Copies of a file have the same id. Linking the same sources again can give another one: a generated file's name or a note of the linker with the time (XALT, on many clusters) is part of what the linker hashes. Code in other shared libraries is not compared. Files linked without an id give `none`, and are not told apart; `RECONVERSE_SHRINK_EXPAND` passes `-Wl,--build-id` to programs that link Reconverse with CMake. The other processes of the job do not talk to the coordinator. A new process has the address of process 0 from the `QUERY_JOB` and compares the identity with its own before it registers. If they differ, it prints the first line that differs and exits with status 1 (tests: `rescale_expand-refused`, `-otherbuild`, `-otherpackets`, `-otherprovider`, `-otherprogram`). If the coordinator closes the connection without an answer to the `QUERY_JOB`, the process says that it did not join and exits with status 0: it cannot tell a job that has ended, where a late process is no error, from a wrong token or another version of the protocol. It registers with an empty identity, since process 0 gets the addresses of all that wait with every poll. `CmiRescaleWaiting()` on process 0 asks which newcomers wait (`QUERY_WAITING`). If the connection to the coordinator closes, process 0 prints a warning, no process can join any more, and the job goes on; it can still remove processes. If the coordinator does not answer process 0 within 30 s (`kAnswerSeconds`), the job aborts.

**The first pass of a new process.** It starts Converse as a job of one process, but keeps LCI running (`_Cmi_rescaleKeepNetwork`), since a job of one process otherwise does without it. It runs the program's start function, so its handlers are registered at the same indices as everywhere (`CmiRescaleJoining()` tells the layer above, which must not start the program). Then `CmiRescaleStarted` calls `joinJob`, which registers, and runs the scheduler until the coordinator admits the process (`INTEGRATE`) or closes the connection because the job has ended.

**The rescale.** `CmiRescaleRequest` with a target above the number that stay takes in the difference (`g_joining`).

1. The check at the rescale point has an entry for new processes that no longer wait (`kGone`), which postpones the point.
2. After the last flush round the processes that stay learn the new processes' LCI endpoint addresses from process 0, through `allreduceSumLong`. In `reconfigure`, when no message of the old set is left, process 0 commits the change (`rescale_join::commit`, `COMMIT`): it names the new processes and gives the table of all addresses, and the coordinator sends each its number and the table. If a new process has ended between the check and this commit, process 0 aborts the job: the other processes may have changed their peers already. If it ends after the commit, the coordinator tells process 0, and the job ends (see "When a process ends early"). A rescale that only removes processes does not use the coordinator.
3. Those that stay call `reconfigure` with the new addresses at the end of the table; a new process calls `comm_backend::join`, which calls `lci::reconfigure_peers` with the same table. All meet at the barrier under the new ranks. LCI starts its collective sequence number again in `reconfigure_peers`, so the collectives of old and new processes match.
4. In one more allreduce (`shareState`) process 0 gives the new processes the pass and the Converse reduction counters. A new process sets them (`CmiReductionsSetPointState`, `_Cmi_rescalePass`) and jumps into the survivor pass, where it does what the others do. `CmiRescaleFirstPass()` tells the pass in which a process joined, and `CmiRescaleKeptNodes()` the number of processes that were there before: the new ones have the numbers from there on.

After that a new process does not differ from the others; it can be removed again.

## When a process ends early

`CmiAbort`, a fatal signal and a kill end one process. Its launcher then ends the processes that it started, but knows nothing of those that joined, nor does theirs know of the job. The coordinator connects them. Process 0 and every process that has joined are its members (`WATCH`, `COMMIT`; [coordinator.md](coordinator.md)): each keeps a connection (`g_watchFd` in `join.cpp`) as long as it is in the job, and a thread that sleeps in a read on it.

- `CmiAbort` in a member sends its text to the coordinator (`rescale_join::reportAbort`), without waiting. A member that ends in any other way closes its connection, which the kernel does for it. `CmiNodeTeardown` sends `LEAVE` first, so an exit, or leaving at a rescale, is no failure.
- The coordinator tells the other members, once. The thread of each prints the reason, runs the functions of `CmiRegisterAbortFlush` and ends its process (`CmiAbortWithJob`), and its launcher ends the rest of the launch. Such a process reports nothing itself.
- A process of the first launch other than process 0 has no connection. When it aborts, the launcher ends process 0, whose connection closes.

It is a thread, and not a poll in the scheduler, because a PE can be waiting in a barrier of the rescale point, or for the process that has ended, and because it costs the scheduler nothing. It runs only in process 0 of a job with `+coordinator` and in processes that joined. It takes no signals. If the coordinator itself ends, the thread returns, and the job goes on.

## Reductions and postponement

A Converse reduction (`CmiReduce`, `CmiNodeReduce`, `CmiListReduce`) may not be open at the rescale point. `ConverseCleanup` checks this in the same allreduce as the counts, using `CmiReductionsPointState` (`src/collectives.cpp`). Each process reports:

- the number of open PE reduction slots and open node reduction slots. A slot is open from the first contribution or child message until the result is sent on;
- its PE reduction counter (`_reduction_counter`, advanced by `CmiReduce`), its node reduction counter (`_node_reduction_counter`) and its list reduction id counter (`_reduction_request_counter`, advanced by `CmiGetGlobalReduction`).

A contribution that has arrived but has not run is in a queue, and every slot is still empty. For `CmiReduce` and `CmiNodeReduce` the counters show it: the process that sent it has moved its counter past the receiver's. For `CmiListReduce` the id counter shows it only when the program takes each id just before the reduction that uses it: every PE takes the same ids in the same order, so a contribution queued under an id that every PE has already taken (CCS, for example, takes one id per handler in `CcsSetMergeFn`, at startup) leaves the counters equal and is not seen.

`CmiReductionsPointState` reports each counter as the number of ids it has handed out: the PE and list counters step by `CmiReductionID_multiplier` (2), so it divides them by it, and the node counter steps by 1. The counts are compared without an extra round. Each process contributes the low 20 bits of each count (`kCounterMask`) and its square. N values are all equal to m exactly when their sum is N m and the sum of their squares is N m^2 (the sum of (c - m)^2 is then zero); `allEqual` tests this. Counts that differ by a multiple of 2^20 (1,048,576 reductions of one kind) look equal. The largest number it computes is the sum of squares, below N times 2^40, which fits in a signed 64-bit long for N up to 2^23 (about 8.4 million processes).

If a slot is open or the counters differ, the rescale point is postponed. Every process sees the same sums and takes the same decision. `ConverseCleanup` returns `CMI_RESCALE_POSTPONED` on every PE, and the pending flag stays set. PE 0 prints the warning once per request; `g_postponeWarned` is cleared by `CmiRescaleRequest`.

The program then lets its reductions complete and calls `ConverseCleanup` again. `tests/rescale_noop -reduce` does this from a separate handler that the reduction's result handler broadcasts, not from inside the result handler: while the result handler runs, the reduction code still holds its slot.

### The layer above's check

A layer above Converse can have the rescale point postponed for its own state, for example Charm++ for an open array reduction or an element migration in flight. It registers the check with `CmiRescaleSetPointCheck(n, kinds, names, fn)`. Each of the n entries is of one of two kinds:

- `CMI_RESCALE_POINT_OPEN`: one long, a count that must sum to zero over the job (for example, the reduction rounds open on this process);
- `CMI_RESCALE_POINT_PAIR`: two longs, a "sent" and a "done" count whose job-wide sums must be equal (for example, element migrations sent and installed).

In each flush round, after reading its own counts, `ConverseCleanup` calls `fn` with the `CMI_RESCALE_POINT_MAX` longs that follow the first `kVoteLen` entries of the vote, all set to zero; `fn` fills them in the order of the entries. They travel in the same `allreduceSumLong` as Converse's entries, so the check costs no extra round, and every process decides on the same sums. The vote always has room for `CMI_RESCALE_POINT_MAX` longs, used or not, so the rescale point and `CmiRescaleExitVote` sum vectors of the same length whether or not a check is set. A check that needs more than `CMI_RESCALE_POINT_MAX` (16) longs, or an entry of another kind, aborts at registration.

The rescale point looks at the entries only when the message counts are quiet, after the flush. If the Converse reduction check passes and an OPEN sum is not zero or a PAIR's sums differ, the rescale point is postponed as for an open reduction, and PE 0's warning gives the first such entry's name and sums (`pointCheckFailure`), for example `test-open: 1 open` or `test-pair: 1 sent, 0 done`. The warning is printed once per request, as for reductions.

`fn` runs inside `ConverseCleanup` on the PE's main thread. It must not send or call the scheduler: it runs between collectives, and no handler may run. Every process must register the same entries; the sums are added entry by entry.

## Exit against the rescale point

`ConverseExit` and the rescale point both run the same backend collectives across the job. Rank 0 of an exiting process runs `flushSends`, `barrier()` and then, in a rescalable run, `CmiRescaleExitVote`: an allreduce of `kVoteTotal` longs, all zero. A flush round runs `flushSends`, `barrier()` and an allreduce of `kVoteTotal` longs with `kAtPoint` set to 1. LCI matches collectives by a per-process sequence number, not by kind. If some processes exit while others are at the rescale point, their barriers and allreduces pair with each other.

The `kAtPoint` entry detects this. At the rescale point, its sum must be N; in `CmiRescaleExitVote`, it must be 0. Otherwise both sides abort with `k of N processes reached the rescale point while the others exited`.

On a backend without allreduce (LCW, two or more processes) `CmiRescaleExitVote` returns at once: such a run is refused (see "Refusals"), so no process can be at the rescale point. The test is `canAllreduce()`, which depends only on the backend and so gives the same answer on every process: every process votes or none does. A process that skipped the vote while another voted would leave that allreduce unmatched.

Each process also checks locally. `_Cmi_exitStarted` is set when `CmiExitHandler` or `ConverseExit` runs. Then:

- `CmiSetRescalePending(1)` aborts if the exit has started;
- `ConverseCleanup` aborts if the exit has started while a rescale is pending;
- `ConverseExit` aborts if a rescale is pending;
- `CmiExitHandler` aborts if a rescale is pending, except for `CmiExit(1)`, which aborts every PE anyway.

The rule for the layer above follows from this: one PE orders exit and rescale. It does not arm a rescale after it has started the exit, and it holds an exit request that reaches it after the arm until the survivor pass has run the start function, or it withdraws the request first with `CmiSetRescalePending(0)`.

`converseResumePe` clears `Cmi_state.stopFlag` and the interop exit flag. A stop requested of the scheduler loop that the rescale point left does not carry over to the survivor pass. No exit is lost by this, because an exit that has started makes the rescale point abort.

## Handler registration replay

A survivor keeps its handler table, because queued messages and every variable that holds a handler index refer to it. Converse's own handlers, registered before the start function, are not registered again. The start function runs again and registers the program's handlers.

A process that joins in a later membership change will register all of its handlers once, starting from an empty table. Survivors and newcomers must give every handler the same index. A survivor pass therefore replays the registrations of its start function:

- `CmiRescaleSaveStart` records `Cmi_handlerStartBase`, the table size just before the first pass's start function.
- On a survivor pass, `converseResumePe` sets `Cmi_handlerReplayNext` to that base. Registration k of the start function gets index base + k. `CmiRegisterHandlerEntry` checks that the first pass registered the same function at that index (`Cmi_handlerRegisteredFn`), and aborts otherwise: two processes would dispatch that index to different functions.
- A registration past the number the first pass's start function made (`Cmi_handlerStartupCount`) is appended as usual, at the end of the table. The table can hold more than that number: registrations made after the first pass's start function returned, and appends on earlier survivor passes. These are not compared.
- When the start function returns, `CmiHandlerCheckStartupReplay` ends the replay (`Cmi_handlerReplayNext` becomes -1). On the first pass it records the table size in `Cmi_handlerStartupCount`. On a survivor pass it aborts if fewer handlers were registered than on the first pass: a layer skipped registrations, and a newcomer would number the later ones differently.

Registrations after the start function returns are appended, as in a run that never rescaled.

`Cmi_handlerRegisteredFn` holds, per slot, the function it was registered with. `CmiNumberHandler` repoints a slot without changing this entry. In a rescalable run `CmiNumberHandler` may only repoint an index that `CmiRegisterHandler` returned (`CmiCheckNumberedHandler`). A slot it created past the end of the table would have no registration a survivor pass could replay.

Handlers registered inside `CmiInitCPUTopology` and `CmiInitCPUAffinity` follow the same rule; see "Topology on a survivor pass".

### Keeping the registrations

A layer above may keep the first pass's registrations instead of repeating them. Charm++'s start function, `_initCharm`, registers handlers in about a dozen module initializations and in every `initnode` and `initproc`, and each of these also allocates or resets state. Repeating the registrations would mean running all of them again with guards, so Charm++'s survivor path skips them and keeps the registrations.

`CmiRescaleKeepHandlers(n)` moves the replay forward over the next n registrations of the first pass's start function (all that remain for n < 0). Their slots keep their function, their `userPtr` and whatever `CmiNumberHandler` last pointed them at, for example the buffer handler a layer above installs in its resume hook. The call has the same effect on the replay as n registrations of the same functions, so the rest of the replay is unchanged:

- It is valid only where the replay is active: on a survivor pass, inside the start function, on each PE for its own table. Elsewhere it aborts. On the first pass there is nothing to keep, and a process that joins later runs a first pass.
- Registrations after a keep are compared with the slots that follow the kept ones. A layer can therefore keep some registrations, repeat others, and keep the rest. Charm++ would do this if it ran the topology gather again after a membership change: it would keep the registrations before `CmiInitCPUAffinity`, call it and `CmiInitCPUTopology`, which register their own handlers again, and keep the rest. It keeps all of them in this version.
- Keeping more registrations than remain aborts: the layer's count of the first pass does not match this PE's. Once the start function has registered past the first pass's count, none remain: keeping all that remain, or 0, keeps nothing.
- `CmiHandlerCheckStartupReplay` counts the kept registrations as made, so keeping all that remain satisfies its check for fewer registrations.

`CmiRescaleStartupHandlerCount()` gives a layer the counts it needs to split the keep: inside the start function, the registrations made or kept so far on this pass (`Cmi_handlerReplayNext` minus the base on a survivor pass, the table size minus the base on the first pass); after it, the number the first pass's start function made. A layer records the count at each split point on the first pass and passes the differences to `CmiRescaleKeepHandlers` on a survivor pass.

A process that joins in a later membership change keeps nothing: it registers every handler in the order of a first pass, so its indices equal the indices the survivors kept. This holds only if the layer's first pass registers the same handlers in the same order on every process, as the replay already requires.

## The resume path

### The landing point

`ConverseInitRescalable` (`src/rescale/rescale.cpp`) sets `_Cmi_rescalable`, calls `setjmp(g_landing)` and then calls `ConverseInit(argc, argv, fn, 0, 0)`. Reconverse owns the landing point, not Charm++, so a Converse program can rescale and be tested without Charm++.

The landing point is in `ConverseInitRescalable`'s stack frame, on the thread that runs rank 0. This frame stays on that thread's stack for as long as the job runs, because `ConverseInit` with `initret` 0 does not return; in a process that leaves, the jump goes to the same point and `ConverseInitRescalable` returns. Interoperation mode (`CharmLibInterOperate`) returns from `ConverseInit`, so `ConverseInitRescalable` refuses it. `argc`, `argv` and `fn` are not changed between the `setjmp` and the `longjmp`, so their values are defined after the jump.

After the jump, in a process that stays, `ConverseInitRescalable` calls the resume hook (`CmiSetRescaleResumeHook`) with the pass about to start, and calls `ConverseInit` again. The resume hook is where a layer above resets the flags its initialization must find as on the first pass.

### One PE per process

The rescale point leaves the scheduler on every PE and lands on the thread that called `ConverseInitRescalable`, which runs rank 0. Ranks 1 and up run on threads of their own, and those threads have no way back to the landing point. A rescalable run therefore has one PE per process. `ConverseInit` checks this after it has the node size. If a node has more than one PE, process 0 prints the error, every process calls `comm_backend::exit()` and the exit hook, and exits with status 1. Several PEs per process is a later phase.

This refusal calls `comm_backend::exit()` before any PE has run `init_mempool`. `CommBackendLCI::exit` therefore returns early when the per-rank table of pools (`Cpv_addr_mempool`) does not exist yet. The same path serves the other startup refusals, such as a `+pe` that is not a multiple of the number of processes (`tests/args`, `args-refuse-pe-multinode`).

### The survivor pass through ConverseInit

`ConverseInit` calls `ConverseInitSurvivor` when `_Cmi_rescalePass` is greater than 0. `_Cmi_rescalePass` is written only by `ConverseCleanup`, just before its jump, while no other PE of the process runs.

`ConverseInitSurvivor` keeps everything `ConverseInit` set up on the first pass: the communication backend, the runtime options it parsed, the queue arrays, the handler tables and locks, and the timer epoch, so `CmiWallTimer` does not go backwards. It sets the process's place in the job (`Cmi_npes`, `Cmi_nodestart` and the global numbers, for one partition) and the start function, prints `Reconverse> Rescale N: continuing with ...` on process 0, and calls `converseResumePe(0)`. After a membership change, `CmiRescaleSetNodes` has set the process's new number and the number of processes before the jump.

`ConverseInitSurvivor` runs no backend barrier. The rescale point ended with one, and a process that joins at a rescale has run no barrier the others could pair with.

### The survivor pass of a PE

`converseResumePe` does not repeat what `converseRunPe` does before the start function. Its results are kept: the queues and the messages in them, the handler table, `Cpv` state, Ccd callbacks, the CCS table and server, the message pool, the Cth state of the thread, and the reduction tables and counters. A process that joins later runs the same steps and registers the same handlers in them. The hooks the layer above set for initialization (`CmiIsomallocInitFn`, `CmiTraceFn`) are not called again.

What `converseResumePe` does:

1. It sets the PE's place in the job (`Cmi_state.pe`, `rank`, `node`, `Cmi_myrank`), renumbered after a membership change.
2. It clears the idle state, `Cmi_state.stopFlag` and the interop exit flag.
3. It starts the handler replay at `Cmi_handlerStartBase`. The start function repeats or keeps (`CmiRescaleKeepHandlers`) the registrations.
4. It frees the previous pass's copy of the arguments and makes a new copy of the first pass's arguments. The start function consumes its arguments in place, so `CmiRescaleSaveStart` copied them just before the first pass's start function. The previous pass's copy would otherwise be lost at the jump.
5. It has the seed balancer recompute this PE's neighbors (`CldRescale`). Seeds that wait in the PE's own queue stay there. Batches of seeds queued at the rescale point are taken in after it, but the loads that they and queued status messages report are ignored (`pass` in `src/cldb.neighborhood.cpp`).
6. It meets the other ranks at a node barrier, runs the start function, ends the replay, and runs the scheduler and `ConverseExit`.

Messages queued at the rescale point, and Ccd callbacks that are due, can run inside the start function wherever it polls the scheduler.

A later phase will add the steps that bind a new thread to its rank (`initThread`, the `Cpv` pointers), for runs with several PEs per process.

### Cpv variables

`CpvInitialize` (`include/converse.h`) allocates a new cell on every call during the first pass. On a survivor pass, a variable this thread has already initialized keeps its cell, so whatever it points at (a queue, a table) survives the second pass through initialization. The macro tests `_Cmi_rescalePass` directly, which is why it is a variable with C linkage in every build; in a build without the option it is always 0.

## Topology on a survivor pass

`CmiInitCPUTopology` (`src/conv-topology.cpp`) gathers the host of every process, which is a Converse collective. A program must not reach the rescale point while the gather is in progress.

`cpuTopoInitDone` holds the pass of the last first call, plus one. On the first pass, later calls see their own pass and return at once. On a survivor pass the first call does not gather: `LrtsKeepCpuTopo` consumes the gather's flags (`+obtain_cpu_topology`, `+skip_cpu_topology`, `+show_cpu_topology`) so they do not reach the program, registers the gather's handlers in the same place as on the first pass, so that the handler replay finds them at the same indices, meets at a node barrier and raises `CcdTOPOLOGY_AVAIL`. It sends no message.

The tables are right by then. After a no-op rescale the answers of the last gather still hold. After a membership change, before the survivor pass, `CmiRescaleGatherTopology` clears the last results (`cpuTopoReset`) and builds the tables again for the new numbers, with one `allreduceSumLong` over the hosts and binding fingerprints instead of the scheduler. If any process has no table (`+skip_cpu_topology`), none has one afterwards. The function uses `Cmi_mynode`: `CmiMyNode()` is still the old number then. A layer that keeps its registrations instead of calling `CmiInitCPUTopology` again, as Charm++ does, has the same answers.

`CmiInitCPUAffinity` (`src/cpuaffinity.cpp`) keeps the binding on a survivor pass. The survivor pass runs on the threads the first pass bound. The binding is chosen within the CPUs the process started on, and the first pass's binding has since narrowed that set, so binding again would choose from the wrong set. It calls `CmiInitCPUTopology` only if the first pass called it there (`+setcpuaffinity`, recorded in `gatheredTopology`), because that call registers handlers and the indices depend on the order of registrations. With `+showcpuaffinity`, PE 0 prints that the affinity was kept.

A process that joins is PE 0 of a job of one process on its first pass, so it does not bind then. `CmiInitCPUAffinity` keeps its `+pemap`, and `CmiRescaleBindJoined`, called before the start function of the pass in which it has joined, binds it with its new PE number by the same rule (`bindPe`). The processes that stay keep their binding when their numbers change, so the CPU can be one that another process holds. With `+setcpuaffinity` and no `+pemap` a process that joins runs unbound and says so: the spread is computed from the number of PEs on the host, those that stay keep the spread of the smaller job, and the new one would often get the CPU of one of them while others are idle.

## Refusals

`CmiRescaleRefusal()` in `src/rescale/rescale.cpp` lists the runs that cannot rescale, and returns the first reason that applies, or `NULL`:

- a program not started through `ConverseInitRescalable`;
- `+ipc`, or `+ipcmode` other than `off` or `none` (the reason names the one given): messages through the shared-memory pool do not pass through the counted send and receive paths. In a run of one process `+ipc` builds no pool, but `converseRunPe` still gathers the CPU topology before the start function, which registers handlers that the survivor pass's handler replay does not find at the same indices, so `+ipc` is refused in a run of any size;
- a build with `CMK_USE_SHMEM` (Charm++'s `--enable-shmem`), in which the layer above builds a shared-memory pool in its start function (`CmiMakeIpcManager`, `coreIpcManager_`), for the same reason as `+ipc`. The refusal is of the build property, so in such a build a rescalable program that uses Reconverse alone is refused too, although it builds no pool;
- `+randomized_msgq`: its scheduler moves messages out of the queues into a per-PE pool (`src/scheduler_randomized.cpp`). The survivor pass keeps the queues, and the rescale point does not move messages from that pool back into them;
- `+partitions` or `+replicas` (the reason names the one given): the survivor pass sets the global numbering for one partition;
- a job of more than one process on a backend without allreduce (LCW). The base class's `allreduceSumLong` aborts.

In a build without `RECONVERSE_SHRINK_EXPAND`, `CmiRescaleRefusal()` returns that the option is off.

Each reason is refused at the first point of startup where it is known (feature-combination guideline G2: refuse at the earliest point where both features are known), so that a run that cannot rescale does not run until its first rescale request:

- `ConverseInit` calls `CmiRescaleStartupRefusal(argv)` on every process on the first pass, after the backend is up and the scheduler options are parsed, and before `CmiCreatePartitions`. It reads `+ipc`, `+noipc`, `+ipcmode`, `+partitions` and `+replicas` from `argv` without removing them, because they are parsed later (`CmiIpcCliInit` in `converseRunPe`, `create_partition_map`), and then evaluates `CmiRescaleRefusal()`. `+ipc`, a `CMK_USE_SHMEM` build, `+randomized_msgq`, `+partitions` and the backend are refused here. Each option is matched as its parser matches it: the flags and `+ipcmode` by the whole argument, `+partitions` and `+replicas` as `CmiGetArgIntDesc` does (`+partitions 2`, `+partitions=2`, `+partitions2`, the value read with `%i`, so `0x2` is 2), and `+replicas` only without `+partitions`. The scan has to see `+partitions` in a run of one process, which otherwise stops in `create_partition_map` because one process cannot be divided into two partitions.
- `ConverseInit` evaluates `CmiRescaleRefusal()` again right after `CmiCreatePartitions`, when `_partitionInfo.numPartitions` is set, so a partition count is refused at startup even if the scan did not read it as the parser did.
- `CmiMakeIpcManager`, which the layer above calls inside its start function, calls `CmiRescaleRefusePool()` on entry, which records the pool and evaluates `CmiRescaleRefusal()`. In a `CMK_USE_SHMEM` build `ConverseInit` has refused the run already, since Charm++ calls `CmiMakeIpcManager` on every process whenever it is built with `--enable-shmem`; this check refuses a pool built in a build without it.

All three use `CmiRescaleRefuseAtStartup`: process 0 of the job (`comm_backend::getMyNodeId()`: `CmiMyNode()` is not set yet at the first check, and at the second it counts within a partition) prints `Error: <reason>` to stderr, and every process calls `CmiStartupExit` (`src/convcore.cpp`), which shuts the backend down, calls the exit hook with 1 and exits with status 1. The one-PE-per-process refusal and the refusal of the size arguments (`+pe`, `+ppn`, `+p`) use `CmiStartupExit` too.

`CmiSetRescalePending(1)` aborts with `CmiRescaleRefusal()`'s reason when it is not `NULL`. Because the startup refusals evaluate the same list, this fires only for a program started with `ConverseInit`, or in a build without the option. `ConverseCleanup` does nothing unless the pending flag is set. A layer above can call `CmiRescaleRefusal()` before it orders a rescale.

Other refusals:

- `CmiRescaleRequest` aborts when `numOldNodes` is not `CmiNumNodes()`, when the target is below the number of processes that stay, when process 0 is to leave, and with the reason of `CmiRescaleMembershipRefusal()` if a process is to leave, or of `CmiRescaleJoinRefusal()` if one is to join.
- `CmiRescaleMembershipRefusal()` returns `NULL` when a rescale may remove processes. Otherwise it returns `CmiRescaleRefusal()`'s reason, that the run has one process, or that the communication backend cannot change the set of processes (`comm_backend::canReconfigure()`). LCI can when `lci::supports_reconfigure_peers` is true for every device: with its OFI (libfabric) backend, not with its ibv backend (`LCI_ATTR_BACKEND=ofi` selects OFI where ibv is LCI's default). The LCI must have `reconfigure_peers`: a build with `RECONVERSE_SHRINK_EXPAND` fetches one from charmplusplus/lci (`RECONVERSE_RESCALE_LCI2_TAG`), every other build fetches the pin from uiuc-hpc/lci, and with an LCI that lacks it (`RECONVERSE_LCI_RECONFIGURE` is off at configure time) the backend leaves these functions out and the reason is returned. A layer above asks before it orders the rescale point; Charm++ refuses the request with this text.
- `CmiRescaleJoinRefusal()` adds two reasons for a rescale that takes in processes: the job has no `+coordinator`, or this PE has registered a handler outside the first pass's start function (`CmiRescaleLateHandlerCount()`, `convcore.cpp`). A process that joins runs only the start function, so the next handler registered would have one index there and another on the others, and a message would run the wrong handler. The rescale point asks again on every PE, for a handler registered since the request. A process that is to join empties its queues before it registers with the coordinator and counts the handlers registered by then, so one with an extra handler is refused (`rescale_expand-refusedlate`). It also counts them while it waits, and goes when the count changes (`rescale_expand-waithandler`); one registered after its admission aborts the job. Tests: `rescale_expand-latehandler`, `-latestart`, `-latepoint`, `-startrequest`, `-nocoordinator`.
- `ConverseCleanup` aborts when called from a user-level thread. Everything after the jump runs on the thread record of the PE's main thread. A rescale point reached inside a user-level thread would abandon that thread's stack and leave its record current.
- `ConverseCleanup` aborts when called inside a Ccd callback, directly or from a handler the callback runs through the scheduler. `call_cblist_remove` (`src/conv-conds.cpp`) sets its list's `flag` while it runs the callbacks and clears it, and removes the callbacks it ran, after they return. The jump would skip both: the list would keep the callbacks already run, and every later `CcdRaiseCondition` of that condition would return at once, so no one-shot callback of it would run again. `CcdRaiseCondition` and `CcdCallBacks` count the callbacks running on the PE (`CcdCallbackDepth`), and the rescale point aborts unless the count is zero. Timer callbacks (`CcdCallFnAfter`) are counted too, so the rule is the same for every kind of Ccd callback.
- `ConverseCleanup` aborts when called before the current pass's start function has returned, from a handler that `CsdSchedulePoll` or `CsdScheduler` runs inside it. The handler replay depends on the point where the start function returns (see "Handler registration replay"): on the first pass `CmiHandlerCheckStartupReplay` would not have recorded `Cmi_handlerStartupCount`, so the survivor's check for fewer registrations could not fire; on a survivor pass the replay would not end, and registrations made later from handlers would be compared with the first pass's slots. `_Cmi_startFnReturned` (`src/convcore.cpp`) is set when the start function returns, next to `CmiHandlerCheckStartupReplay`, and cleared by `converseResumePe`; the rescale point aborts while it is clear.
- A rescalable run with more than one PE per process is refused at startup (see "One PE per process"), so a process that leaves is one PE.

In a build without `RECONVERSE_SHRINK_EXPAND`, `ConverseInitRescalable` is `ConverseInit`, `ConverseCleanup` returns 0, `CmiRescalePass` and `CmiRescaleMembershipChanged` return 0, `CmiRescaleNewNode` returns its argument, `CmiRescaleMembershipRefusal` returns the reason of `CmiRescaleRefusal`, and `CmiRescaleRequest` and `CmiSetRescalePending(1)` abort with a message that the option is off.

## Tests

`tests/rescale_noop` runs a counted ring of tokens through several no-op rescales. Its header lists what each PE checks. In the probe check, at least one neighbour probe per rescale must run after the rescale point when P > 1, because the PE that arms last sends to neighbours that are already at the rescale point. The test's other modes cover the postponement (`-reduce`; `-pointcheck`, in which the last PE's check reports an OPEN entry on the first attempt of each rescale and an unequal PAIR on the second) and the aborts (`-wrongreg`, `-skipreg`, `-exitwhilepending`, `-armInThread`, `-armInCcd`, `-pointInStart`, `-exitrace`); `expect_refusal.cmake` checks the message and the exit status of each. The startup refusals (`+ipc`, `+ipcmode shm`, `+randomized_msgq`, `+partitions` in the forms `CmiGetArgIntDesc` takes, `+replicas`, and more than one PE per process) must exit with status 1, print the reason once, stop before the start function prints `CmiRescaleRefusal()`, and, in the entries of one process, print the exit hook's line with status 1; `+ipc +noipc` and `+ipcmode off` must run; `-plainInit` starts the run with `ConverseInit`, so the backstop in `CmiSetRescalePending(1)` aborts; and in a build without the option, `rescale_noop-refuse-not-built` checks the text `CmiRescaleRefusal()` returns. The plain run checks that `CmiRescaleRefusal()` is `NULL` on PE 0, and each survivor pass fails if it is not. It also runs the modes that succeed, among them `-latereg`, in which the first pass registers a handler after its start function and each survivor's start function registers one more handler than the first pass's, which must be appended after it, and `-keep`, in which each survivor's start function keeps one registration with `CmiRescaleKeepHandlers`, repeats the topology calls' own, keeps the rest, checks `CmiRescaleStartupHandlerCount` at each of these points, registers one new handler, which must be appended, and then keeps all that remain and 0 registrations, which must keep nothing. The resume hook repoints the kept slot, and each survivor's start function sends a message to it on its own PE that must run the new function. That message waits in the PE's own queue, which the scheduler serves after the messages from other PEs, and a rescale point carries queued messages into the next pass, so a PE defers its next arm action until the message has run; otherwise the message could run in the next pass, after the next resume hook. Each of these modes must exit with status 0 and print the line of the test's exit hook (`CmiSetExitHook`), with the pass after the last rescale. `ConverseExit` calls the hook after its exit vote and the node teardown, so the line shows that both ran.

`tests/rescale_shrink/expand.sh` runs the same program with processes that join (`rescale_expand-*`): one, two at once, one that replaces an interior one, two that are renumbered while one joins (`order`), one after the other followed by a removal of two, and removals and additions mixed. In `coordgone` process 0 kills the coordinator and the job removes a process without it. In `coordstopped` it stops the coordinator instead, so that the connection stays open, and the job must abort. In `gonejoin` process 0 kills the process that waits after the request, and the rescale point must be postponed. In `abortjoined`, `killjoined`, `abortfirst`, `abortsecond` and `killfirst` one process aborts or is killed after two have joined, while no other PE returns to the scheduler; every launch must end by itself with a failure. In `killadmitted` the process that joins is stopped before the coordinator admits it and killed after, so the others are in the collectives of the rescale point. In the other tests the coordinator must not report an abort.

On Linux with hwloc, `rescale_expand-pemap` checks that a process that joins binds by its new number (`-oncore`: every PE is on the CPU of its number; `-distinct`: no two PEs on the same CPU), `rescale_shrink-pemap` that those that stay keep different CPUs, and `rescale_expand-setcpuaffinity` that a process that joins runs unbound. `server` gives every process `++server-port`: only process 0 starts a CCS server.

`tests/rescale_shrink` removes processes, 4 at the start, one PE each: the last one, an interior one, two at once (1 and 3), three rescales in a row (`2 1 1`) that end with one process, and one of 7. With `-queued` a message waits in a PE's queue at the rescale point, which must be postponed. In each pass every PE sends every PE one message of 64, 4000 and 300000 bytes, all PEs contribute to a reduction, and PE 0 broadcasts. A message carries its sender's and its receiver's number at launch and the pass, and the receiver checks both against the membership it computes itself; the start function checks `CmiRescaleNewNode`, the PE and process counts, its own number, and that the topology has all PEs on one host. A process that leaves must return from `ConverseInitRescalable` and print a line, and the run must exit with status 0. The test sets `LCI_ATTR_BACKEND=ofi`. It is built with the option and the LCI backend, not in a `CMK_USE_SHMEM` build. In a build whose LCI cannot change the processes, `rescale_shrink-refuse-lci` checks the reason and `-refuse-lci-abort` that `CmiRescaleRequest` aborts with it. Not tested: `CmiRescaleRequest`'s other aborts, the abort on different requests, and `CmiRescaleMembershipRefusal`'s other reasons. `rescale_shrink` ends with status 0 and no PASS line when the backend cannot change the membership, so its entries then fail on the missing line.

CI runs the whole test suite in a build with `RECONVERSE_SHRINK_EXPAND=ON`, not only `rescale_noop`. The option adds handler-table bookkeeping and other checks to the first pass of every program. CI's LCW build sets the option too, for `rescale_noop-refuse-lcw-multinode` (two processes on LCW are refused at startup), and its `CMK_USE_SHMEM` build sets it for `rescale_noop-refuse-shmem-build`, the only `rescale_noop` entries in such a build.

## Known gaps

- An abort reaches the processes of other launches through the coordinator only (see "When a process ends early"). If the coordinator has ended, or its host fails together with a process, the processes of the other launches wait.
- If a host loses its power or its network, the connections of its processes do not close, so the coordinator does not notice.
- The change is collective: its allreduces and barriers grow with the logarithm of the number of processes, but `meetNewPeers` sends one message for every pair of processes, and every process receives the whole table of addresses.
- If the coordinator is stopped for 30 s during a commit, process 0 aborts. A coordinator that never goes on tells no process of another launch.
- A process that ends after its `LEAVE`, in the last barrier of the backend (`CommBackendLCI::exit`), is not reported; the processes of the other launches can wait there. A process that has sent its `LEAVE` is told nothing more, so it also waits there if another process ends before sending its own.
- The coordinator sends the table of addresses to a process that joins with no time limit. If that process is stopped and the table does not fit in the socket's buffers, the coordinator waits, and the job aborts after 30 s.
- A `Cfuture` holds the number of the PE that created it (`src/futures.cpp`), which a rescale does not change. A program sets or waits for no future across a rescale that changes the processes.
