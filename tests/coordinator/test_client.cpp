// Drives a running charm_coordinator (started with --initial-size 4) through
// the client API in src/rescale/coord_client.h, playing every process of a
// job:
//   - registrations with a wrong token (both kinds) and an over-long address
//     are refused;
//   - a connection sends part of a frame and then one byte every 0.5 s; the
//     coordinator (started with --io-timeout 1) drops it, and 4 initial
//     members, which register meanwhile out of rank order, get their reply;
//   - COMMIT 1 kills node 1: survivors 0,2,3 become 0,1,2; node 1 gets DIE;
//     a registration for the freed rank 3 is then refused;
//   - two newcomers register and one exits; QUERY_WAITING lists the live one
//     (and, before the members registered, said the job has 0 members);
//     COMMIT 2, asking for 2, admits it as node 3;
//   - COMMIT 3 kills node 1 again, which renumbers the newcomer from 3 to 2;
//   - node 1 asking to kill itself is refused;
//   - COMMIT 4 kills nodes 2 and 1 (given unsorted) and admits two
//     newcomers, numbered from the survivor count (1 and 2);
//   - COMMIT 5 comes from node 2 and kills node 0; the initiator becomes 1;
//   - malformed and foreign requests are refused, and COMMIT 6 still works;
//   - a COMMIT for a past epoch, and one that keeps a member whose connection
//     is closed, are refused.
// run_coordinator.sh checks that each refusal was made for its reason.
//
// With "fds", against a coordinator started with --initial-size 1 under a low
// open-file limit: one member registers, then more idle connections are
// opened than the coordinator has descriptors for; some must be refused, and
// the member's COMMITs must still be answered.
//
// With "ended", against a coordinator started with --initial-size 2: when one
// member's connection closes, a waiting newcomer still waits; when the last
// one closes, it is refused, and so are later requests.
//
// With "givenup": the coordinator is stopped, the only member sends a COMMIT
// and closes its connection, and the coordinator goes on. It must not admit the
// newcomer.
//
// Usage: coordinator_test_client HOST PORT [fds|ended|givenup <coordinator's pid>]
// The token is taken from CHARM_COORDINATOR_TOKEN, as a job's process would.

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "rescale/coord_client.h"

using namespace cmi::coord;

namespace {

const char *g_host;
int g_port;
std::string g_token;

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

// True if the coordinator closed fd without sending anything first. A
// receive that times out (the coordinator ignored the request) is false.
bool closedByPeer(int fd) {
  char b;
  ssize_t n = recv(fd, &b, 1, 0);
  return n == 0 || (n < 0 && errno == ECONNRESET);
}

// Sends one frame on a fresh connection, or on fd, and checks that the
// coordinator closes the connection in answer.
bool refused(int fd, uint32_t type, const std::vector<uint8_t> &p) {
  return send_frame(fd, type, p) && closedByPeer(fd);
}

std::vector<uint8_t> registerInitialPayload(const std::string &token,
                                            uint32_t rank,
                                            const std::string &addr) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  put_u32(p, rank);
  put_bytes(p, addr.data(), static_cast<uint32_t>(addr.size()));
  return p;
}

std::vector<uint8_t> newcomerPayload(const std::string &token,
                                     const std::string &addr) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  put_bytes(p, addr.data(), static_cast<uint32_t>(addr.size()));
  return p;
}

std::vector<uint8_t> commitPayload(uint32_t epoch,
                                   const std::vector<uint32_t> &kills) {
  std::vector<uint8_t> p;
  put_u32(p, epoch);
  put_u32_vec(p, kills);
  put_u32(p, 0);
  return p;
}

int newcomer(const std::string &addr) {
  int fd = connectOne();
  CHECK(register_newcomer(fd, g_token, addr.data(),
                          static_cast<uint32_t>(addr.size())));
  return fd;
}

ClusterView as(const ClusterView &v, uint32_t nodeId) {
  ClusterView out = v;
  out.nodeId = nodeId;
  return out;
}

// Whether the coordinator has closed fd, without waiting.
bool closedNow(int fd) {
  char b;
  ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
  return n == 0 || (n < 0 && errno == ECONNRESET);
}

int fdExhaustion() {
  ClusterView v0;
  int m = connectOne();
  CHECK(register_initial(m, g_token, 0, "only", 4, &v0));
  std::vector<int> idle;
  for (int i = 0; i < 40; ++i) idle.push_back(connectOne());
  // The second COMMIT is handled in a later poll() round than the first, and
  // each round ends by accepting every queued connection, so by its reply
  // every idle connection has been accepted or refused.
  ClusterView v1, v2;
  CHECK(commit(m, v0, {}, 0, &v1));
  CHECK(commit(m, v1, {}, 0, &v2));
  int closed = 0;
  for (int x : idle) closed += closedNow(x);
  fprintf(stderr, "%d of %zu idle connections refused\n", closed, idle.size());
  CHECK(closed > 0 && closed < static_cast<int>(idle.size()));
  // Still serving, with the refused connections' descriptors free again.
  for (int x : idle) close(x);
  ClusterView v3;
  CHECK(commit(m, v2, {}, 0, &v3) && v3.epoch == 3);
  close(m);
  printf("coordinator_test: PASS\n");
  return 0;
}

std::vector<uint8_t> tokenPayload(const std::string &token) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  return p;
}

int givenUp(pid_t coordinator) {
  int m = connectOne();
  ClusterView v;
  CHECK(register_initial(m, g_token, 0, "only", 4, &v));
  int nc = newcomer("new");
  WaitingView w;
  CHECK(query_waiting(m, g_token, &w) && w.addresses.size() == 1);
  CHECK(kill(coordinator, SIGSTOP) == 0);
  std::vector<uint8_t> p;
  put_u32(p, v.epoch);
  put_u32_vec(p, {});
  put_u32(p, 1);
  CHECK(send_frame(m, COMMIT, p));
  close(m);
  CHECK(kill(coordinator, SIGCONT) == 0);
  CHECK(closedByPeer(nc));
  close(nc);
  printf("coordinator_test: PASS\n");
  return 0;
}

int jobEnded() {
  int m[2] = {connectOne(), connectOne()};
  ClusterView v0, v1;
  bool ok = false;
  std::thread other(
      [&] { ok = register_initial(m[1], g_token, 1, "one", 3, &v1); });
  CHECK(register_initial(m[0], g_token, 0, "zero", 4, &v0));
  other.join();
  CHECK(ok);
  int nc = newcomer("new");
  WaitingView w;
  CHECK(query_waiting(m[0], g_token, &w) && w.addresses.size() == 1);
  close(m[0]);
  // On loopback m[0]'s close reaches the coordinator before this request.
  CHECK(query_waiting(m[1], g_token, &w));
  CHECK(w.numMembers == 2 && w.addresses.size() == 1 && !closedNow(nc));
  close(m[1]);
  CHECK(closedByPeer(nc));
  close(nc);
  int x = connectOne();
  CHECK(refused(x, QUERY_WAITING, tokenPayload(g_token)));
  close(x);
  x = connectOne();
  CHECK(refused(x, REGISTER_NEWCOMER, newcomerPayload(g_token, "late")));
  close(x);
  printf("coordinator_test: PASS\n");
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  const std::string mode = argc > 3 ? argv[3] : "";
  if (argc < 3 || (argc > 3 && mode != "fds" && mode != "ended" &&
                   (mode != "givenup" || argc != 5))) {
    fprintf(stderr, "Usage: %s HOST PORT [fds|ended|givenup PID]\n", argv[0]);
    return 1;
  }
  g_host = argv[1];
  g_port = atoi(argv[2]);
  const char *tok = getenv("CHARM_COORDINATOR_TOKEN");
  CHECK(tok && *tok);
  g_token = tok;
  if (mode == "fds") return fdExhaustion();
  if (mode == "ended") return jobEnded();
  if (mode == "givenup") return givenUp(atoi(argv[4]));

  // Four initial members. Registration blocks until all four are in.
  const int N = 4;
  std::vector<int> fd(N);
  std::vector<std::string> addr(N);
  std::vector<ClusterView> v0(N);
  // Refused before the members register: a stranger taking rank 0 (which
  // would lock the real rank 0 out) or joining as a newcomer without the
  // token, and an address over kMaxAddressBytes.
  {
    int x = connectOne();
    CHECK(refused(x, REGISTER_INITIAL,
                  registerInitialPayload(g_token + "x", 0, "stranger")));
    close(x);
    x = connectOne();
    CHECK(refused(x, REGISTER_NEWCOMER, newcomerPayload("", "stranger")));
    close(x);
    x = connectOne();
    CHECK(refused(x, REGISTER_INITIAL,
                  registerInitialPayload(
                      g_token, 0, std::string(kMaxAddressBytes + 1, 'a'))));
    close(x);
    x = connectOne();
    CHECK(refused(x, QUERY_WAITING, tokenPayload(g_token + "x")));
    close(x);
    x = connectOne();
    WaitingView w;
    CHECK(query_waiting(x, g_token, &w));
    CHECK(w.numMembers == 0 && w.member0.empty() && w.addresses.empty());
    close(x);
  }

  // A slow client: it registers as a newcomer (so the coordinator has taken
  // its connection and is idle), sends the header of a second frame and one
  // payload byte, then one byte every 0.5 s. The coordinator is inside that
  // frame from then on, and accepts nothing until it gives up; with
  // --io-timeout 1 that is 1 s after the header, however the bytes trickle.
  std::atomic<bool> dripClosed(false);
  std::thread dripper;
  {
    int d = newcomer("slow");
    std::vector<uint8_t> h;
    put_u32(h, 4 + 100);  // claims 100 payload bytes
    put_u32(h, REGISTER_NEWCOMER);
    h.push_back(0);
    CHECK(write_all(d, h.data(), h.size()));
    dripper = std::thread([d, &dripClosed] {
      for (int i = 0; i < 30 && !dripClosed; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        char b = 0;
        if (!write_all(d, &b, 1) || closedNow(d)) dripClosed = true;
      }
      close(d);
    });
  }
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < N; ++i) {
    fd[i] = connectOne();
    addr[i] = "proc-" + std::to_string(i);
  }
  {
    std::vector<std::thread> ts;
    std::vector<char> ok(N, 0);
    for (int i = N - 1; i >= 0; --i)  // out of rank order on purpose
      ts.emplace_back([&, i] {
        ok[i] = register_initial(fd[i], g_token, i, addr[i].data(),
                                 static_cast<uint32_t>(addr[i].size()), &v0[i]);
      });
    for (auto &t : ts) t.join();
    double took = std::chrono::duration<double>(
                      std::chrono::steady_clock::now() - t0).count();
    fprintf(stderr, "initial registration took %.2f s beside the slow client\n",
            took);
    for (int i = 0; i < N; ++i) {
      CHECK(ok[i]);
      CHECK(v0[i].nodeId == static_cast<uint32_t>(i));
      CHECK(v0[i].epoch == 0);
      CHECK(sameMembers(v0[i].members, addr));
    }
  }
  dripper.join();
  CHECK(dripClosed);
  fprintf(stderr, "registered 4 initial members\n");

  // Refused: a frame header that claims more than kMaxFrameBytes (what a
  // stray HTTP request looks like).
  {
    int junk = connectOne();
    const char req[] = "GET / HTTP/1.0\r\n\r\n";
    CHECK(write_all(junk, req, sizeof(req) - 1));
    CHECK(closedByPeer(junk));
    close(junk);
  }

  // COMMIT 1: node 1 leaves. 0,2,3 -> 0,1,2.
  ClusterView v1;
  Delta d1;
  CHECK(commit(fd[0], v0[0], {1}, 0, &v1, &d1));
  const std::vector<std::string> m1 = {"proc-0", "proc-2", "proc-3"};
  CHECK(v1.nodeId == 0 && v1.epoch == 1 && sameMembers(v1.members, m1));
  CHECK(d1.epoch == 1 && d1.killedOldIds == std::vector<uint32_t>{1});
  CHECK(d1.added.empty());
  CHECK(await_die(fd[1]));
  close(fd[1]);

  // Refused: REGISTER_INITIAL for rank 3, free after the shrink. Accepted, it
  // would bring the membership back to 4 and send REGISTER_INITIAL_REPLY to
  // every member.
  {
    int late = connectOne();
    CHECK(refused(late, REGISTER_INITIAL,
                  registerInitialPayload(g_token, 3, "x")));
    close(late);
  }
  fprintf(stderr, "commit 1: killed node 1, survivors renumbered\n");

  // Two newcomers; the second exits before any COMMIT.
  int nc = newcomer("new-0");
  int gone = newcomer("new-1");
  close(gone);
  // Wait for a refusal on another connection. On loopback gone's close
  // reaches the coordinator before this request, so it is handled in the
  // same poll() round or an earlier one, before the COMMIT below.
  {
    int x = connectOne();
    CHECK(refused(x, 99, {}));
    close(x);
  }

  WaitingView w;
  CHECK(query_waiting(fd[0], g_token, &w));
  CHECK(w.numMembers == 3 && w.member0 == "proc-0");
  CHECK(w.addresses == std::vector<std::string>{"new-0"});

  // COMMIT 2: ask for 2; only the live newcomer joins, as node 3.
  ClusterView v2;
  Delta d2;
  CHECK(commit(fd[0], v1, {}, 2, &v2, &d2));
  const std::vector<std::string> m2 = {"proc-0", "proc-2", "proc-3", "new-0"};
  CHECK(v2.nodeId == 0 && v2.epoch == 2 && sameMembers(v2.members, m2));
  CHECK(d2.killedOldIds.empty() && d2.added.size() == 1);
  CHECK(d2.added[0].nodeId == 3 && d2.added[0].address == "new-0");
  ClusterView ncView;
  CHECK(await_integrate(nc, &ncView));
  CHECK(ncView.nodeId == 3 && ncView.epoch == 2);
  CHECK(sameMembers(ncView.members, m2));
  fprintf(stderr, "commit 2: admitted 1 newcomer as node 3\n");

  // COMMIT 3: node 1 (proc-2) leaves; the newcomer moves from 3 to 2.
  ClusterView v3;
  CHECK(commit(fd[0], v2, {1}, 0, &v3));
  const std::vector<std::string> m3 = {"proc-0", "proc-3", "new-0"};
  CHECK(v3.nodeId == 0 && v3.epoch == 3 && sameMembers(v3.members, m3));
  CHECK(await_die(fd[2]));
  close(fd[2]);
  fprintf(stderr, "commit 3: killed node 1, newcomer renumbered to 2\n");

  // Refused: node 1 (proc-3) asks to kill itself. Its connection is closed,
  // so COMMIT 4 also kills a member that is already gone (no DIE to send).
  CHECK(refused(fd[3], COMMIT, commitPayload(3, {1})));
  close(fd[3]);

  // COMMIT 4: two kills, given unsorted, and two admissions. The survivors
  // are {proc-0}, so the newcomers are 1 and 2 (from S = 1, not from the old
  // size 3).
  int na = newcomer("new-a");
  int nb = newcomer("new-b");
  ClusterView v4;
  Delta d4;
  CHECK(commit(fd[0], v3, {2, 1}, 2, &v4, &d4));
  const std::vector<std::string> m4 = {"proc-0", "new-a", "new-b"};
  CHECK(v4.nodeId == 0 && v4.epoch == 4 && sameMembers(v4.members, m4));
  CHECK((d4.killedOldIds == std::vector<uint32_t>{1, 2}));
  CHECK(d4.added.size() == 2 && d4.added[0].nodeId == 1 &&
        d4.added[1].nodeId == 2);
  CHECK(await_die(nc));
  close(nc);
  ClusterView va, vb;
  CHECK(await_integrate(na, &va) && va.nodeId == 1 && va.epoch == 4 &&
        sameMembers(va.members, m4));
  CHECK(await_integrate(nb, &vb) && vb.nodeId == 2 && vb.epoch == 4 &&
        sameMembers(vb.members, m4));
  fprintf(stderr, "commit 4: killed 2, admitted 2 as nodes 1 and 2\n");

  // COMMIT 5 from node 2 (new-b): node 0 leaves; the initiator becomes 1.
  ClusterView v5;
  CHECK(commit(nb, vb, {0}, 0, &v5));
  const std::vector<std::string> m5 = {"new-a", "new-b"};
  CHECK(v5.nodeId == 1 && v5.epoch == 5 && sameMembers(v5.members, m5));
  CHECK(await_die(fd[0]));
  close(fd[0]);
  fprintf(stderr, "commit 5: node 2 killed node 0 and became node 1\n");

  // Refused from strangers: a COMMIT from a non-member, an unknown type, an
  // address with its bytes missing, and an address that is too long.
  for (int kind = 0; kind < 4; ++kind) {
    int x = connectOne();
    std::vector<uint8_t> p;
    uint32_t type = REGISTER_NEWCOMER;
    put_bytes(p, g_token.data(), static_cast<uint32_t>(g_token.size()));
    if (kind == 0) {
      p = commitPayload(5, {});  // replaces the token
      type = COMMIT;
    } else if (kind == 1) {
      type = 99;
    } else if (kind == 2) {
      put_u32(p, 9);  // claims 9 bytes, none follow
    } else {
      std::string big(kMaxAddressBytes + 1, 'a');
      put_bytes(p, big.data(), static_cast<uint32_t>(big.size()));
    }
    CHECK(refused(x, type, p));
    close(x);
  }

  // COMMIT 6 from node 0 (new-a): nothing changes but the epoch.
  ClusterView v6;
  Delta d6;
  CHECK(commit(na, as(v5, 0), {}, 0, &v6, &d6));
  CHECK(v6.nodeId == 0 && v6.epoch == 6 && sameMembers(v6.members, m5));
  CHECK(d6.killedOldIds.empty() && d6.added.empty());

  // Refused: a COMMIT for a past epoch closes nb's connection. Writing on
  // that closed connection again must fail, not raise SIGPIPE.
  CHECK(refused(nb, COMMIT, commitPayload(5, {})));
  ClusterView stale;
  CHECK(!commit(nb, v5, {}, 0, &stale));
  CHECK(!commit(nb, v5, {}, 0, &stale));
  close(nb);
  // Refused: a COMMIT that keeps nb, whose connection is closed.
  CHECK(refused(na, COMMIT, commitPayload(6, {})));
  close(na);

  printf("coordinator_test: PASS\n");
  return 0;
}
