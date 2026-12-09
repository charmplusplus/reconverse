// Encoding and socket I/O for the coordinator protocol (protocol.h). Header
// only, so that the coordinator and the processes of a job share it without a
// library. POSIX sockets; not built on Windows.

#ifndef RECONVERSE_RESCALE_WIRE_H
#define RECONVERSE_RESCALE_WIRE_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "protocol.h"

namespace cmi {
namespace coord {

struct Member {
  uint32_t nodeId = 0;
  std::string address;  // the communication backend's address, raw bytes
};

// A committed change, relative to the membership before it.
struct Delta {
  uint32_t epoch = 0;
  std::vector<uint32_t> killedOldIds;  // in the old numbering
  std::vector<Member> added;           // with their new nodeIds
};

inline void put_u32(std::vector<uint8_t> &buf, uint32_t v) {
  uint32_t be = htonl(v);
  const uint8_t *p = reinterpret_cast<const uint8_t *>(&be);
  buf.insert(buf.end(), p, p + 4);
}

inline void put_bytes(std::vector<uint8_t> &buf, const void *data, uint32_t n) {
  put_u32(buf, n);
  const uint8_t *p = static_cast<const uint8_t *>(data);
  buf.insert(buf.end(), p, p + n);
}

inline void put_members(std::vector<uint8_t> &buf,
                        const std::vector<Member> &m) {
  put_u32(buf, static_cast<uint32_t>(m.size()));
  for (const auto &x : m) {
    put_u32(buf, x.nodeId);
    put_bytes(buf, x.address.data(), static_cast<uint32_t>(x.address.size()));
  }
}

inline void put_u32_vec(std::vector<uint8_t> &buf,
                        const std::vector<uint32_t> &v) {
  put_u32(buf, static_cast<uint32_t>(v.size()));
  for (uint32_t x : v) put_u32(buf, x);
}

inline void put_delta(std::vector<uint8_t> &buf, const Delta &d) {
  put_u32(buf, d.epoch);
  put_u32_vec(buf, d.killedOldIds);
  put_members(buf, d.added);
}

// Decodes a payload. A read past the end sets ok to false and returns zero or
// empty values from then on, so a caller decodes a whole message and checks
// done() once.
class Reader {
 public:
  Reader(const uint8_t *p, size_t n) : p_(p), end_(p + n) {}
  explicit Reader(const std::vector<uint8_t> &v) : Reader(v.data(), v.size()) {}

  bool ok() const { return ok_; }
  // The whole payload was decoded and nothing is left over.
  bool done() const { return ok_ && p_ == end_; }

  uint32_t u32() {
    if (!ok_ || end_ - p_ < 4) {
      ok_ = false;
      return 0;
    }
    uint32_t v;
    memcpy(&v, p_, 4);
    p_ += 4;
    return ntohl(v);
  }

  std::string bytes() {
    uint32_t n = u32();
    if (!ok_ || static_cast<size_t>(end_ - p_) < n) {
      ok_ = false;
      return std::string();
    }
    std::string s(reinterpret_cast<const char *>(p_), n);
    p_ += n;
    return s;
  }

  // A count off the wire is not trusted for reserve(): each element read
  // consumes bytes or clears ok_, so a bogus count ends the loop early.
  std::vector<uint32_t> u32_vec() {
    uint32_t n = u32();
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < n && ok_; ++i) out.push_back(u32());
    return out;
  }

  std::vector<Member> members() {
    uint32_t n = u32();
    std::vector<Member> out;
    for (uint32_t i = 0; i < n && ok_; ++i) {
      Member m;
      m.nodeId = u32();
      m.address = bytes();
      out.push_back(std::move(m));
    }
    return out;
  }

  Delta delta() {
    Delta d;
    d.epoch = u32();
    d.killedOldIds = u32_vec();
    d.added = members();
    return d;
  }

 private:
  const uint8_t *p_;
  const uint8_t *end_;
  bool ok_ = true;
};

// The membership after a delta. oldMembers is in old-id order with
// oldMembers[i].nodeId == i. Survivors are renumbered 0..S-1 in old-id order
// and the added members follow as S, S+1, ... (the rule the coordinator
// applies in its COMMIT). Returns false if the delta does not fit oldMembers.
inline bool apply_member_delta(const std::vector<Member> &oldMembers,
                               const Delta &d, std::vector<Member> *out) {
  std::vector<uint8_t> killed(oldMembers.size(), 0);
  for (uint32_t k : d.killedOldIds) {
    if (k >= oldMembers.size() || killed[k]) return false;
    killed[k] = 1;
  }
  std::vector<Member> next;
  next.reserve(oldMembers.size() + d.added.size());
  uint32_t nextId = 0;
  for (size_t i = 0; i < oldMembers.size(); ++i) {
    if (oldMembers[i].nodeId != i) return false;
    if (!killed[i]) next.push_back({nextId++, oldMembers[i].address});
  }
  for (const auto &m : d.added) {
    if (m.nodeId != nextId++) return false;
    next.push_back(m);
  }
  *out = std::move(next);
  return true;
}

// Decodes a Delta payload (n bytes at p, nothing else in it) and applies it
// to the membership of oldEpoch. Fails unless the payload is well formed, its
// epoch is oldEpoch + 1 and it fits oldMembers. For a survivor that receives
// the delta from another process rather than from the coordinator.
inline bool decode_delta(const uint8_t *p, size_t n, uint32_t oldEpoch,
                         const std::vector<Member> &oldMembers, Delta *delta,
                         std::vector<Member> *members) {
  Reader r(p, n);
  Delta d = r.delta();
  if (!r.done() || d.epoch != oldEpoch + 1 ||
      !apply_member_delta(oldMembers, d, members))
    return false;
  *delta = std::move(d);
  return true;
}

// Options every coordinator connection gets, on both ends: no Nagle delay
// (each exchange is a small request and a small reply, which Nagle plus
// delayed ACK would hold for tens of milliseconds), no SIGPIPE when the peer
// has gone, and not inherited by a child process (which would keep the
// connection open after this process exits).
inline void configure_socket(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  int flags = fcntl(fd, F_GETFD);
  if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

// Bounds every later blocking send and receive on fd (the setting stays on
// the socket); one that waits longer fails as a closed connection would. 0
// waits forever, the default for a new socket.
inline void set_io_timeout(int fd, double seconds) {
  timeval tv;
  tv.tv_sec = static_cast<time_t>(seconds);
  tv.tv_usec = static_cast<suseconds_t>((seconds - tv.tv_sec) * 1e6);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

using Deadline = std::chrono::steady_clock::time_point;

namespace detail {
// Waits until fd is readable or the deadline passes (*timedOut is set).
inline bool wait_readable(int fd, Deadline deadline, bool *timedOut) {
  for (;;) {
    auto left = deadline - std::chrono::steady_clock::now();
    if (left <= Deadline::duration::zero()) {
      *timedOut = true;
      return false;
    }
    // The time left in whole milliseconds, rounded up.
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        left + std::chrono::milliseconds(1) - Deadline::duration(1));
    pollfd p = {fd, POLLIN, 0};
    int r = ::poll(&p, 1, static_cast<int>(ms.count()));
    if (r > 0) return true;
    if (r == 0) {
      *timedOut = true;
      return false;
    }
    if (errno != EINTR) return false;
  }
}
}  // namespace detail

// Reads exactly n bytes; false on end of file, error or timeout. With a
// deadline, each receive waits only for the time left until it, so the
// deadline bounds the whole read however the bytes trickle in.
inline bool read_exact(int fd, void *buf, size_t n,
                       const Deadline *deadline = nullptr,
                       bool *timedOut = nullptr) {
  bool late = false;
  uint8_t *p = static_cast<uint8_t *>(buf);
  while (n > 0) {
    if (deadline && !detail::wait_readable(fd, *deadline, &late)) {
      if (timedOut) *timedOut = late;
      return false;
    }
    ssize_t r = ::recv(fd, p, n, 0);
    if (r == 0) return false;
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

inline bool write_all(int fd, const void *buf, size_t n) {
#ifdef MSG_NOSIGNAL
  const int flags = MSG_NOSIGNAL;
#else
  const int flags = 0;
#endif
  const uint8_t *p = static_cast<const uint8_t *>(buf);
  while (n > 0) {
    ssize_t w = ::send(fd, p, n, flags);
    if (w < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

// type 0 means the connection closed, failed, timed out or sent a frame
// larger than kMaxFrameBytes.
struct Frame {
  uint32_t type = 0;
  std::vector<uint8_t> payload;
};

// Reads one frame. timeoutSec > 0 bounds the whole frame, and *timedOut (if
// given) says whether that is why it failed; 0 waits as long as it takes.
inline Frame read_frame(int fd, double timeoutSec = 0,
                        bool *timedOut = nullptr) {
  Frame f;
  if (timedOut) *timedOut = false;
  Deadline deadline =
      std::chrono::steady_clock::now() +
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(timeoutSec));
  const Deadline *dl = timeoutSec > 0 ? &deadline : nullptr;
  uint32_t hdr[2];
  if (!read_exact(fd, hdr, sizeof(hdr), dl, timedOut)) return f;
  uint32_t totalLen = ntohl(hdr[0]);
  uint32_t type = ntohl(hdr[1]);
  if (totalLen < 4 || totalLen - 4 > kMaxFrameBytes) return f;
  f.payload.resize(totalLen - 4);
  if (!f.payload.empty() &&
      !read_exact(fd, f.payload.data(), f.payload.size(), dl, timedOut)) {
    f.payload.clear();
    return f;
  }
  f.type = type;
  return f;
}

inline bool send_frame(int fd, uint32_t type,
                       const std::vector<uint8_t> &payload) {
  if (payload.size() > kMaxFrameBytes) return false;
  std::vector<uint8_t> buf;
  buf.reserve(kHeaderBytes + payload.size());
  put_u32(buf, static_cast<uint32_t>(4 + payload.size()));
  put_u32(buf, type);
  buf.insert(buf.end(), payload.begin(), payload.end());
  return write_all(fd, buf.data(), buf.size());
}

}  // namespace coord
}  // namespace cmi

#endif
