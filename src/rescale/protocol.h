// Wire protocol between a job and charm_coordinator (tools/coordinator), where
// processes started later wait until a rescale takes them into the job. Of the
// job, only process 0 is connected to it.
//
// Frame: [u32 totalLen][u32 kProtocolVersion << 16 | type][payload of
// totalLen - 4 bytes]. A type of another version is an unknown one. Every
// integer is a u32 in network byte order. Byte strings are [u32 len][bytes].
//
// Process 0 of the job, once at its start:
//   -> REGISTER_JOB { token, address, arguments }
//   <- REGISTER_JOB_REPLY {}
// Newcomer (a process started to join a running job):
//   -> QUERY_JOB { token }                          at its start, repeatedly
//   <- QUERY_JOB_REPLY { started, address, arguments }  of process 0; started
//      is 0 and the others empty before it has registered
//   -> REGISTER_NEWCOMER { token, address }
//   <- REGISTER_NEWCOMER_REPLY {}                   it waits from now on
//   <- INTEGRATE { nodeId, numNodes, table }        when a COMMIT names it
// Process 0:
//   -> QUERY_WAITING { token }
//   <- QUERY_WAITING_REPLY { count,
//      { id, address } of each waiting newcomer in registration order }
// Process 0, at a rescale that takes processes in:
//   -> COMMIT { numNodes, table, count, id... }
//   <- COMMIT_REPLY { done }
//      The i-th newcomer named gets node number numNodes - count + i. done is
//      0, and nothing has been sent, if one of them has gone or process 0
//      has; otherwise INTEGRATE has been written to each.
//
// The end of the job when one of its launches fails. Members are process 0, on
// a second connection (the first carries its requests), and each newcomer
// from the COMMIT that names it, on the connection it registered with:
//   -> WATCH { token }                              process 0
//   <- WATCH_REPLY {}
//   -> ABORT { text }                               a member that aborts
//   -> LEAVE {}                                     a member that exits, or
//                                                   that a rescale removes
//   <- JOB_ABORTED { text }                         to every other member,
//      once, after an ABORT, or when the connection of a member closes
//      without a LEAVE
//
// The coordinator does not look into address, arguments (the job's command
// line) and table (the network addresses
// of the processes of the job after the rescale).
//
// The job has ended when process 0's connection closes: waiting newcomers and
// later requests are refused. A request the coordinator refuses gets no reply:
// the coordinator closes that connection.
//
// token (a byte string) is chosen by whoever starts the coordinator and given
// to the job's processes; the launcher sets CHARM_COORDINATOR_TOKEN in both
// environments. A registration without it is refused, so a process outside
// the job (another user's, or another job's given a stale host and port)
// cannot register or be admitted. The token travels in the clear: it keeps out
// processes that do not know it, not an attacker who can read the traffic.

#ifndef RECONVERSE_RESCALE_PROTOCOL_H
#define RECONVERSE_RESCALE_PROTOCOL_H

#include <cstdint>

namespace cmi {
namespace coord {

enum MsgType : uint32_t {
  REGISTER_JOB = 1,
  REGISTER_JOB_REPLY = 2,
  REGISTER_NEWCOMER = 3,
  REGISTER_NEWCOMER_REPLY = 4,
  INTEGRATE = 5,
  COMMIT = 6,
  COMMIT_REPLY = 7,
  QUERY_WAITING = 8,
  QUERY_WAITING_REPLY = 9,
  WATCH = 10,
  WATCH_REPLY = 11,
  LEAVE = 12,
  ABORT = 13,
  JOB_ABORTED = 14,
  QUERY_JOB = 15,
  QUERY_JOB_REPLY = 16,
};

// Changes with every incompatible change of the messages.
constexpr uint32_t kProtocolVersion = 3;
constexpr uint32_t kHeaderBytes = 8;  // totalLen + type
// Larger frames are refused on both sides: a stray connection (a port scan,
// an HTTP request) would otherwise make the reader allocate gigabytes.
constexpr uint32_t kMaxFrameBytes = 64u << 20;
// A longer address is refused at registration. A table of addresses is bounded
// by kMaxFrameBytes alone: about 16,000 processes with 4 KiB each.
constexpr uint32_t kMaxAddressBytes = 4096;
// A token, non-empty, of at most this many bytes.
constexpr uint32_t kMaxTokenBytes = 256;
// A longer abort text is cut.
constexpr uint32_t kMaxTextBytes = 2048;

}  // namespace coord
}  // namespace cmi

#endif
