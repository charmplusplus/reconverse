// charm_coordinator: where processes started later wait until a rescale of the
// running job takes them in (src/rescale/protocol.h).
//
// One thread, poll() over the TCP connections of process 0 of the job and of
// the processes that wait. It depends on nothing but the protocol headers.
//
// Usage: CHARM_COORDINATOR_TOKEN=T charm_coordinator --port P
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
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <deque>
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
  bool isPending = false;  // a newcomer not yet admitted
  uint32_t id = 0;         // its id
  bool isMember = false;   // WATCH, or admitted, and no LEAVE yet
  std::string address;
};

// Process 0 holds two connections, and each process that waits or has joined
// one: raises the soft limit on open
// files to the hard one, at most kMaxFiles (macOS refuses "unlimited").
void raiseFdLimit() {
  const rlim_t kMaxFiles = 10240;
  rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur >= kMaxFiles) return;
  rl.rlim_cur = std::min(rl.rlim_max, kMaxFiles);
  setrlimit(RLIMIT_NOFILE, &rl);
}

class Coordinator {
 public:
  Coordinator(int port, double ioTimeout, std::string token)
      : port_(port), ioTimeout_(ioTimeout), token_(std::move(token)) {}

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
  double ioTimeout_;
  std::string token_;
  int spareFd_ = -1;  // a descriptor on /dev/null, closed to refuse a connection
  bool fdsReported_ = false;  // the out-of-descriptors line was printed
  bool listenerParked_ = false;  // the listener is not polled
  int listenFd_ = -1;
  int jobFd_ = -1;         // process 0 of the job
  std::string jobArguments_;  // its command line
  bool jobEnded_ = false;  // its connection has closed
  bool jobAborted_ = false;  // the members have been told
  uint32_t nextId_ = 0;    // for the next newcomer

  std::unordered_map<int, Client> clients_;  // fd -> state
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
    fprintf(stderr, "[coord] listening on port %d, waiting for the job\n",
            ntohs(addr.sin_port));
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

  // Tells the other members, once, that the job has aborted. fd, which has the
  // reason, is one no more.
  void abortJob(int fd, const std::string &text) {
    auto it = clients_.find(fd);
    if (it != clients_.end()) it->second.isMember = false;
    if (jobAborted_) return;
    jobAborted_ = true;
    fprintf(stderr, "[coord] the job has aborted: %s\n", text.c_str());
    std::vector<uint8_t> buf;
    put_bytes(buf, text.data(), static_cast<uint32_t>(text.size()));
    // A send that fails closes the client, which changes clients_.
    std::vector<int> members;
    for (auto &kv : clients_)
      if (kv.second.isMember) members.push_back(kv.first);
    for (int m : members) send(m, JOB_ABORTED, buf);
  }

  void closeClient(int fd) {
    LOG("close fd=%d", fd);
    auto it = clients_.find(fd);
    if (it != clients_.end()) {
      if (it->second.isPending)
        pendingFds_.erase(
            std::find(pendingFds_.begin(), pendingFds_.end(), fd));
      const bool member = it->second.isMember;
      clients_.erase(it);
      if (member)
        abortJob(fd, "a process of the job ended without exiting; its own "
                     "launch's output may say why");
      if (fd == jobFd_) {
        jobFd_ = -1;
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
  // meanwhile; that bounds the stall one slow client causes. Process 0 has
  // shown the token, and its frames are not bounded: closing its connection
  // would end the job. Sends are not bounded: each goes to a process that is
  // waiting for it.
  void handleClient(int fd) {
    bool timedOut = false;
    Frame f = read_frame(fd, fd == jobFd_ ? 0 : ioTimeout_, &timedOut);
    if (f.type == 0) {
      if (timedOut)
        refuse(fd, "frame not complete within --io-timeout");
      else
        closeClient(fd);
      return;
    }
    Reader r(f.payload);
    switch (f.type) {
      case REGISTER_JOB: handleRegisterJob(fd, r); break;
      case REGISTER_NEWCOMER: handleRegisterNewcomer(fd, r); break;
      case COMMIT: handleCommit(fd, r); break;
      case QUERY_WAITING: handleQueryWaiting(fd, r); break;
      case QUERY_JOB: handleQueryJob(fd, r); break;
      case WATCH: handleWatch(fd, r); break;
      case LEAVE: clients_[fd].isMember = false; break;
      case ABORT: handleAbort(fd, r); break;
      default: refuse(fd, "unknown message type or protocol version"); break;
    }
  }

  void send(int fd, uint32_t type, const std::vector<uint8_t> &payload) {
    if (payload.size() > kMaxFrameBytes)
      return refuse(fd, "message type " + std::to_string(type) + " of " +
                            std::to_string(payload.size()) +
                            " bytes exceeds kMaxFrameBytes");
    if (!send_frame(fd, type, payload)) closeClient(fd);
  }

  void handleRegisterJob(int fd, Reader &r) {
    std::string token = r.bytes();
    std::string address = r.bytes();
    std::string arguments = r.bytes();
    if (!r.done()) return refuse(fd, "malformed REGISTER_JOB");
    if (token != token_) return refuse(fd, "REGISTER_JOB with a wrong token");
    if (jobFd_ >= 0 || jobEnded_) return refuse(fd, "REGISTER_JOB repeated");
    if (clients_[fd].isPending) return refuse(fd, "REGISTER_JOB by a newcomer");
    if (address.size() > kMaxAddressBytes)
      return refuse(fd, "REGISTER_JOB address longer than kMaxAddressBytes");
    clients_[fd].address = std::move(address);
    jobArguments_ = std::move(arguments);
    jobFd_ = fd;
    fprintf(stderr, "[coord] the job has registered\n");
    send(fd, REGISTER_JOB_REPLY, {});
  }

  void handleWatch(int fd, Reader &r) {
    std::string token = r.bytes();
    if (!r.done()) return refuse(fd, "malformed WATCH");
    if (token != token_) return refuse(fd, "WATCH with a wrong token");
    if (jobFd_ < 0) return refuse(fd, "WATCH without a job");
    clients_[fd].isMember = true;
    send(fd, WATCH_REPLY, {});
  }

  void handleAbort(int fd, Reader &r) {
    const std::string text = r.bytes();
    if (!r.done() || text.size() > kMaxTextBytes)
      return refuse(fd, "malformed ABORT");
    if (!clients_[fd].isMember) return refuse(fd, "ABORT without a WATCH");
    abortJob(fd, text);
  }

  void handleRegisterNewcomer(int fd, Reader &r) {
    std::string token = r.bytes();
    std::string address = r.bytes();
    Client &c = clients_[fd];
    if (!r.done()) return refuse(fd, "malformed REGISTER_NEWCOMER");
    if (token != token_) return refuse(fd, "REGISTER_NEWCOMER with a wrong token");
    if (jobEnded_) return refuse(fd, "REGISTER_NEWCOMER after the job ended");
    if (fd == jobFd_ || c.isPending) return refuse(fd, "REGISTER_NEWCOMER repeated");
    if (address.size() > kMaxAddressBytes)
      return refuse(fd, "REGISTER_NEWCOMER address longer than kMaxAddressBytes");
    c.address = std::move(address);
    c.isPending = true;
    c.id = nextId_++;
    pendingFds_.push_back(fd);
    LOG("REGISTER_NEWCOMER fd=%d (%zu waiting)", fd, pendingFds_.size());
    send(fd, REGISTER_NEWCOMER_REPLY, {});
  }

  // Whether the client is still there. This catches one whose close this loop
  // has not handled yet. It narrows the window and does not close it: a
  // newcomer that dies after this check is still admitted.
  static bool stillOpen(int fd) {
    char b;
    ssize_t n = ::recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                               errno == EINTR));
  }

  void handleQueryJob(int fd, Reader &r) {
    std::string token = r.bytes();
    if (!r.done()) return refuse(fd, "malformed QUERY_JOB");
    if (token != token_) return refuse(fd, "QUERY_JOB with a wrong token");
    if (jobEnded_) return refuse(fd, "QUERY_JOB after the job ended");
    std::vector<uint8_t> buf;
    put_u32(buf, jobFd_ >= 0);
    const std::string first = jobFd_ >= 0 ? clients_[jobFd_].address : "";
    put_bytes(buf, first.data(), static_cast<uint32_t>(first.size()));
    put_bytes(buf, jobArguments_.data(),
              static_cast<uint32_t>(jobArguments_.size()));
    send(fd, QUERY_JOB_REPLY, buf);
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
    put_u32(buf, static_cast<uint32_t>(pendingFds_.size()));
    for (int w : pendingFds_) {
      const std::string &a = clients_[w].address;
      put_u32(buf, clients_[w].id);
      put_bytes(buf, a.data(), static_cast<uint32_t>(a.size()));
    }
    send(fd, QUERY_WAITING_REPLY, buf);
  }

  // Admits all the newcomers named, or none.
  void handleCommit(int fd, Reader &r) {
    const uint32_t numNodes = r.u32();
    const std::string table = r.bytes();
    const std::vector<uint32_t> ids = r.u32_vec();
    if (!r.done()) return refuse(fd, "malformed COMMIT");
    if (fd != jobFd_)
      return refuse(fd, "COMMIT from another process than process 0");
    if (ids.size() >= numNodes) return refuse(fd, "COMMIT without a process 0");

    std::vector<int> fds;
    for (uint32_t id : ids)
      for (int w : pendingFds_)
        if (clients_[w].id == id && stillOpen(w) &&
            std::find(fds.begin(), fds.end(), w) == fds.end())
          fds.push_back(w);
    // Process 0 may have given up while this coordinator was stopped.
    const bool done =
        fds.size() == ids.size() && stillOpen(fd) && !jobAborted_;
    // All are members before the first is written to: if that fails, the others
    // are told, and process 0 gets a refusal.
    for (size_t i = 0; done && i < fds.size(); ++i) {
      clients_[fds[i]].isPending = false;
      clients_[fds[i]].isMember = true;
      pendingFds_.erase(
          std::find(pendingFds_.begin(), pendingFds_.end(), fds[i]));
    }
    for (size_t i = 0; done && i < fds.size(); ++i) {
      if (jobAborted_) break;
      std::vector<uint8_t> buf;
      put_u32(buf, static_cast<uint32_t>(numNodes - ids.size() + i));
      put_u32(buf, numNodes);
      put_bytes(buf, table.data(), static_cast<uint32_t>(table.size()));
      send(fds[i], INTEGRATE, buf);
    }
    const bool sent = done && !jobAborted_;
    LOG("COMMIT of %u processes, %zu of %zu newcomers there: %s", numNodes,
        fds.size(), ids.size(), sent ? "done" : "refused");
    std::vector<uint8_t> buf;
    put_u32(buf, sent);
    send(fd, COMMIT_REPLY, buf);
  }
};

void usage() {
  fprintf(stderr,
          "Usage: CHARM_COORDINATOR_TOKEN=T charm_coordinator --port P\n"
          "           [--io-timeout S] [--verbose]\n"
          "  --port P          TCP port; 0 lets the OS choose (it is printed)\n"
          "  --io-timeout S    drop a client whose frame is not complete S\n"
          "                    seconds after it starts (default 2; at most\n"
          "                    86400)\n"
          "  --initial-size N  accepted and ignored\n"
          "CHARM_COORDINATOR_TOKEN (required, 1-%u bytes) is the job's token;\n"
          "every process of the job is started with the same value.\n",
          kMaxTokenBytes);
  exit(1);
}

}  // namespace

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);

  long port = -1;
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
      case 't':
        ioTimeout = strtod(optarg, &end);
        if (*end) usage();
        break;
      case 'n': break;  // needed by an earlier version of the protocol
      case 'v': g_verbose = true; break;
      default: usage();
    }
  }
  if (optind != argc || port < 0 || port > 65535 || !std::isfinite(ioTimeout) || ioTimeout <= 0 ||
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

  raiseFdLimit();
  Coordinator coord(static_cast<int>(port), ioTimeout, token);
  coord.run();
  return 0;
}
