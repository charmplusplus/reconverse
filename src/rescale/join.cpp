// The runtime's side of charm_coordinator (join.h). The address that a process
// registers is a header, the number of its handlers, and its network address;
// the coordinator does not look into it.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include "coord_client.h"
#include "join.h"

#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace rescale_join {
namespace {

using namespace cmi::coord;

const uint32_t kMagic = 0x52534a32;
// How often a newcomer asks whether the job has started.
const int kStartTriesPerSecond = 10;
// A process aborts if the coordinator does not answer within this time. The
// registration of the job has no limit: it waits for all processes.
const int kAnswerSeconds = 30;

struct Header {
  uint32_t magic;
  int32_t handlers;
};

int g_fd = -1;
std::string g_token;
ClusterView g_view;    // process 0: the current membership
WaitingView g_waiting; // process 0: the last poll()

std::string makeAddress(int handlers, const std::vector<char> &addr) {
  const Header h = {kMagic, handlers};
  std::string s((const char *)&h, sizeof(h));
  s.append(addr.data(), addr.size());
  return s;
}

void appendNetworkAddress(const std::string &a, std::vector<char> *to) {
  if (a.size() < sizeof(Header))
    CmiAbort("+coordinator: a process registered an address of %zu bytes\n",
             a.size());
  to->insert(to->end(), a.begin() + sizeof(Header), a.end());
}

void connectTo(const std::string &where) {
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
  g_fd = connect_blocking(where.substr(0, colon).c_str(), port);
  if (g_fd < 0)
    CmiAbort("+coordinator %s: cannot connect: %s\n", where.c_str(),
             strerror(errno));
}

// After a call to the coordinator that failed; errno was 0 before the call.
// Aborts if the coordinator did not answer in time. Closes the connection
// first: the coordinator admits no process for one that has gone.
void abortIfSilent() {
  if (errno != EAGAIN && errno != EWOULDBLOCK) return;
  close();
  CmiAbort("+coordinator: the coordinator did not answer within %d s\n",
           kAnswerSeconds);
}

// The connection has closed: the job goes on, and no process can join it any
// more.
void coordinatorGone() {
  abortIfSilent();
  CmiPrintf("Reconverse> +coordinator: the coordinator has gone; no process "
            "can join this job any more\n");
  close();
  g_waiting = WaitingView();
}

} // namespace

void registerMember(const std::string &where, int handlers,
                    const std::vector<char> &addr) {
  connectTo(where);
  const std::string a = makeAddress(handlers, addr);
  if (!register_initial(g_fd, g_token, CmiMyNode(), a.data(),
                        (uint32_t)a.size(), &g_view) ||
      (int)g_view.members.size() != CmiNumNodes())
    CmiAbort("+coordinator %s: process %d of %d could not register: check "
             "charm_coordinator's --initial-size, its token and its output\n",
             where.c_str(), CmiMyNode(), CmiNumNodes());
  if (CmiMyNode() != 0) g_view = ClusterView();
  set_io_timeout(g_fd, kAnswerSeconds);
}

bool connected() { return g_fd >= 0; }

int poll() {
  if (g_fd < 0) return 0;
  errno = 0;
  if (!query_waiting(g_fd, g_token, &g_waiting)) coordinatorGone();
  return (int)g_waiting.addresses.size();
}

std::vector<char> address(int i) {
  std::vector<char> r;
  appendNetworkAddress(g_waiting.addresses[i], &r);
  return r;
}

void commit(const std::vector<int> &leaving, int joining) {
  ClusterView next;
  Delta delta;
  errno = 0;
  if (!cmi::coord::commit(g_fd, g_view,
                          std::vector<uint32_t>(leaving.begin(), leaving.end()),
                          joining, &next, &delta)) {
    if (joining > 0) {
      abortIfSilent();
      close();
      CmiAbort("+coordinator: the coordinator refused the rescale\n");
    }
    coordinatorGone();
    return;
  }
  bool same = (int)delta.added.size() == joining;
  for (int i = 0; same && i < joining; i++)
    same = delta.added[i].address == g_waiting.addresses[i];
  if (!same)
    CmiAbort("ConverseCleanup: a process that was to join has gone\n");
  g_view = std::move(next);
}

bool registerNewcomer(const std::string &where, int handlers,
                      const std::vector<char> &addr, std::string *why) {
  connectTo(where);
  set_io_timeout(g_fd, kAnswerSeconds);
  errno = 0;
  const std::string a = makeAddress(handlers, addr);
  WaitingView job;
  do {
    if (!query_waiting(g_fd, g_token, &job)) {
      abortIfSilent();
      *why = "the coordinator closed the connection: the job has ended or the "
             "token is wrong";
      return false;
    }
    if (job.numMembers == 0) usleep(1000000 / kStartTriesPerSecond);
  } while (job.numMembers == 0);
  Header h = {0, 0};
  if (job.member0.size() >= sizeof(h))
    memcpy(&h, job.member0.data(), sizeof(h));
  char text[200] = "";
  if (h.magic != kMagic)
    snprintf(text, sizeof(text), "the job runs another version of Converse");
  else if (h.handlers != handlers)
    snprintf(text, sizeof(text), "it registered %d handlers at its start, and "
             "process 0 of the job %d: use the same program and options, and "
             "register none in a mainchare", handlers, h.handlers);
  else if (job.member0.size() != a.size())
    snprintf(text, sizeof(text), "its network addresses have %zu bytes, and "
             "the job's %zu: use the same network and number of devices",
             addr.size(), job.member0.size() - sizeof(h));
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
  ClusterView v;
  if (!await_integrate(g_fd, &v)) return -1;
  *node = (int)v.nodeId;
  *numNodes = (int)v.members.size();
  table->clear();
  for (const Member &m : v.members) appendNetworkAddress(m.address, table);
  return 1;
}

void close() {
  if (g_fd >= 0) ::close(g_fd);
  g_fd = -1;
}

} // namespace rescale_join
#endif // CMK_SHRINK_EXPAND
