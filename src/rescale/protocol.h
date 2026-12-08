// Wire protocol between a job's processes and the shrink/expand coordinator
// (tools/coordinator). The coordinator holds the job's membership: one member
// per process, numbered 0..N-1, each with the communication address its peers
// connect to. A rescale commits a new membership in one step.
//
// Frame: [u32 totalLen][u32 type][payload of totalLen - 4 bytes]. Every
// integer is a u32 in network byte order. Byte strings are [u32 len][bytes].
//   Member: [u32 nodeId][bytes address]
//   Member list: [u32 count][Member]...
//   Delta: [u32 epoch][u32 count][u32 killedOldId]...[Member list: added]
//
// Initial process (its launcher rank is its nodeId):
//   -> REGISTER_INITIAL { nodeId, address }
//   <- REGISTER_INITIAL_REPLY { nodeId, epoch, members }
//      sent to every initial process once all --initial-size have registered.
// Newcomer (a process started to join a running job):
//   -> REGISTER_NEWCOMER { address }
//   <- REGISTER_NEWCOMER_REPLY { epoch, members }   the current membership,
//      at once, so the newcomer can connect to its peers while it waits
//   <- INTEGRATE { nodeId, epoch, members }         when a COMMIT admits it
// The member driving a rescale (node 0):
//   -> QUERY_PENDING
//   <- QUERY_PENDING_REPLY { count }                newcomers waiting
//   -> COMMIT { epoch, count, killedOldId..., take }
//   <- COMMIT_REPLY { newNodeId, Delta }
//      The coordinator then sends DIE {} to each killed member and, with
//      --push-reconfig, RECONFIG { newNodeId, Delta } to every other survivor.
//      Without it, the job delivers the delta to its survivors itself.
// Any member:
//   -> BARRIER { epoch, nodeId }
//   <- BARRIER_REPLY {}                             once every member is in
//
// The new membership after a COMMIT (apply_member_delta in wire.h): the old
// members minus the killed ones, renumbered 0..S-1 in old-id order, then the
// admitted newcomers as S..S+take-1 in registration order. The epoch goes up
// by one. A request the coordinator refuses (wrong epoch, unknown id, killing
// the initiator) gets no reply: the coordinator closes that connection.

#ifndef RECONVERSE_RESCALE_PROTOCOL_H
#define RECONVERSE_RESCALE_PROTOCOL_H

#include <cstdint>

namespace cmi {
namespace coord {

enum MsgType : uint32_t {
  REGISTER_INITIAL = 1,
  REGISTER_INITIAL_REPLY = 2,
  REGISTER_NEWCOMER = 3,
  INTEGRATE = 4,
  QUERY_PENDING = 5,
  QUERY_PENDING_REPLY = 6,
  COMMIT = 7,
  COMMIT_REPLY = 8,
  BARRIER = 9,
  BARRIER_REPLY = 10,
  RECONFIG = 11,
  DIE = 12,
  REGISTER_NEWCOMER_REPLY = 13,
};

constexpr uint32_t kHeaderBytes = 8;  // totalLen + type
// Larger frames are refused on both sides: a stray connection (a port scan,
// an HTTP request) would otherwise make the reader allocate gigabytes.
constexpr uint32_t kMaxFrameBytes = 64u << 20;

}  // namespace coord
}  // namespace cmi

#endif
