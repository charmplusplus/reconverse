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
//   -> REGISTER_INITIAL { token, nodeId, address }
//   <- REGISTER_INITIAL_REPLY { nodeId, epoch, members }
//      sent to every initial process once all --initial-size have registered.
// Newcomer (a process started to join a running job):
//   -> REGISTER_NEWCOMER { token, address }
//   <- REGISTER_NEWCOMER_REPLY {}                   it is queued for admission
//   <- INTEGRATE { nodeId, epoch, members }         when a COMMIT admits it
// The member driving a rescale (node 0):
//   -> COMMIT { epoch, count, killedOldId..., take }
//   <- COMMIT_REPLY { newNodeId, Delta }
//      Before this reply the coordinator writes INTEGRATE to each admitted
//      newcomer and DIE {} to each killed member. The job delivers the Delta
//      to its other survivors itself.
//
// A member, or a process that may register as a newcomer:
//   -> QUERY_WAITING { token }
//   <- QUERY_WAITING_REPLY { number of members, address of member 0, count,
//      address of each waiting newcomer in registration order }
//      0 members and an empty address before the job has started.
//
// When the last member's connection has closed, the job has ended: waiting
// newcomers and later requests are refused.
//
// The new membership after a COMMIT (apply_member_delta in wire.h): the old
// members minus the killed ones, renumbered 0..S-1 in old-id order, then up
// to take waiting newcomers as S..S+k-1 in registration order. The epoch goes
// up by one. A request the coordinator refuses (wrong token, wrong epoch,
// unknown id, killing the initiator) gets no reply: the coordinator closes
// that connection.
//
// token (a byte string) is chosen by whoever starts the coordinator and given
// to the job's processes; the launcher sets CHARM_COORDINATOR_TOKEN in both
// environments. A registration without it is refused, so a process outside
// the job (another user's, or another job's given a stale host and port)
// cannot take a rank or be admitted. A COMMIT is accepted only on a member's
// connection. The token travels in the clear: it keeps out processes that
// do not know it, not an attacker who can read the job's traffic.

#ifndef RECONVERSE_RESCALE_PROTOCOL_H
#define RECONVERSE_RESCALE_PROTOCOL_H

#include <cstdint>

namespace cmi {
namespace coord {

enum MsgType : uint32_t {
  REGISTER_INITIAL = 1,
  REGISTER_INITIAL_REPLY = 2,
  REGISTER_NEWCOMER = 3,
  REGISTER_NEWCOMER_REPLY = 4,
  INTEGRATE = 5,
  COMMIT = 6,
  COMMIT_REPLY = 7,
  DIE = 8,
  QUERY_WAITING = 9,
  QUERY_WAITING_REPLY = 10,
};

constexpr uint32_t kHeaderBytes = 8;  // totalLen + type
// Larger frames are refused on both sides: a stray connection (a port scan,
// an HTTP request) would otherwise make the reader allocate gigabytes.
constexpr uint32_t kMaxFrameBytes = 64u << 20;
// A longer address is refused at registration. This bounds what one member
// adds to a membership reply; it does not bound the reply, which carries every
// member's address: REGISTER_INITIAL_REPLY and INTEGRATE exceed
// kMaxFrameBytes above about kMaxFrameBytes / (8 + address bytes) members
// (16,000 with 4 KiB addresses), and the coordinator then reports the
// oversize frame on stderr and closes the recipient.
constexpr uint32_t kMaxAddressBytes = 4096;
// A token, non-empty, of at most this many bytes.
constexpr uint32_t kMaxTokenBytes = 256;

}  // namespace coord
}  // namespace cmi

#endif
