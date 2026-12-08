// The process side of the coordinator protocol (protocol.h). Header only;
// depends on wire.h alone.
//
// Every call blocks until its reply arrives and returns false if the
// connection fails or the reply is not the expected one. A process cannot
// recover its place in the job after that, so callers treat false as fatal.
// Waits that may last long by design: register_initial (until every initial
// process has registered) and await_integrate (until a rescale admits the
// newcomer). set_io_timeout (wire.h) bounds the others where wanted.

#ifndef RECONVERSE_RESCALE_COORD_CLIENT_H
#define RECONVERSE_RESCALE_COORD_CLIENT_H

#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "wire.h"

namespace cmi {
namespace coord {

// Connects over IPv4, retrying while the coordinator is not yet listening
// (processes may start before it). Returns the socket, or -1 if every
// attempt failed.
inline int connect_blocking(const char *host, int port, int retries = 50,
                            int retryUsec = 100 * 1000) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  char portStr[16];
  std::snprintf(portStr, sizeof(portStr), "%d", port);
  addrinfo *res = nullptr;
  if (getaddrinfo(host, portStr, &hints, &res) != 0) return -1;
  int fd = -1;
  for (int i = 0; i < retries && fd < 0; ++i) {
    if (i > 0) usleep(retryUsec);
    for (addrinfo *a = res; a && fd < 0; a = a->ai_next) {
      fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd < 0) continue;
      if (::connect(fd, a->ai_addr, a->ai_addrlen) != 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }
  freeaddrinfo(res);
  if (fd >= 0) configure_socket(fd);
  return fd;
}

struct ClusterView {
  uint32_t nodeId = 0;
  uint32_t epoch = 0;
  std::vector<Member> members;  // members[i].nodeId == i
};

namespace detail {
inline bool ids_are_compact(const std::vector<Member> &m) {
  for (size_t i = 0; i < m.size(); ++i)
    if (m[i].nodeId != i) return false;
  return true;
}

// nodeId, epoch, members: REGISTER_INITIAL_REPLY and INTEGRATE.
inline bool read_view(const Frame &f, ClusterView *out) {
  Reader r(f.payload);
  ClusterView v;
  v.nodeId = r.u32();
  v.epoch = r.u32();
  v.members = r.members();
  if (!r.done() || !ids_are_compact(v.members) ||
      v.nodeId >= v.members.size())
    return false;
  *out = std::move(v);
  return true;
}

// newNodeId, Delta: COMMIT_REPLY and RECONFIG.
inline bool read_delta_view(const Frame &f, uint32_t oldEpoch,
                            const std::vector<Member> &oldMembers,
                            ClusterView *out, Delta *delta) {
  Reader r(f.payload);
  uint32_t nodeId = r.u32();
  Delta d = r.delta();
  ClusterView v;
  if (!r.done() || d.epoch != oldEpoch + 1 ||
      !apply_member_delta(oldMembers, d, &v.members) ||
      nodeId >= v.members.size())
    return false;
  v.nodeId = nodeId;
  v.epoch = d.epoch;
  *out = std::move(v);
  if (delta) *delta = std::move(d);
  return true;
}
}  // namespace detail

// rank is the launcher's rank for this process; it becomes its nodeId.
inline bool register_initial(int fd, uint32_t rank, const void *addr,
                             uint32_t addrLen, ClusterView *out) {
  std::vector<uint8_t> p;
  put_u32(p, rank);
  put_bytes(p, addr, addrLen);
  if (!send_frame(fd, REGISTER_INITIAL, p)) return false;
  Frame f = read_frame(fd);
  return f.type == REGISTER_INITIAL_REPLY && detail::read_view(f, out) &&
         out->nodeId == rank;
}

// A newcomer registers in two steps. register_newcomer returns at once with
// the current membership (snapshot->nodeId is 0: none is assigned yet), so
// the newcomer can connect to its peers while it waits. await_integrate then
// blocks until a COMMIT admits it and returns the membership it joins, which
// may differ from the snapshot.
inline bool register_newcomer(int fd, const void *addr, uint32_t addrLen,
                              ClusterView *snapshot) {
  std::vector<uint8_t> p;
  put_bytes(p, addr, addrLen);
  if (!send_frame(fd, REGISTER_NEWCOMER, p)) return false;
  Frame f = read_frame(fd);
  if (f.type != REGISTER_NEWCOMER_REPLY) return false;
  Reader r(f.payload);
  ClusterView v;
  v.epoch = r.u32();
  v.members = r.members();
  if (!r.done() || !detail::ids_are_compact(v.members)) return false;
  *snapshot = std::move(v);
  return true;
}

inline bool await_integrate(int fd, ClusterView *out) {
  Frame f = read_frame(fd);
  return f.type == INTEGRATE && detail::read_view(f, out);
}

// How many newcomers are registered and waiting to be admitted.
inline bool query_pending(int fd, uint32_t *count) {
  if (!send_frame(fd, QUERY_PENDING, {})) return false;
  Frame f = read_frame(fd);
  if (f.type != QUERY_PENDING_REPLY) return false;
  Reader r(f.payload);
  uint32_t n = r.u32();
  if (!r.done()) return false;
  *count = n;
  return true;
}

// Commits a rescale: the members in kills (old ids) leave, and up to take
// waiting newcomers join (fewer if fewer are waiting). view is the caller's
// current membership. On success out is the new membership and, if delta is
// given, the change that produced it, as the survivors need it.
inline bool commit(int fd, const ClusterView &view,
                   const std::vector<uint32_t> &kills, uint32_t take,
                   ClusterView *out, Delta *delta = nullptr) {
  std::vector<uint8_t> p;
  put_u32(p, view.epoch);
  put_u32_vec(p, kills);
  put_u32(p, take);
  if (!send_frame(fd, COMMIT, p)) return false;
  Frame f = read_frame(fd);
  return f.type == COMMIT_REPLY &&
         detail::read_delta_view(f, view.epoch, view.members, out, delta);
}

// A member other than the initiator, after a COMMIT. Returns true with the
// new membership on RECONFIG (sent only by a coordinator run with
// --push-reconfig). Returns false with *gotDie set on DIE (this member was
// killed), and false with *gotDie clear on any failure.
inline bool await_reconfig_or_die(int fd, const ClusterView &view,
                                  ClusterView *out, bool *gotDie) {
  Frame f = read_frame(fd);
  *gotDie = f.type == DIE;
  return f.type == RECONFIG &&
         detail::read_delta_view(f, view.epoch, view.members, out, nullptr);
}

// Returns once every member of the current epoch has called it.
inline bool barrier(int fd, uint32_t epoch, uint32_t nodeId) {
  std::vector<uint8_t> p;
  put_u32(p, epoch);
  put_u32(p, nodeId);
  if (!send_frame(fd, BARRIER, p)) return false;
  return read_frame(fd).type == BARRIER_REPLY;
}

}  // namespace coord
}  // namespace cmi

#endif
