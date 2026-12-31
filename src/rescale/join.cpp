// The runtime's side of charm_coordinator (join.h). The address that a process
// registers is a header, its build (join.h), and its network address;
// the coordinator does not look into it.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include "coord_client.h"
#include "join.h"

#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <sstream>
#include <thread>

namespace rescale_join {
namespace {

using namespace cmi::coord;

const uint32_t kMagic = 0x52534a33;
// How often a newcomer asks whether the job has started.
const int kStartTriesPerSecond = 10;
// A process aborts if the coordinator does not answer within this time.
const int kAnswerSeconds = 30;

struct Header {
  uint32_t magic;
  int32_t handlers;
  uint32_t identityBytes; // after the header
};

int g_fd = -1;
std::string g_token;
WaitingView g_waiting; // process 0: the last poll()
JobView g_job;         // a process that joins: jobArguments()
// This process's connection as a member of the job (protocol.h), and the
// thread that reads it. -1 before it is one, and once it has left or aborts.
std::atomic<int> g_watchFd{-1};
std::thread *g_watcher = nullptr;

std::string makeAddress(int handlers, const std::string &identity,
                        const std::vector<char> &addr) {
  const Header h = {kMagic, handlers, (uint32_t)identity.size()};
  std::string s((const char *)&h, sizeof(h));
  s.append(identity);
  s.append(addr.data(), addr.size());
  if (s.size() > kMaxAddressBytes)
    CmiAbort("+coordinator: the network addresses and the text of "
             "CmiRescaleSetIdentity take %zu bytes; at most %u can be registered\n",
             s.size(), kMaxAddressBytes);
  return s;
}

// The header of an address, and where the network address starts in it.
Header parse(const std::string &a, size_t *start) {
  Header h = {0, 0, 0};
  if (a.size() >= sizeof(h)) memcpy(&h, a.data(), sizeof(h));
  *start = sizeof(h) + h.identityBytes;
  if (h.magic != kMagic || *start > a.size()) h.magic = 0;
  return h;
}

// The first line in which two builds differ.
std::string difference(const std::string &mine, const std::string &job) {
  std::istringstream a(mine), b(job);
  std::string x, y;
  do {
    if (!std::getline(a, x)) x.clear();
    if (!std::getline(b, y)) y.clear();
    if (x != y) return "it has \"" + x + "\", and the job \"" + y + "\"";
  } while (a || b);
  return "it has another number of empty lines";
}

int connectTo(const std::string &where) {
  const size_t colon = where.rfind(':');
  const int port =
      colon == std::string::npos ? 0 : atoi(where.c_str() + colon + 1);
  if (port <= 0 || port > 65535)
    CmiAbort("+coordinator %s: give host:port\n", where.c_str());
  const char *token = getenv("CHARM_COORDINATOR_TOKEN");
  if (token == nullptr || *token == '\0')
    CmiAbort("+coordinator: set CHARM_COORDINATOR_TOKEN to the token that "
             "charm_coordinator was started with\n");
  g_token = token;
  const int fd = connect_blocking(where.substr(0, colon).c_str(), port);
  if (fd < 0)
    CmiAbort("+coordinator %s: cannot connect: %s\n", where.c_str(),
             strerror(errno));
  set_io_timeout(fd, kAnswerSeconds);
  errno = 0;
  return fd;
}

void closeRequests() {
  if (g_fd >= 0) ::close(g_fd);
  g_fd = -1;
}

// After a call to the coordinator that failed; errno was 0 before the call.
// Aborts if the coordinator did not answer in time. Closes the connection
// first: the coordinator admits no process for one that has gone.
void abortIfSilent() {
  if (errno != EAGAIN && errno != EWOULDBLOCK) return;
  closeRequests();
  CmiAbort("+coordinator: the coordinator did not answer within %d s\n",
           kAnswerSeconds);
}

// The connection has closed: the job goes on, and no process can join it any
// more.
void coordinatorGone() {
  abortIfSilent();
  CmiPrintf("Reconverse> +coordinator: the coordinator has gone; no process "
            "can join this job any more\n");
  closeRequests();
  g_waiting = WaitingView();
}

// The thread sleeps in a read, so that the message is seen also while the PE
// waits in a rescale's barrier or runs a long handler. If the coordinator
// itself goes, the job goes on.
void startWatching(int fd) {
  set_io_timeout(fd, 0);
  // Signals go to the PEs.
  sigset_t all, old;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  g_watchFd = fd;
  g_watcher = new std::thread([fd] {
    std::string text;
    if (await_job_aborted(fd, &text) && g_watchFd.exchange(-1) >= 0)
      CmiAbortWithJob(text.c_str());
  });
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
}

} // namespace

void registerJob(const std::string &where, int handlers,
                 const std::string &identity,
                 const std::vector<char> &addr, const std::string &arguments) {
  g_fd = connectTo(where);
  const std::string a = makeAddress(handlers, identity, addr);
  if (!register_job(g_fd, g_token, a.data(), (uint32_t)a.size(), arguments)) {
    abortIfSilent();
    CmiAbort("+coordinator %s: the job could not register: check "
             "charm_coordinator's token and its output\n", where.c_str());
  }
  const int fd = connectTo(where);
  if (!watch(fd, g_token))
    CmiAbort("+coordinator %s: the coordinator has gone\n", where.c_str());
  startWatching(fd);
}

int poll() {
  if (g_fd < 0) return 0;
  errno = 0;
  if (!query_waiting(g_fd, g_token, &g_waiting)) coordinatorGone();
  return (int)g_waiting.waiting.size();
}

std::vector<char> address(int i) {
  const std::string &a = g_waiting.waiting[i].address;
  size_t start = 0;
  if (parse(a, &start).magic != kMagic)
    CmiAbort("+coordinator: a process registered an unknown address of %zu "
             "bytes\n", a.size());
  return std::vector<char>(a.begin() + start, a.end());
}

void commit(int numNodes, const std::vector<char> &table, int joining) {
  std::vector<uint32_t> ids;
  for (int i = 0; i < joining; i++) ids.push_back(g_waiting.waiting[i].id);
  errno = 0;
  if (cmi::coord::commit(g_fd, (uint32_t)numNodes, table.data(),
                         (uint32_t)table.size(), ids))
    return;
  abortIfSilent();
  closeRequests();
  CmiAbort("ConverseCleanup: a process that was to join, or the "
           "coordinator, has gone\n");
}

bool jobArguments(const std::string &where, std::string *arguments,
                  std::string *why) {
  g_fd = connectTo(where);
  do {
    if (!query_job(g_fd, g_token, &g_job)) {
      abortIfSilent();
      closeRequests();
      *why = "the coordinator closed the connection: the job has ended, the "
             "token is wrong, or it is of another version of Converse";
      return false;
    }
    if (!g_job.started) usleep(1000000 / kStartTriesPerSecond);
  } while (!g_job.started);
  *arguments = g_job.arguments;
  return true;
}

bool registerNewcomer(int handlers, const std::string &identity,
                      const std::vector<char> &addr, std::string *why) {
  const std::string a = makeAddress(handlers, identity, addr);
  size_t start = 0;
  const Header h = parse(g_job.address, &start);
  if (h.magic != kMagic) {
    *why = "the job runs another version of Converse";
    return false;
  }
  const std::string job = g_job.address.substr(sizeof(h), h.identityBytes);
  if (identity != job) {
    *why = difference(identity, job) + ": use the job's program, build and network settings";
    return false;
  }
  errno = 0;
  char text[200] = "";
  if (h.handlers != handlers)
    snprintf(text, sizeof(text), "it registered %d handlers at its start, and "
             "process 0 of the job %d: use the same program, and "
             "register none in a mainchare", handlers, h.handlers);
  else if (g_job.address.size() - start != addr.size())
    snprintf(text, sizeof(text), "its network addresses have %zu bytes, and "
             "the job's %zu: use the same network and number of devices",
             addr.size(), g_job.address.size() - start);
  else if (!register_newcomer(g_fd, g_token, a.data(), (uint32_t)a.size())) {
    abortIfSilent();
    snprintf(text, sizeof(text), "the job has ended, or the coordinator has "
             "gone");
  }
  *why = text;
  return why->empty();
}

int pollAdmitted(int *node, int *numNodes, std::vector<char> *table) {
  struct pollfd p = {g_fd, POLLIN, 0};
  if (::poll(&p, 1, 0) <= 0) return 0;
  uint32_t id = 0, n = 0;
  std::string t;
  if (!await_integrate(g_fd, &id, &n, &t)) return -1;
  startWatching(g_fd);
  g_fd = -1;
  *node = (int)id;
  *numNodes = (int)n;
  table->assign(t.begin(), t.end());
  return 1;
}

void reportAbort(int pe, const char *text) {
  const int fd = g_watchFd.exchange(-1);
  if (fd < 0) return;
  char s[kMaxTextBytes + 1];
  snprintf(s, sizeof(s), "PE %d aborted: %s", pe, text);
  report_abort(fd, s);
}

void close() {
  if (g_watcher != nullptr) {
    const int fd = g_watchFd.exchange(-1);
    // The thread is ending this process.
    if (fd < 0) for (;;) pause();
    leave(fd);
    shutdown(fd, SHUT_RDWR); // ends the thread's read
    g_watcher->join();
    delete g_watcher;
    g_watcher = nullptr;
    ::close(fd);
  }
  closeRequests();
}

} // namespace rescale_join
#endif // CMK_SHRINK_EXPAND
