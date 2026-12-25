// TCP between process 0 and the processes that wait to join (join.h). Process
// 0 writes "<cookie> <port> <address> ..." to the contact file. A process that
// joins sends a Hello and its network address, and later receives an Answer
// and the addresses of all processes. Both ends have the same architecture.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include "join.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace rescale_join {
namespace {

const uint32_t kMagic = 0x52534a31;
const int kCookieBytes = 32;
const int kConnectMs = 3000;
const int kContactSeconds = 60;
const int kContactTriesPerSecond = 10;

struct Hello {
  uint32_t magic;
  char cookie[kCookieBytes];
  int handlers;       // registered by the start function
  uint32_t addrBytes; // the network address that follows
};
struct Answer {
  uint32_t magic;
  Plan plan;
  uint32_t tableBytes; // the addresses that follow
  char refusal[160];   // not empty: the process cannot join
};

struct Waiting {
  int fd;
  std::vector<char> in; // what has arrived: a Hello and an address
  std::vector<char> addr;
};

int g_listenFd = -1;
std::string g_file, g_cookie;
int g_handlers = 0;
size_t g_addrBytes = 0;
std::vector<Waiting> g_waiting;

int g_jobFd = -1;
std::vector<char> g_answer;

void setNonblocking(int fd, bool on) {
  const int f = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, on ? f | O_NONBLOCK : f & ~O_NONBLOCK);
}

void setOptions(int fd) {
  const int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  fcntl(fd, F_SETFD, FD_CLOEXEC);
}

#ifdef MSG_NOSIGNAL
const int kSendFlags = MSG_NOSIGNAL;
#else
const int kSendFlags = 0;
#endif

// Sends all of buf on a blocking socket.
bool sendAll(int fd, const void *buf, size_t n) {
  const char *p = (const char *)buf;
  while (n > 0) {
    const ssize_t k = send(fd, p, n, kSendFlags);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    p += k;
    n -= k;
  }
  return true;
}

// Appends what has arrived on a nonblocking socket, up to limit bytes in all.
// False if the other end has closed it.
bool receiveSome(int fd, std::vector<char> &in, size_t limit) {
  while (in.size() < limit) {
    char buf[4096];
    const size_t want = std::min(sizeof(buf), limit - in.size());
    const ssize_t k = recv(fd, buf, want, 0);
    if (k > 0) {
      in.insert(in.end(), buf, buf + k);
      continue;
    }
    if (k < 0 && errno == EINTR) continue;
    return k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
  }
  return true;
}

// Whether the other end of a socket with nothing more to receive has gone.
bool closedByPeer(int fd) {
  char c;
  const ssize_t k = recv(fd, &c, 1, MSG_PEEK);
  return k == 0 || (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                    errno != EINTR);
}

void refuse(int fd, const char *why) {
  Answer a = {};
  a.magic = kMagic;
  snprintf(a.refusal, sizeof(a.refusal), "%s", why);
  setNonblocking(fd, false);
  sendAll(fd, &a, sizeof(a));
  ::close(fd);
}

// This host's IPv4 addresses; the loopback address only if it has no other.
std::vector<std::string> hostAddresses() {
  std::vector<std::string> r;
  struct ifaddrs *list = nullptr;
  if (getifaddrs(&list) == 0) {
    for (struct ifaddrs *i = list; i != nullptr; i = i->ifa_next) {
      if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET ||
          !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
        continue;
      char text[INET_ADDRSTRLEN];
      if (inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr,
                    text, sizeof(text)))
        r.push_back(text);
    }
    freeifaddrs(list);
  }
  if (r.empty()) r.push_back("127.0.0.1");
  return r;
}

// A connected blocking socket, or -1.
int connectTo(const std::string &host, int port) {
  struct sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &to.sin_addr) != 1) return -1;
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  setOptions(fd);
  setNonblocking(fd, true);
  int err = 0;
  if (::connect(fd, (struct sockaddr *)&to, sizeof(to)) != 0) {
    err = errno;
    if (err == EINPROGRESS) {
      struct pollfd p = {fd, POLLOUT, 0};
      socklen_t len = sizeof(err);
      if (::poll(&p, 1, kConnectMs) != 1 ||
          getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
        err = ETIMEDOUT;
    }
  }
  if (err != 0) {
    ::close(fd);
    return -1;
  }
  setNonblocking(fd, false);
  return fd;
}

} // namespace

void listen(const char *file, int handlers, size_t addrBytes) {
  g_file = file;
  g_handlers = handlers;
  g_addrBytes = addrBytes;
  unsigned char raw[kCookieBytes / 2];
  FILE *rnd = fopen("/dev/urandom", "rb");
  if (rnd == nullptr || fread(raw, 1, sizeof(raw), rnd) != sizeof(raw))
    CmiAbort("+rescale_contact: cannot read /dev/urandom\n");
  fclose(rnd);
  for (unsigned char c : raw) {
    char hex[3];
    snprintf(hex, sizeof(hex), "%02x", c);
    g_cookie += hex;
  }
  g_listenFd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in me = {};
  me.sin_family = AF_INET;
  me.sin_addr.s_addr = htonl(INADDR_ANY);
  socklen_t len = sizeof(me);
  if (g_listenFd < 0 ||
      bind(g_listenFd, (struct sockaddr *)&me, sizeof(me)) != 0 ||
      ::listen(g_listenFd, 128) != 0 ||
      getsockname(g_listenFd, (struct sockaddr *)&me, &len) != 0)
    CmiAbort("+rescale_contact: cannot open a listening socket: %s\n",
             strerror(errno));
  setOptions(g_listenFd);
  setNonblocking(g_listenFd, true);
  std::ostringstream text;
  text << g_cookie << " " << ntohs(me.sin_port);
  for (const std::string &a : hostAddresses()) text << " " << a;
  text << "\n";
  // written under another name first, so that a reader sees all of it; only
  // its owner can read it
  const std::string tmp = g_file + ".tmp";
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  const std::string s = text.str();
  if (fd < 0 || write(fd, s.data(), s.size()) != (ssize_t)s.size() ||
      ::close(fd) != 0 || rename(tmp.c_str(), file) != 0)
    CmiAbort("+rescale_contact: cannot write %s: %s\n", file, strerror(errno));
}

bool listening() { return g_listenFd >= 0; }

int poll() {
  if (g_listenFd < 0) return 0;
  for (;;) {
    const int fd = accept(g_listenFd, nullptr, nullptr);
    if (fd < 0) break;
    setOptions(fd);
    setNonblocking(fd, true);
    g_waiting.push_back({fd, {}, {}});
  }
  const size_t all = sizeof(Hello) + g_addrBytes;
  int ready = 0;
  for (size_t i = 0; i < g_waiting.size();) {
    Waiting &w = g_waiting[i];
    bool drop = false;
    if (w.addr.empty()) {
      const bool open = receiveSome(w.fd, w.in, all);
      Hello h;
      if (w.in.size() >= sizeof(h)) {
        memcpy(&h, w.in.data(), sizeof(h));
        char why[160] = "";
        if (h.magic != kMagic ||
            memcmp(h.cookie, g_cookie.data(), kCookieBytes) != 0)
          snprintf(why, sizeof(why), "it is not of this job");
        else if (h.handlers != g_handlers)
          snprintf(why, sizeof(why), "it registered %d handlers at its "
                   "start, and process 0 of the job %d: use the same program "
                   "and options, and register none in a mainchare", h.handlers,
                   g_handlers);
        else if (h.addrBytes != g_addrBytes)
          snprintf(why, sizeof(why), "its network addresses have %u bytes, "
                   "and the job's %zu: use the same network and number of "
                   "devices", h.addrBytes, g_addrBytes);
        if (why[0] != '\0') {
          refuse(w.fd, why);
          g_waiting.erase(g_waiting.begin() + i);
          continue;
        }
      }
      if (w.in.size() == all) {
        w.addr.assign(w.in.begin() + sizeof(Hello), w.in.end());
        // process 0's sends to it at the rescale point are to a live process
        drop = closedByPeer(w.fd);
      } else {
        drop = !open;
      }
    } else {
      drop = closedByPeer(w.fd);
    }
    if (drop) {
      ::close(w.fd);
      g_waiting.erase(g_waiting.begin() + i);
      continue;
    }
    // those that have sent everything come first, in order
    if (!w.addr.empty()) {
      if ((int)i != ready) std::swap(g_waiting[i], g_waiting[ready]);
      ready++;
    }
    i++;
  }
  return ready;
}

const std::vector<char> &address(int i) { return g_waiting[i].addr; }

void admit(int n, Plan plan, const std::vector<char> &table) {
  for (int i = 0; i < n; i++) {
    Answer a = {};
    a.magic = kMagic;
    a.plan = plan;
    a.plan.node = plan.kept + i;
    a.tableBytes = (uint32_t)table.size();
    const int fd = g_waiting[i].fd;
    setNonblocking(fd, false);
    if (!sendAll(fd, &a, sizeof(a)) || !sendAll(fd, table.data(), table.size()))
      CmiAbort("ConverseCleanup: a process that was to join as node %d has "
               "gone\n", a.plan.node);
    ::close(fd);
  }
  g_waiting.erase(g_waiting.begin(), g_waiting.begin() + n);
}

void close() {
  if (g_listenFd < 0) return;
  for (Waiting &w : g_waiting) refuse(w.fd, "the job has ended");
  g_waiting.clear();
  ::close(g_listenFd);
  g_listenFd = -1;
  unlink(g_file.c_str());
}

void connect(const char *file, int handlers, const std::vector<char> &addr) {
  // The job may still be starting: wait for the file.
  for (int tries = 0;; tries++) {
    std::ifstream in(file);
    std::string cookie, host;
    int port = 0;
    if (in >> cookie >> port && cookie.size() == (size_t)kCookieBytes)
      while (g_jobFd < 0 && in >> host) g_jobFd = connectTo(host, port);
    if (g_jobFd >= 0) {
      Hello h = {};
      h.magic = kMagic;
      memcpy(h.cookie, cookie.data(), kCookieBytes);
      h.handlers = handlers;
      h.addrBytes = (uint32_t)addr.size();
      if (!sendAll(g_jobFd, &h, sizeof(h)) ||
          !sendAll(g_jobFd, addr.data(), addr.size())) {
        ::close(g_jobFd);
        g_jobFd = -1;
      } else {
        setNonblocking(g_jobFd, true);
        return;
      }
    }
    if (tries >= kContactSeconds * kContactTriesPerSecond)
      CmiAbort("+rescale_join %s: no job answered at the address in this file "
               "within %d s\n", file, kContactSeconds);
    usleep(1000000 / kContactTriesPerSecond);
  }
}

int pollPlan(Plan *plan, std::vector<char> *table, std::string *why) {
  const bool open = receiveSome(g_jobFd, g_answer, sizeof(Answer));
  Answer a;
  if (g_answer.size() >= sizeof(a)) {
    memcpy(&a, g_answer.data(), sizeof(a));
    if (a.refusal[0] != '\0') {
      *why = a.refusal;
      return -1;
    }
    const size_t all = sizeof(a) + a.tableBytes;
    const bool stillOpen = receiveSome(g_jobFd, g_answer, all);
    if (g_answer.size() == all) {
      *plan = a.plan;
      table->assign(g_answer.begin() + sizeof(a), g_answer.end());
      ::close(g_jobFd);
      g_jobFd = -1;
      return 1;
    }
    if (stillOpen) return 0;
  } else if (open) {
    return 0;
  }
  *why = "the job closed the connection";
  return -1;
}

} // namespace rescale_join
#endif // CMK_SHRINK_EXPAND
