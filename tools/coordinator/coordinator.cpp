// charm_coordinator: holds the membership of a job that can shrink and expand
// while it runs, and commits each change (src/rescale/protocol.h).
//
// One thread, poll() over one TCP connection per process. It depends on
// nothing but the protocol headers.
//
// Usage: CHARM_COORDINATOR_TOKEN=T charm_coordinator --port P --initial-size N
//                          [--io-timeout S] [--verbose]
// --port 0 takes a port the OS chooses; the "listening on port" line names it.
// The job's processes must be given the same token (protocol.h).

#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "rescale/wire.h"

using namespace cmi::coord;

namespace {

bool g_verbose = false;

#define LOG(...)                                \
  do {                                          \
    if (g_verbose) {                            \
      fprintf(stderr, "[coord] " __VA_ARGS__);  \
      fputc('\n', stderr);                      \
      fflush(stderr);                           \
    }                                           \
  } while (0)

struct Client {
  bool isMember = false;  // nodeId is valid in the current epoch
  bool isPending = false;  // a newcomer not yet admitted
  uint32_t nodeId = 0;
  std::string address;
};

// Every process holds a connection, so the coordinator needs a descriptor per
// member plus a few. Raises the soft limit to the hard one; exits if that is
// still too few for the initial members.
void ensureFdLimit(uint32_t initialSize) {
  rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
  rlim_t cap = rl.rlim_max;
#ifdef __APPLE__
  // macOS caps every process at this whatever the limits say, and some
  // versions refuse a larger request.
  int perProc = 0;
  size_t len = sizeof(perProc);
  if (sysctlbyname("kern.maxfilesperproc", &perProc, &len, nullptr, 0) == 0 &&
      perProc > 0 && static_cast<rlim_t>(perProc) < cap)
    cap = static_cast<rlim_t>(perProc);
#endif
  if (cap > rl.rlim_cur) {
    rl.rlim_cur = cap;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) getrlimit(RLIMIT_NOFILE, &rl);
  }
  const rlim_t limit = rl.rlim_cur < cap ? rl.rlim_cur : cap;
  const rlim_t need = static_cast<rlim_t>(initialSize) + 16;
  if (limit < need) {
    fprintf(stderr,
            "[coord] --initial-size %u needs %llu open files; the limit is "
            "%llu\n",
            initialSize, static_cast<unsigned long long>(need),
            static_cast<unsigned long long>(limit));
    exit(1);
  }
}

class Coordinator {
 public:
  Coordinator(int port, uint32_t initialSize, double ioTimeout,
              std::string token)
      : port_(port),
        initialSize_(initialSize),
        ioTimeout_(ioTimeout),
        token_(std::move(token)) {}

  void run() {
    startListening();
    for (;;) {
      std::vector<pollfd> pfds;
      // A parked listener is not polled.
      pfds.push_back({listenFd_,
                      static_cast<short>(listenerParked_ ? 0 : POLLIN), 0});
      for (auto &kv : clients_) pfds.push_back({kv.first, POLLIN, 0});

      // While parked, wakes every second to try to reopen the spare.
      int n = ::poll(pfds.data(), pfds.size(), listenerParked_ ? 1000 : -1);
      if (n < 0) {
        if (errno == EINTR) continue;
        die("poll");
      }
      if (listenerParked_) openSpare();
      for (size_t i = 1; i < pfds.size(); ++i) {
        // A handler may have closed a later fd of this round.
        if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) &&
            clients_.count(pfds[i].fd))
          handleClient(pfds[i].fd);
      }
      // After the handlers, so that no fd number closed in this round is
      // reused within it.
      if (pfds[0].revents & POLLIN) acceptAll();
    }
  }

 private:
  int port_;
  uint32_t initialSize_;
  double ioTimeout_;
  std::string token_;
  int spareFd_ = -1;  // a descriptor on /dev/null, closed to refuse a connection
  bool fdsReported_ = false;  // the out-of-descriptors line was printed
  bool listenerParked_ = false;  // the listener is not polled
  int listenFd_ = -1;
  uint32_t epoch_ = 0;
  bool initialDone_ = false;  // every initial process has registered
  bool jobEnded_ = false;     // ... and every member's connection has closed

  std::unordered_map<int, Client> clients_;  // fd -> state
  std::unordered_map<uint32_t, int> memberFd_;  // nodeId -> fd
  std::vector<Member> members_;  // members_[i].nodeId == i
  std::deque<int> pendingFds_;  // newcomers in registration order

  [[noreturn]] static void die(const char *msg) {
    perror(msg);
    exit(1);
  }

  void startListening() {
    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) die("socket");
    int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port_));
    if (::bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
      die("bind");
    if (::listen(listenFd_, SOMAXCONN) < 0) die("listen");
    // Non-blocking, so that acceptAll stops when the queue is empty and a
    // connection reset while queued does not block it.
    int fl = fcntl(listenFd_, F_GETFL);
    if (fl < 0 || fcntl(listenFd_, F_SETFL, fl | O_NONBLOCK) < 0) die("fcntl");
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr *>(&addr), &len) < 0)
      die("getsockname");
    openSpare();
    fprintf(stderr, "[coord] listening on port %d, expecting %u initial ranks\n",
            ntohs(addr.sin_port), initialSize_);
    fflush(stderr);
  }

  // accept() failed for this connection only; the next one may succeed.
  // Linux also returns errors already pending on the new connection.
  static bool pendingNetworkError(int e) {
    switch (e) {
      case EINTR: case ECONNABORTED: case ENETDOWN: case EPROTO:
      case ENOPROTOOPT: case EHOSTDOWN: case EHOSTUNREACH: case EOPNOTSUPP:
      case ENETUNREACH:
#ifdef ENONET
      case ENONET:
#endif
        return true;
      default: return false;
    }
  }

  // Opens the spare descriptor if it is closed and a descriptor is free, and
  // unparks the listener when it does.
  void openSpare() {
    if (spareFd_ >= 0) return;
    spareFd_ = ::open("/dev/null", O_RDONLY);
    if (spareFd_ >= 0) {
      fcntl(spareFd_, F_SETFD, FD_CLOEXEC);
      listenerParked_ = false;
    }
  }

  // Closes the spare, accepts one queued connection and closes it, then reopens
  // the spare. Returns false if no connection was queued. The spare must be
  // open. See doc/internals/coordinator.md, "Out of file descriptors".
  bool refuseForLackOfFds() {
    ::close(spareFd_);
    spareFd_ = -1;
    int fd = ::accept(listenFd_, nullptr, nullptr);
    int err = errno;
    if (fd >= 0) ::close(fd);
    openSpare();
    return fd >= 0 || (err != EAGAIN && err != EWOULDBLOCK);
  }

  void acceptAll() {
    openSpare();
    for (;;) {
      int fd = ::accept(listenFd_, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        if (pendingNetworkError(errno)) continue;
        if (errno == EMFILE || errno == ENFILE) {
          if (!fdsReported_)
            fprintf(stderr, "[coord] out of file descriptors (%zu clients): "
                    "refusing new connections until some close\n",
                    clients_.size());
          fdsReported_ = true;
          // No spare: park the listener; the connection stays queued.
          if (spareFd_ < 0) {
            listenerParked_ = true;
            return;
          }
          if (refuseForLackOfFds()) continue;
          return;
        }
        die("accept");
      }
      // macOS and the BSDs pass the listener's O_NONBLOCK on to the accepted
      // socket; reads and writes on it must block.
      int fl = fcntl(fd, F_GETFL);
      if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
      configure_socket(fd);
      clients_[fd] = Client{};
      LOG("accept fd=%d", fd);
    }
  }

  // Closing a member's connection does not change the membership; only a
  // COMMIT does.
  void closeClient(int fd) {
    LOG("close fd=%d", fd);
    auto it = clients_.find(fd);
    if (it != clients_.end()) {
      const bool wasMember = it->second.isMember;
      if (wasMember) memberFd_.erase(it->second.nodeId);
      if (it->second.isPending) {
        auto pit = std::find(pendingFds_.begin(), pendingFds_.end(), fd);
        if (pit != pendingFds_.end()) pendingFds_.erase(pit);
      }
      clients_.erase(it);
      if (wasMember && initialDone_ && memberFd_.empty()) {
        jobEnded_ = true;
        LOG("the job has ended (%zu newcomers waiting)", pendingFds_.size());
        while (!pendingFds_.empty()) closeClient(pendingFds_.front());
      }
    }
    ::close(fd);
    fdsReported_ = false;
    listenerParked_ = false;
    openSpare();
  }

  void refuse(int fd, const std::string &why) {
    fprintf(stderr, "[coord] fd=%d: %s; closing it\n", fd, why.c_str());
    closeClient(fd);
  }

  // poll() says only that a frame has started. The rest must arrive within
  // --io-timeout, however it trickles in, since every other client waits
  // meanwhile; that bounds the stall one slow client causes. A member has
  // shown the token, and its frames are not bounded: closing its connection
  // would take it for gone. Sends are not bounded: each goes to a process that
  // is waiting for it.
  void handleClient(int fd) {
    bool timedOut = false;
    Frame f = read_frame(fd, clients_[fd].isMember ? 0 : ioTimeout_, &timedOut);
    if (f.type == 0) {
      if (timedOut)
        refuse(fd, "frame not complete within --io-timeout");
      else
        closeClient(fd);
      return;
    }
    Reader r(f.payload);
    switch (f.type) {
      case REGISTER_INITIAL: handleRegisterInitial(fd, r); break;
      case REGISTER_NEWCOMER: handleRegisterNewcomer(fd, r); break;
      case COMMIT: handleCommit(fd, r); break;
      case QUERY_WAITING: handleQueryWaiting(fd, r); break;
      default: refuse(fd, "unknown message type"); break;
    }
  }

  void send(int fd, uint32_t type, const std::vector<uint8_t> &payload) {
    if (payload.size() > kMaxFrameBytes) {
      auto it = clients_.find(fd);
      bool member = it != clients_.end() && it->second.isMember;
      fprintf(stderr,
              "[coord] fd=%d (%s %u): message type %u of %zu bytes exceeds "
              "kMaxFrameBytes (%u); closing it\n",
              fd, member ? "nodeId" : "not a member", member ? it->second.nodeId : 0,
              type, payload.size(), kMaxFrameBytes);
      closeClient(fd);
      return;
    }
    if (!send_frame(fd, type, payload)) closeClient(fd);
  }

  // Sends { nodeId, epoch, members } to each fd, with fds[i] as node ids[i].
  // The member list is encoded once; only the leading nodeId differs.
  void sendView(uint32_t type, const std::vector<int> &fds,
                const std::vector<uint32_t> &ids) {
    std::vector<uint8_t> buf;
    put_u32(buf, 0);
    put_u32(buf, epoch_);
    put_members(buf, members_);
    if (buf.size() > kMaxFrameBytes) {
      fprintf(stderr,
              "[coord] message type %u with %zu members is %zu bytes, over "
              "kMaxFrameBytes (%u); closing its %zu recipients\n",
              type, members_.size(), buf.size(), kMaxFrameBytes, fds.size());
      for (int fd : fds) closeClient(fd);
      return;
    }
    for (size_t i = 0; i < fds.size(); ++i) {
      uint32_t be = htonl(ids[i]);
      memcpy(buf.data(), &be, 4);
      send(fds[i], type, buf);
    }
  }

  void handleRegisterInitial(int fd, Reader &r) {
    std::string token = r.bytes();
    uint32_t nodeId = r.u32();
    std::string address = r.bytes();
    Client &c = clients_[fd];
    if (!r.done()) return refuse(fd, "malformed REGISTER_INITIAL");
    if (token != token_) return refuse(fd, "REGISTER_INITIAL with a wrong token");
    if (initialDone_) return refuse(fd, "REGISTER_INITIAL after the job started");
    if (nodeId >= initialSize_)
      return refuse(fd, "REGISTER_INITIAL nodeId beyond --initial-size");
    if (memberFd_.count(nodeId) || c.isMember || c.isPending)
      return refuse(fd, "REGISTER_INITIAL repeated");
    if (address.size() > kMaxAddressBytes)
      return refuse(fd, "REGISTER_INITIAL address longer than kMaxAddressBytes");
    c.address = std::move(address);
    c.nodeId = nodeId;
    c.isMember = true;
    memberFd_[nodeId] = fd;
    members_.resize(initialSize_);
    members_[nodeId] = {nodeId, c.address};
    LOG("REGISTER_INITIAL fd=%d nodeId=%u (have %zu/%u)", fd, nodeId,
        memberFd_.size(), initialSize_);

    if (memberFd_.size() == initialSize_) {
      initialDone_ = true;
      fprintf(stderr, "[coord] all %u initial ranks have registered\n",
              initialSize_);
      std::vector<int> fds;
      std::vector<uint32_t> ids;
      for (const auto &m : members_) {
        fds.push_back(memberFd_[m.nodeId]);
        ids.push_back(m.nodeId);
      }
      sendView(REGISTER_INITIAL_REPLY, fds, ids);
    }
  }

  void handleRegisterNewcomer(int fd, Reader &r) {
    std::string token = r.bytes();
    std::string address = r.bytes();
    Client &c = clients_[fd];
    if (!r.done()) return refuse(fd, "malformed REGISTER_NEWCOMER");
    if (token != token_) return refuse(fd, "REGISTER_NEWCOMER with a wrong token");
    if (jobEnded_) return refuse(fd, "REGISTER_NEWCOMER after the job ended");
    if (c.isMember || c.isPending) return refuse(fd, "REGISTER_NEWCOMER repeated");
    if (address.size() > kMaxAddressBytes)
      return refuse(fd, "REGISTER_NEWCOMER address longer than kMaxAddressBytes");
    c.address = std::move(address);
    c.isPending = true;
    pendingFds_.push_back(fd);
    LOG("REGISTER_NEWCOMER fd=%d (%zu waiting)", fd, pendingFds_.size());
    send(fd, REGISTER_NEWCOMER_REPLY, {});
  }

  // Whether a waiting newcomer's connection is still open. This catches a
  // newcomer that exited after registering but whose close this loop has not
  // handled yet. It narrows the window and does not close it: a newcomer that
  // dies after this check is still admitted, and the job has to detect that.
  static bool stillOpen(int fd) {
    char b;
    ssize_t n = ::recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                               errno == EINTR));
  }

  void handleQueryWaiting(int fd, Reader &r) {
    std::string token = r.bytes();
    if (!r.done()) return refuse(fd, "malformed QUERY_WAITING");
    if (token != token_) return refuse(fd, "QUERY_WAITING with a wrong token");
    if (jobEnded_) return refuse(fd, "QUERY_WAITING after the job ended");
    const std::deque<int> waiting = pendingFds_;
    for (int w : waiting)
      if (!stillOpen(w)) closeClient(w);
    std::vector<uint8_t> buf;
    put_u32(buf, initialDone_ ? static_cast<uint32_t>(members_.size()) : 0);
    const std::string first = initialDone_ ? members_[0].address : std::string();
    put_bytes(buf, first.data(), static_cast<uint32_t>(first.size()));
    put_u32(buf, static_cast<uint32_t>(pendingFds_.size()));
    for (int w : pendingFds_) {
      const std::string &a = clients_[w].address;
      put_bytes(buf, a.data(), static_cast<uint32_t>(a.size()));
    }
    send(fd, QUERY_WAITING_REPLY, buf);
  }

  void handleCommit(int fd, Reader &r) {
    uint32_t reqEpoch = r.u32();
    std::vector<uint32_t> kills = r.u32_vec();
    uint32_t take = r.u32();
    if (!r.done()) return refuse(fd, "malformed COMMIT");
    LOG("COMMIT epoch=%u kills=%zu take=%u (%zu waiting)", reqEpoch,
        kills.size(), take, pendingFds_.size());

    const Client &init = clients_[fd];
    if (!initialDone_ || !init.isMember)
      return refuse(fd, "COMMIT from a process that is not a member");
    if (reqEpoch != epoch_) return refuse(fd, "COMMIT for another epoch");
    // It may have given up while this coordinator was stopped.
    if (!stillOpen(fd)) return refuse(fd, "COMMIT from a member that has gone");
    std::set<uint32_t> killSet;
    for (uint32_t k : kills) {
      if (k >= members_.size() || !killSet.insert(k).second)
        return refuse(fd, "COMMIT kills an unknown or repeated nodeId");
    }
    if (killSet.count(init.nodeId))
      return refuse(fd, "COMMIT kills its own initiator");

    std::vector<int> survivorFds;
    for (const auto &m : members_) {
      if (killSet.count(m.nodeId)) continue;
      auto it = memberFd_.find(m.nodeId);
      if (it == memberFd_.end())
        return refuse(fd, "COMMIT keeps a member whose connection closed (nodeId " +
                              std::to_string(m.nodeId) + ")");
      survivorFds.push_back(it->second);
    }
    std::vector<int> killedFds;
    for (uint32_t k : killSet) {
      auto it = memberFd_.find(k);
      if (it != memberFd_.end()) killedFds.push_back(it->second);
    }

    // Admit newcomers in registration order, skipping any that have gone.
    std::vector<int> admittedFds;
    std::vector<int> goneFds;
    while (admittedFds.size() < take && !pendingFds_.empty()) {
      int nfd = pendingFds_.front();
      pendingFds_.pop_front();
      clients_[nfd].isPending = false;
      (stillOpen(nfd) ? admittedFds : goneFds).push_back(nfd);
    }
    for (int g : goneFds) closeClient(g);

    // The new membership: survivors renumbered in old-id order, then the
    // admitted newcomers.
    Delta delta;
    delta.epoch = ++epoch_;
    delta.killedOldIds.assign(killSet.begin(), killSet.end());
    for (auto &kv : clients_) kv.second.isMember = false;
    memberFd_.clear();
    std::vector<Member> next;
    std::vector<int> nextFds = survivorFds;
    nextFds.insert(nextFds.end(), admittedFds.begin(), admittedFds.end());
    for (size_t i = 0; i < nextFds.size(); ++i) {
      Client &c = clients_[nextFds[i]];
      c.isMember = true;
      c.nodeId = static_cast<uint32_t>(i);
      memberFd_[c.nodeId] = nextFds[i];
      next.push_back({c.nodeId, c.address});
      if (i >= survivorFds.size()) delta.added.push_back(next.back());
    }
    members_ = std::move(next);
    const uint32_t initiatorId = clients_[fd].nodeId;

    std::vector<uint32_t> admittedIds;
    for (int nfd : admittedFds) admittedIds.push_back(clients_[nfd].nodeId);
    sendView(INTEGRATE, admittedFds, admittedIds);
    // Each killed process closes its own end when it exits.
    for (int kfd : killedFds) send(kfd, DIE, {});

    std::vector<uint8_t> buf;
    put_u32(buf, initiatorId);
    put_delta(buf, delta);
    LOG("COMMIT done: epoch %u, %zu members, %zu left, %zu joined", epoch_,
        members_.size(), delta.killedOldIds.size(), admittedFds.size());
    send(fd, COMMIT_REPLY, buf);
  }
};

void usage() {
  fprintf(stderr,
          "Usage: CHARM_COORDINATOR_TOKEN=T charm_coordinator --port P\n"
          "           --initial-size N [--io-timeout S] [--verbose]\n"
          "  --port P          TCP port; 0 lets the OS choose (it is printed)\n"
          "  --initial-size N  number of processes the job starts with\n"
          "  --io-timeout S    drop a client whose frame is not complete S\n"
          "                    seconds after it starts (default 2; at most\n"
          "                    86400)\n"
          "CHARM_COORDINATOR_TOKEN (required, 1-%u bytes) is the job's token;\n"
          "every process of the job is started with the same value.\n"
          "The open-file limit must cover a connection per initial member and\n"
          "per newcomer, plus a few.\n",
          kMaxTokenBytes);
  exit(1);
}

}  // namespace

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);

  long port = -1;
  long initialSize = -1;
  double ioTimeout = 2;
  static struct option opts[] = {
      {"port", required_argument, nullptr, 'p'},
      {"initial-size", required_argument, nullptr, 'n'},
      {"io-timeout", required_argument, nullptr, 't'},
      {"verbose", no_argument, nullptr, 'v'},
      {nullptr, 0, nullptr, 0},
  };
  int c;
  char *end;
  while ((c = getopt_long(argc, argv, "p:n:t:v", opts, nullptr)) != -1) {
    switch (c) {
      case 'p':
        port = strtol(optarg, &end, 10);
        if (*end) usage();
        break;
      case 'n':
        initialSize = strtol(optarg, &end, 10);
        if (*end) usage();
        break;
      case 't':
        ioTimeout = strtod(optarg, &end);
        if (*end) usage();
        break;
      case 'v': g_verbose = true; break;
      default: usage();
    }
  }
  if (optind != argc || port < 0 || port > 65535 || initialSize <= 0 ||
      initialSize > 1000000 || !std::isfinite(ioTimeout) || ioTimeout <= 0 ||
      ioTimeout > 86400)
    usage();

  // Taken from the environment, not the command line, which other users of the
  // host can read.
  const char *token = getenv("CHARM_COORDINATOR_TOKEN");
  if (!token || !*token || strlen(token) > kMaxTokenBytes) {
    fprintf(stderr, "[coord] set CHARM_COORDINATOR_TOKEN to the job's token "
            "(1-%u bytes)\n", kMaxTokenBytes);
    usage();
  }

  ensureFdLimit(static_cast<uint32_t>(initialSize));
  Coordinator coord(static_cast<int>(port), static_cast<uint32_t>(initialSize),
                    ioTimeout, token);
  coord.run();
  return 0;
}
