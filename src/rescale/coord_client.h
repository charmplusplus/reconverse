// The process side of the coordinator protocol (protocol.h). Header only;
// depends on wire.h alone.
//
// Every call blocks until its reply arrives and returns false if the
// connection fails or the reply is not the expected one. await_integrate may
// wait long by design, until a rescale admits the newcomer; set_io_timeout
// (wire.h) bounds the others, and every later wait on the socket too.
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

// Process 0 of the job registers.
inline bool register_job(int fd, const std::string &token, const void *addr,
                         uint32_t addrLen, const std::string &arguments) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  put_bytes(p, addr, addrLen);
  put_bytes(p, arguments.data(), static_cast<uint32_t>(arguments.size()));
  if (!send_frame(fd, REGISTER_JOB, p)) return false;
  Frame f = read_frame(fd);
  return f.type == REGISTER_JOB_REPLY && f.payload.empty();
}

// What QUERY_JOB returns: process 0's address and the job's arguments, once it
// has registered.
struct JobView {
  bool started = false;
  std::string address;
  std::string arguments;
};

inline bool query_job(int fd, const std::string &token, JobView *out) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  if (!send_frame(fd, QUERY_JOB, p)) return false;
  Frame f = read_frame(fd);
  if (f.type != QUERY_JOB_REPLY) return false;
  Reader r(f.payload);
  JobView v;
  v.started = r.u32() != 0;
  v.address = r.bytes();
  v.arguments = r.bytes();
  if (!r.done()) return false;
  *out = std::move(v);
  return true;
}

// A newcomer registers in two steps. register_newcomer returns once the
// coordinator has queued it for admission; await_integrate then blocks until
// a COMMIT admits it, and returns its place in the job.
inline bool register_newcomer(int fd, const std::string &token,
                              const void *addr, uint32_t addrLen) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  put_bytes(p, addr, addrLen);
  if (!send_frame(fd, REGISTER_NEWCOMER, p)) return false;
  Frame f = read_frame(fd);
  return f.type == REGISTER_NEWCOMER_REPLY && f.payload.empty();
}

inline bool await_integrate(int fd, uint32_t *nodeId, uint32_t *numNodes,
                            std::string *table) {
  Frame f = read_frame(fd);
  if (f.type != INTEGRATE) return false;
  Reader r(f.payload);
  *nodeId = r.u32();
  *numNodes = r.u32();
  *table = r.bytes();
  return r.done() && *nodeId < *numNodes;
}

// What QUERY_WAITING returns.
struct Waiting {
  uint32_t id;
  std::string address;
};
struct WaitingView {
  std::vector<Waiting> waiting;  // first to register first
};

inline bool query_waiting(int fd, const std::string &token, WaitingView *out) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  if (!send_frame(fd, QUERY_WAITING, p)) return false;
  Frame f = read_frame(fd);
  if (f.type != QUERY_WAITING_REPLY) return false;
  Reader r(f.payload);
  WaitingView v;
  const uint32_t n = r.u32();
  for (uint32_t i = 0; i < n && r.ok(); ++i) {
    const uint32_t id = r.u32();
    v.waiting.push_back({id, r.bytes()});
  }
  if (!r.done()) return false;
  *out = std::move(v);
  return true;
}

// Process 0: admits the newcomers ids as the last of numNodes processes, whose
// network addresses are in table. False also if one of them has gone; then
// none is admitted.
inline bool commit(int fd, uint32_t numNodes, const void *table,
                   uint32_t tableLen, const std::vector<uint32_t> &ids) {
  std::vector<uint8_t> p;
  put_u32(p, numNodes);
  put_bytes(p, table, tableLen);
  put_u32_vec(p, ids);
  if (!send_frame(fd, COMMIT, p)) return false;
  Frame f = read_frame(fd);
  Reader r(f.payload);
  return f.type == COMMIT_REPLY && r.u32() == 1 && r.done();
}

// Process 0, on a connection of its own: a member of the job from now on.
inline bool watch(int fd, const std::string &token) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  return send_frame(fd, WATCH, p) && read_frame(fd).type == WATCH_REPLY;
}

// A member that exits or is removed.
inline bool leave(int fd) { return send_frame(fd, LEAVE, {}); }

// A member that aborts. Does not wait: a frame that does not fit in the
// socket's buffer is not sent. Allocates nothing.
inline void report_abort(int fd, const char *text) {
  const uint32_t n = static_cast<uint32_t>(strnlen(text, kMaxTextBytes));
  const uint32_t head[3] = {htonl(4 + 4 + n),
                            htonl(ABORT ^ (kProtocolVersion << 16)), htonl(n)};
  char f[sizeof(head) + kMaxTextBytes];
  memcpy(f, head, sizeof(head));
  memcpy(f + sizeof(head), text, n);
#ifdef MSG_NOSIGNAL
  const int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
  const int flags = MSG_DONTWAIT;
#endif
  (void)!::send(fd, f, sizeof(head) + n, flags);
}

// Blocks until another member has aborted or ended (true), or the connection
// has closed (false).
inline bool await_job_aborted(int fd, std::string *text) {
  Frame f = read_frame(fd);
  if (f.type != JOB_ABORTED) return false;
  Reader r(f.payload);
  *text = r.bytes();
  return r.done();
}

}  // namespace coord
}  // namespace cmi

#endif
