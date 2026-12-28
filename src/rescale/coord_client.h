// The process side of the coordinator protocol (protocol.h). Header only;
// depends on wire.h alone.
//
// Every call blocks until its reply arrives and returns false if the
// connection fails or the reply is not the expected one. A process cannot
// recover its place in the job after that, so callers treat false as fatal.
// Waits that may last long by design: register_initial (until every initial
// process has registered) and await_integrate (until a rescale admits the
// newcomer). set_io_timeout (wire.h) bounds the others; it stays on the
// socket, so it bounds every later wait too until it is reset.
//
// token is the job's coordinator token (protocol.h). A runtime takes it from
// the environment variable CHARM_COORDINATOR_TOKEN, which the launcher sets
// for the coordinator and for every process of the job.

#ifndef RECONVERSE_RESCALE_COORD_CLIENT_H
#define RECONVERSE_RESCALE_COORD_CLIENT_H

#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "wire.h"

namespace cmi {
namespace coord {

// Connects over IPv4. While the connection is refused (the coordinator is not
// listening yet; processes may start first) or interrupted by a signal it
// retries, up to retries times retryUsec in all: that is the caller's startup
// budget, not a protocol value. Any other failure returns -1 at once. Returns
// the socket, or -1 with errno from the last connect attempt.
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
  int err = 0;
  bool refused = true;
  for (int i = 0; i < retries && fd < 0 && refused; ++i) {
    if (i > 0) usleep(retryUsec);
    refused = false;
    for (addrinfo *a = res; a && fd < 0; a = a->ai_next) {
      fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd < 0) {
        err = errno;
        continue;
      }
      if (::connect(fd, a->ai_addr, a->ai_addrlen) != 0) {
        err = errno;
        if (err == ECONNREFUSED || err == EINTR) refused = true;
        ::close(fd);
        fd = -1;
      }
    }
  }
  freeaddrinfo(res);
  if (fd < 0) {
    errno = err;
    return -1;
  }
  configure_socket(fd);
  return fd;
}

struct ClusterView {
  uint32_t nodeId = 0;
  uint32_t epoch = 0;
  std::vector<Member> members;  // members[i].nodeId == i
};

namespace detail {
// nodeId, epoch, members: REGISTER_INITIAL_REPLY and INTEGRATE.
inline bool read_view(const Frame &f, ClusterView *out) {
  Reader r(f.payload);
  ClusterView v;
  v.nodeId = r.u32();
  v.epoch = r.u32();
  v.members = r.members();
  if (!r.done() || v.nodeId >= v.members.size()) return false;
  for (size_t i = 0; i < v.members.size(); ++i)
    if (v.members[i].nodeId != i) return false;
  *out = std::move(v);
  return true;
}
}  // namespace detail

// rank is the launcher's rank for this process; it becomes its nodeId.
inline bool register_initial(int fd, const std::string &token, uint32_t rank,
                             const void *addr, uint32_t addrLen,
                             ClusterView *out) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  put_u32(p, rank);
  put_bytes(p, addr, addrLen);
  if (!send_frame(fd, REGISTER_INITIAL, p)) return false;
  Frame f = read_frame(fd);
  return f.type == REGISTER_INITIAL_REPLY && detail::read_view(f, out) &&
         out->nodeId == rank;
}

// A newcomer registers in two steps. register_newcomer returns once the
// coordinator has queued it for admission; await_integrate then blocks until
// a COMMIT admits it and returns the membership it joins.
inline bool register_newcomer(int fd, const std::string &token,
                              const void *addr, uint32_t addrLen) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  put_bytes(p, addr, addrLen);
  if (!send_frame(fd, REGISTER_NEWCOMER, p)) return false;
  Frame f = read_frame(fd);
  return f.type == REGISTER_NEWCOMER_REPLY && f.payload.empty();
}

inline bool await_integrate(int fd, ClusterView *out) {
  Frame f = read_frame(fd);
  return f.type == INTEGRATE && detail::read_view(f, out);
}

// What QUERY_WAITING returns.
struct WaitingView {
  uint32_t numMembers = 0;  // 0 before every initial process has registered
  std::string member0;      // the address of member 0
  std::vector<std::string> addresses;  // waiting newcomers, first to join first
};

inline bool query_waiting(int fd, const std::string &token, WaitingView *out) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  if (!send_frame(fd, QUERY_WAITING, p)) return false;
  Frame f = read_frame(fd);
  if (f.type != QUERY_WAITING_REPLY) return false;
  Reader r(f.payload);
  WaitingView v;
  v.numMembers = r.u32();
  v.member0 = r.bytes();
  const uint32_t n = r.u32();
  for (uint32_t i = 0; i < n && r.ok(); ++i) v.addresses.push_back(r.bytes());
  if (!r.done()) return false;
  *out = std::move(v);
  return true;
}

// Commits a rescale: the members in kills (old ids) leave, and up to take
// waiting newcomers join (fewer if fewer are waiting; delta->added says how
// many did). view is the caller's current membership. On success out is the
// new membership and, if delta is given, the change that produced it, which
// the other survivors need (decode_delta in wire.h).
inline bool commit(int fd, const ClusterView &view,
                   const std::vector<uint32_t> &kills, uint32_t take,
                   ClusterView *out, Delta *delta = nullptr) {
  std::vector<uint8_t> p;
  put_u32(p, view.epoch);
  put_u32_vec(p, kills);
  put_u32(p, take);
  if (!send_frame(fd, COMMIT, p)) return false;
  Frame f = read_frame(fd);
  if (f.type != COMMIT_REPLY || f.payload.size() < 4) return false;
  Reader r(f.payload.data(), 4);
  ClusterView v;
  v.nodeId = r.u32();
  Delta d;
  if (!decode_delta(f.payload.data() + 4, f.payload.size() - 4, view.epoch,
                    view.members, &d, &v.members))
    return false;
  // The initiator survives, renumbered past the killed members below it.
  uint32_t expectId = view.nodeId;
  for (uint32_t k : d.killedOldIds)
    if (k < view.nodeId) --expectId;
  if (v.nodeId != expectId) return false;
  v.epoch = d.epoch;
  *out = std::move(v);
  if (delta) *delta = std::move(d);
  return true;
}

// A member being removed: true once DIE arrives.
inline bool await_die(int fd) { return read_frame(fd).type == DIE; }

}  // namespace coord
}  // namespace cmi

#endif
