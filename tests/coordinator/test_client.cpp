// Drives a running charm_coordinator through the client API in
// src/rescale/coord_client.h, playing every process of a job:
//   - 4 initial members register; each gets its launcher rank as nodeId;
//   - a COMMIT kills member 1: survivors 0,2,3 become 0,1,2, member 1 gets DIE;
//   - two newcomers register and one exits; a COMMIT asking for 2 admits the
//     live one as node 3 (the dead one and the missing second are skipped);
//   - a COMMIT kills node 1 again, which renumbers the newcomer from 3 to 2;
//   - barriers over epochs 0 and 3; refused requests close their connection
//     and leave the coordinator running.
// With --push-reconfig (the coordinator's option) the survivors must get
// RECONFIG with their new nodeIds; without it they must get nothing.
//
// Usage: coordinator_test_client HOST PORT [--push-reconfig]

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <thread>
#include <vector>

#include "rescale/coord_client.h"

using namespace cmi::coord;

namespace {

const char *g_host;
int g_port;

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "coordinator_test: FAIL at line %d: %s\n",      \
              __LINE__, #cond);                                       \
      exit(1);                                                        \
    }                                                                 \
  } while (0)

int connectOne() {
  int fd = connect_blocking(g_host, g_port);
  CHECK(fd >= 0);
  // No reply in this test takes more than a moment; a missing one fails the
  // read instead of hanging the test.
  set_io_timeout(fd, 10);
  return fd;
}

// The membership expected, as addresses in nodeId order.
bool sameMembers(const std::vector<Member> &m,
                 const std::vector<std::string> &addrs) {
  if (m.size() != addrs.size()) return false;
  for (size_t i = 0; i < m.size(); ++i)
    if (m[i].nodeId != i || m[i].address != addrs[i]) return false;
  return true;
}

// True once the coordinator has closed fd (and sent nothing first).
bool closedByPeer(int fd) {
  Frame f = read_frame(fd);
  return f.type == 0;
}

// True if nothing is waiting to be read on fd within the given time.
bool nothingArrives(int fd, int ms) {
  pollfd p = {fd, POLLIN, 0};
  return poll(&p, 1, ms) == 0;
}

// A survivor's view after a COMMIT, as the RECONFIG push gives it.
void expectReconfig(int fd, const ClusterView &before, uint32_t newId,
                    const std::vector<std::string> &addrs) {
  ClusterView after;
  bool gotDie = true;
  CHECK(await_reconfig_or_die(fd, before, &after, &gotDie));
  CHECK(!gotDie);
  CHECK(after.nodeId == newId);
  CHECK(after.epoch == before.epoch + 1);
  CHECK(sameMembers(after.members, addrs));
}

void expectDie(int fd, const ClusterView &before) {
  ClusterView ignored;
  bool gotDie = false;
  CHECK(!await_reconfig_or_die(fd, before, &ignored, &gotDie));
  CHECK(gotDie);
}

// Every fd enters the barrier at once (each from its own thread, since the
// call blocks until all have arrived).
void barrierAll(const std::vector<int> &fds, uint32_t epoch) {
  std::vector<std::thread> ts;
  std::vector<char> ok(fds.size(), 0);
  for (size_t i = 0; i < fds.size(); ++i)
    ts.emplace_back([&, i] {
      ok[i] = barrier(fds[i], epoch, static_cast<uint32_t>(i));
    });
  for (auto &t : ts) t.join();
  for (char o : ok) CHECK(o);
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 3 || argc > 4 ||
      (argc == 4 && strcmp(argv[3], "--push-reconfig") != 0)) {
    fprintf(stderr, "Usage: %s HOST PORT [--push-reconfig]\n", argv[0]);
    return 1;
  }
  g_host = argv[1];
  g_port = atoi(argv[2]);
  const bool push = argc == 4;

  // Four initial members. Registration blocks until all four are in.
  const int N = 4;
  std::vector<int> fd(N);
  std::vector<std::string> addr(N);
  std::vector<ClusterView> v0(N);
  for (int i = 0; i < N; ++i) {
    fd[i] = connectOne();
    addr[i] = "proc-" + std::to_string(i);
  }
  {
    std::vector<std::thread> ts;
    std::vector<char> ok(N, 0);
    for (int i = N - 1; i >= 0; --i)  // out of rank order on purpose
      ts.emplace_back([&, i] {
        ok[i] = register_initial(fd[i], i, addr[i].data(),
                                 static_cast<uint32_t>(addr[i].size()), &v0[i]);
      });
    for (auto &t : ts) t.join();
    for (int i = 0; i < N; ++i) {
      CHECK(ok[i]);
      CHECK(v0[i].nodeId == static_cast<uint32_t>(i));
      CHECK(v0[i].epoch == 0);
      CHECK(sameMembers(v0[i].members, addr));
    }
  }
  fprintf(stderr, "registered 4 initial members\n");

  // Refused: a second registration for a taken rank, and a frame header that
  // claims more than kMaxFrameBytes (what a stray HTTP request looks like).
  {
    int late = connectOne();
    ClusterView ignored;
    CHECK(!register_initial(late, 1, "x", 1, &ignored));
    close(late);
    int junk = connectOne();
    const char req[] = "GET / HTTP/1.0\r\n\r\n";
    CHECK(write_all(junk, req, sizeof(req) - 1));
    CHECK(closedByPeer(junk));
    close(junk);
    uint32_t pending = 99;
    CHECK(query_pending(fd[0], &pending));
    CHECK(pending == 0);
  }

  barrierAll(fd, 0);

  // COMMIT 1: member 1 leaves. 0,2,3 -> 0,1,2.
  ClusterView v1;
  Delta d1;
  CHECK(commit(fd[0], v0[0], {1}, 0, &v1, &d1));
  CHECK(v1.nodeId == 0 && v1.epoch == 1);
  CHECK(sameMembers(v1.members, {"proc-0", "proc-2", "proc-3"}));
  CHECK(d1.epoch == 1 && d1.killedOldIds == std::vector<uint32_t>{1});
  CHECK(d1.added.empty());
  expectDie(fd[1], v0[1]);
  close(fd[1]);
  if (push) {
    expectReconfig(fd[2], v0[2], 1, {"proc-0", "proc-2", "proc-3"});
    expectReconfig(fd[3], v0[3], 2, {"proc-0", "proc-2", "proc-3"});
  } else {
    CHECK(nothingArrives(fd[2], 100));
    CHECK(nothingArrives(fd[3], 100));
  }
  fprintf(stderr, "commit 1: killed node 1, survivors renumbered\n");

  // Two newcomers; the second exits before any COMMIT.
  int nc = connectOne();
  int gone = connectOne();
  ClusterView snap;
  CHECK(register_newcomer(nc, "new-0", 5, &snap));
  CHECK(snap.epoch == 1);
  CHECK(sameMembers(snap.members, {"proc-0", "proc-2", "proc-3"}));
  CHECK(register_newcomer(gone, "new-1", 5, &snap));
  uint32_t pending = 0;
  CHECK(query_pending(fd[0], &pending));
  CHECK(pending == 2);
  close(gone);

  // COMMIT 2: ask for 2; only the live newcomer joins, as node 3.
  ClusterView v2;
  Delta d2;
  CHECK(commit(fd[0], v1, {}, 2, &v2, &d2));
  CHECK(v2.nodeId == 0 && v2.epoch == 2);
  const std::vector<std::string> m2 = {"proc-0", "proc-2", "proc-3", "new-0"};
  CHECK(sameMembers(v2.members, m2));
  CHECK(d2.killedOldIds.empty() && d2.added.size() == 1);
  CHECK(d2.added[0].nodeId == 3 && d2.added[0].address == "new-0");
  ClusterView ncView;
  CHECK(await_integrate(nc, &ncView));
  CHECK(ncView.nodeId == 3 && ncView.epoch == 2);
  CHECK(sameMembers(ncView.members, m2));
  ClusterView s2 = v1, s3 = v1;  // the survivors' views at epoch 1
  s2.nodeId = 1;
  s3.nodeId = 2;
  if (push) {
    expectReconfig(fd[2], s2, 1, m2);
    expectReconfig(fd[3], s3, 2, m2);
  } else {
    CHECK(nothingArrives(fd[2], 100));
    CHECK(nothingArrives(fd[3], 100));
  }
  CHECK(query_pending(fd[0], &pending));
  CHECK(pending == 0);
  fprintf(stderr, "commit 2: admitted 1 newcomer as node 3\n");

  // COMMIT 3: node 1 (proc-2) leaves; the newcomer moves from 3 to 2.
  ClusterView v3;
  Delta d3;
  CHECK(commit(fd[0], v2, {1}, 0, &v3, &d3));
  const std::vector<std::string> m3 = {"proc-0", "proc-3", "new-0"};
  CHECK(v3.nodeId == 0 && v3.epoch == 3);
  CHECK(sameMembers(v3.members, m3));
  s2.epoch = s3.epoch = 2;
  s2.members = s3.members = v2.members;
  expectDie(fd[2], s2);
  close(fd[2]);
  if (push) {
    expectReconfig(fd[3], s3, 1, m3);
    expectReconfig(nc, ncView, 2, m3);
  } else {
    CHECK(nothingArrives(fd[3], 100));
    CHECK(nothingArrives(nc, 100));
  }
  fprintf(stderr, "commit 3: killed node 1, newcomer renumbered to 2\n");

  barrierAll({fd[0], fd[3], nc}, 3);

  // Refused: a COMMIT for a past epoch closes the initiator's connection.
  ClusterView stale;
  CHECK(!commit(fd[0], v2, {}, 0, &stale));
  close(fd[0]);
  close(fd[3]);
  close(nc);

  printf("coordinator_test: PASS\n");
  return 0;
}
