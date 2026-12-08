// charm_coordinator: holds the membership of a job that can shrink and expand
// while it runs, and commits each change (src/rescale/protocol.h).
//
// One thread, poll() over one TCP connection per process. It depends on
// nothing but the protocol headers.
//
// Usage: charm_coordinator --port P --initial-size N [--io-timeout S]
//                          [--push-reconfig] [--verbose]
// --port 0 takes a port the OS chooses; the "listening on port" line names it.

#include <getopt.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "rescale/wire.h"

using namespace cmi::coord;

namespace {

bool g_verbose = false;

// Send each committed delta to the surviving members too. A job whose
// processes can reach each other at the cut (reconverse: node 0 fans it out
// over a tree of survivors) does not need this; it costs a write per survivor.
bool g_pushReconfig = false;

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

class Coordinator {
 public:
  Coordinator(int port, uint32_t initialSize, double ioTimeout)
      : port_(port), initialSize_(initialSize), ioTimeout_(ioTimeout) {}

  void run() {
    startListening();
    for (;;) {
      std::vector<pollfd> pfds;
      pfds.push_back({listenFd_, POLLIN, 0});
      for (auto &kv : clients_) pfds.push_back({kv.first, POLLIN, 0});

      int n = ::poll(pfds.data(), pfds.size(), -1);
      if (n < 0) {
        if (errno == EINTR) continue;
        die("poll");
      }
      for (size_t i = 1; i < pfds.size(); ++i) {
        // A handler may have closed a later fd of this round.
        if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) &&
            clients_.count(pfds[i].fd))
          handleClient(pfds[i].fd);
      }
      if (pfds[0].revents & POLLIN) acceptOne();
    }
  }

 private:
  int port_;
  uint32_t initialSize_;
  double ioTimeout_;
  int listenFd_ = -1;
  uint32_t epoch_ = 0;
  bool initialDone_ = false;  // every initial process has registered

  std::unordered_map<int, Client> clients_;  // fd -> state
  std::unordered_map<uint32_t, int> memberFd_;  // nodeId -> fd
  std::vector<Member> members_;  // members_[i].nodeId == i
  std::deque<int> pendingFds_;  // newcomers in registration order
  std::map<uint32_t, int> barrierFds_;  // nodeId -> fd, current epoch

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
    if (::listen(listenFd_, 128) < 0) die("listen");
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr *>(&addr), &len) < 0)
      die("getsockname");
    fprintf(stderr, "[coord] listening on port %d, expecting %u initial ranks\n",
            ntohs(addr.sin_port), initialSize_);
    fflush(stderr);
  }

  void acceptOne() {
    int fd = ::accept(listenFd_, nullptr, nullptr);
    if (fd < 0) {
      perror("accept");
      return;
    }
    configure_socket(fd);
    // poll() says only that a frame has started; a client that stops in the
    // middle of one, or does not read what is sent to it, must not stall
    // every other client.
    set_io_timeout(fd, ioTimeout_);
    clients_[fd] = Client{};
    LOG("accept fd=%d", fd);
  }

  // Closing a member's connection does not change the membership; only a
  // COMMIT does.
  void closeClient(int fd) {
    LOG("close fd=%d", fd);
    auto it = clients_.find(fd);
    if (it != clients_.end()) {
      if (it->second.isMember) {
        memberFd_.erase(it->second.nodeId);
        barrierFds_.erase(it->second.nodeId);
      }
      if (it->second.isPending) {
        auto pit = std::find(pendingFds_.begin(), pendingFds_.end(), fd);
        if (pit != pendingFds_.end()) pendingFds_.erase(pit);
      }
      clients_.erase(it);
    }
    ::close(fd);
  }

  void refuse(int fd, const char *why) {
    fprintf(stderr, "[coord] fd=%d: %s; closing it\n", fd, why);
    closeClient(fd);
  }

  void handleClient(int fd) {
    Frame f = read_frame(fd);
    if (f.type == 0) {
      closeClient(fd);
      return;
    }
    Reader r(f.payload);
    switch (f.type) {
      case REGISTER_INITIAL: handleRegisterInitial(fd, r); break;
      case REGISTER_NEWCOMER: handleRegisterNewcomer(fd, r); break;
      case QUERY_PENDING: handleQueryPending(fd, r); break;
      case COMMIT: handleCommit(fd, r); break;
      case BARRIER: handleBarrier(fd, r); break;
      default: refuse(fd, "unknown message type"); break;
    }
  }

  void send(int fd, uint32_t type, const std::vector<uint8_t> &payload) {
    if (!send_frame(fd, type, payload)) closeClient(fd);
  }

  std::vector<uint8_t> view(uint32_t nodeId) const {
    std::vector<uint8_t> buf;
    put_u32(buf, nodeId);
    put_u32(buf, epoch_);
    put_members(buf, members_);
    return buf;
  }

  void handleRegisterInitial(int fd, Reader &r) {
    uint32_t nodeId = r.u32();
    std::string address = r.bytes();
    Client &c = clients_[fd];
    if (!r.done()) return refuse(fd, "malformed REGISTER_INITIAL");
    if (initialDone_) return refuse(fd, "REGISTER_INITIAL after the job started");
    if (nodeId >= initialSize_)
      return refuse(fd, "REGISTER_INITIAL nodeId beyond --initial-size");
    if (memberFd_.count(nodeId) || c.isMember || c.isPending)
      return refuse(fd, "REGISTER_INITIAL repeated");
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
      LOG("all initial ranks registered, replying");
      std::vector<int> fds;
      for (const auto &m : members_) fds.push_back(memberFd_[m.nodeId]);
      for (size_t i = 0; i < fds.size(); ++i)
        send(fds[i], REGISTER_INITIAL_REPLY, view(static_cast<uint32_t>(i)));
    }
  }

  // The reply is the current membership; the nodeIds in it are those of the
  // current epoch, not the ones the INTEGRATE will carry.
  void handleRegisterNewcomer(int fd, Reader &r) {
    std::string address = r.bytes();
    Client &c = clients_[fd];
    if (!r.done()) return refuse(fd, "malformed REGISTER_NEWCOMER");
    if (c.isMember || c.isPending) return refuse(fd, "REGISTER_NEWCOMER repeated");
    c.address = std::move(address);
    c.isPending = true;
    pendingFds_.push_back(fd);
    LOG("REGISTER_NEWCOMER fd=%d (%zu waiting)", fd, pendingFds_.size());
    std::vector<uint8_t> buf;
    put_u32(buf, epoch_);
    put_members(buf, members_);
    send(fd, REGISTER_NEWCOMER_REPLY, buf);
  }

  void handleQueryPending(int fd, Reader &r) {
    if (!r.done()) return refuse(fd, "malformed QUERY_PENDING");
    std::vector<uint8_t> buf;
    put_u32(buf, static_cast<uint32_t>(pendingFds_.size()));
    LOG("QUERY_PENDING fd=%d -> %zu", fd, pendingFds_.size());
    send(fd, QUERY_PENDING_REPLY, buf);
  }

  // Whether a waiting newcomer's connection is still open. A newcomer that
  // exited after registering must not be admitted; its close may not have
  // been handled yet when the COMMIT is.
  static bool stillOpen(int fd) {
    char b;
    ssize_t n = ::recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                               errno == EINTR));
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
        return refuse(fd, "COMMIT keeps a member whose connection closed");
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
    barrierFds_.clear();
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

    for (int nfd : admittedFds) send(nfd, INTEGRATE, view(clients_[nfd].nodeId));
    if (g_pushReconfig) {
      for (int sfd : survivorFds) {
        if (sfd == fd || !clients_.count(sfd)) continue;
        std::vector<uint8_t> buf;
        put_u32(buf, clients_[sfd].nodeId);
        put_delta(buf, delta);
        send(sfd, RECONFIG, buf);
      }
    }
    // Each killed process closes its own end when it exits.
    for (int kfd : killedFds) send(kfd, DIE, {});

    std::vector<uint8_t> buf;
    put_u32(buf, initiatorId);
    put_delta(buf, delta);
    LOG("COMMIT done: epoch %u, %zu members, %zu left, %zu joined", epoch_,
        members_.size(), delta.killedOldIds.size(), admittedFds.size());
    send(fd, COMMIT_REPLY, buf);
  }

  void handleBarrier(int fd, Reader &r) {
    uint32_t reqEpoch = r.u32();
    uint32_t nodeId = r.u32();
    if (!r.done()) return refuse(fd, "malformed BARRIER");
    const Client &c = clients_[fd];
    if (!c.isMember || c.nodeId != nodeId || reqEpoch != epoch_)
      return refuse(fd, "BARRIER from a non-member or for another epoch");
    if (!barrierFds_.emplace(nodeId, fd).second)
      return refuse(fd, "BARRIER entered twice");
    LOG("BARRIER fd=%d node=%u (%zu/%zu)", fd, nodeId, barrierFds_.size(),
        members_.size());
    if (barrierFds_.size() == members_.size()) {
      std::map<uint32_t, int> released;
      released.swap(barrierFds_);
      for (auto &kv : released) send(kv.second, BARRIER_REPLY, {});
    }
  }
};

void usage() {
  fprintf(stderr,
          "Usage: charm_coordinator --port P --initial-size N [--io-timeout S]\n"
          "                         [--push-reconfig] [--verbose]\n"
          "  --port P          TCP port; 0 lets the OS choose (it is printed)\n"
          "  --initial-size N  number of processes the job starts with\n"
          "  --io-timeout S    drop a client that stalls a send or receive for\n"
          "                    S seconds (default 10; 0 = never)\n"
          "  --push-reconfig   send each committed change to the surviving\n"
          "                    members too, for jobs that cannot fan it out\n");
  exit(1);
}

}  // namespace

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);

  long port = -1;
  long initialSize = -1;
  double ioTimeout = 10;
  static struct option opts[] = {
      {"port", required_argument, nullptr, 'p'},
      {"initial-size", required_argument, nullptr, 'n'},
      {"io-timeout", required_argument, nullptr, 't'},
      {"verbose", no_argument, nullptr, 'v'},
      {"push-reconfig", no_argument, nullptr, 'r'},
      {nullptr, 0, nullptr, 0},
  };
  int c;
  char *end;
  while ((c = getopt_long(argc, argv, "p:n:t:vr", opts, nullptr)) != -1) {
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
      case 'r': g_pushReconfig = true; break;
      default: usage();
    }
  }
  if (optind != argc || port < 0 || port > 65535 || initialSize <= 0 ||
      initialSize > 1000000 || ioTimeout < 0)
    usage();

  Coordinator coord(static_cast<int>(port), static_cast<uint32_t>(initialSize),
                    ioTimeout);
  coord.run();
  return 0;
}
