// Drives a running charm_coordinator through the client API in
// src/rescale/coord_client.h, playing process 0 of a job and the newcomers:
//   - registrations and queries with a wrong token, and an over-long address,
//     are refused; before the job registers, a query says it has not started;
//   - a connection sends part of a frame and then one byte every 0.5 s; the
//     coordinator (started with --io-timeout 1) drops it, and the job, which
//     registers meanwhile, gets its reply; a frame of the job itself that
//     takes longer than --io-timeout is accepted;
//   - a second job is refused, and so are frames of another protocol version;
//   - of three newcomers one exits; a query lists the other two in order;
//     COMMIT admits them, named in the other order, with the numbers and the
//     table it gives;
//   - a COMMIT that names one that has gone, one admitted before, or the same
//     one twice admits none, and the one that still waits can be admitted
//     afterwards;
//   - a COMMIT from another process, and malformed requests, are refused.
// run_coordinator.sh checks that each refusal was made for its reason.
//
// With "fds", under a low open-file limit: the job registers, then more idle
// connections are opened than the coordinator has descriptors for; some must
// be refused, and the job's queries must still be answered.
//
// With "ended": when process 0's connection closes, a waiting newcomer is
// refused, and so are later requests.
//
// With "givenup": the coordinator is stopped, process 0 sends a COMMIT and
// closes its connection, and the coordinator goes on. It must not admit the
// newcomer.
//
// Usage: coordinator_test_client HOST PORT [fds|ended|givenup <coordinator's pid>]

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

// True if the coordinator closed fd without sending anything first. A
// receive that times out (the coordinator ignored the request) is false.
bool closedByPeer(int fd) {
  char b;
  ssize_t n = recv(fd, &b, 1, 0);
  return n == 0 || (n < 0 && errno == ECONNRESET);
}

// Whether the coordinator has closed fd, without waiting.
bool closedNow(int fd) {
  char b;
  ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
  return n == 0 || (n < 0 && errno == ECONNRESET);
}

// Bytes that have arrived on fd and are not read yet; -1 if it is closed.
int pending(int fd) {
  char b[64];
  ssize_t n = recv(fd, b, sizeof(b), MSG_PEEK | MSG_DONTWAIT);
  return n > 0 ? (int)n : n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
}

// Sends one frame on a fresh connection and checks that the coordinator
// closes the connection in answer.
bool refused(uint32_t type, const std::vector<uint8_t> &p) {
  int fd = connectOne();
  const bool r = send_frame(fd, type, p) && closedByPeer(fd);
  close(fd);
  return r;
}

// REGISTER_JOB (with arguments) and REGISTER_NEWCOMER; without addr,
// QUERY_WAITING and QUERY_JOB.
std::vector<uint8_t> payload(const std::string &token,
                             const char *addr = nullptr,
                             const char *arguments = nullptr) {
  std::vector<uint8_t> p;
  put_bytes(p, token.data(), static_cast<uint32_t>(token.size()));
  for (const char *bytes : {addr, arguments})
    if (bytes) put_bytes(p, bytes, static_cast<uint32_t>(strlen(bytes)));
  return p;
}

int job(const char *addr) {
  int fd = connectOne();
  CHECK(register_job(fd, g_token, addr, static_cast<uint32_t>(strlen(addr)),
                     std::string("-a\0+b", 5)));
  return fd;
}

int newcomer(const char *addr) {
  int fd = connectOne();
  CHECK(register_newcomer(fd, g_token, addr,
                          static_cast<uint32_t>(strlen(addr))));
  return fd;
}

bool integrated(int fd, uint32_t nodeId, uint32_t numNodes,
                const std::string &table) {
  uint32_t id, n;
  std::string t;
  return await_integrate(fd, &id, &n, &t) && id == nodeId && n == numNodes &&
         t == table;
}

int fdExhaustion() {
  int j = job("only");
  std::vector<int> idle;
  for (int i = 0; i < 40; ++i) idle.push_back(connectOne());
  // The second query is handled in a later poll() round than the first, and
  // each round ends by accepting every queued connection, so by its reply
  // every idle connection has been accepted or refused.
  WaitingView w;
  CHECK(query_waiting(j, g_token, &w));
  CHECK(query_waiting(j, g_token, &w));
  int closed = 0;
  for (int x : idle) closed += closedNow(x);
  fprintf(stderr, "%d of %zu idle connections refused\n", closed, idle.size());
  CHECK(closed > 0 && closed < static_cast<int>(idle.size()));
  // Still serving, with the refused connections' descriptors free again.
  for (int x : idle) close(x);
  CHECK(query_waiting(j, g_token, &w) && w.waiting.empty());
  close(newcomer("new"));
  close(j);
  printf("coordinator_test: PASS\n");
  return 0;
}

int jobEnded() {
  int j = job("zero");
  int nc = newcomer("new");
  WaitingView w;
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 1);
  CHECK(!closedNow(nc));
  close(j);
  CHECK(closedByPeer(nc));
  close(nc);
  CHECK(refused(QUERY_WAITING, payload(g_token)));
  CHECK(refused(QUERY_JOB, payload(g_token)));
  CHECK(refused(REGISTER_NEWCOMER, payload(g_token, "late")));
  CHECK(refused(REGISTER_JOB, payload(g_token, "again", "")));
  printf("coordinator_test: PASS\n");
  return 0;
}

int aborted() {
  int j = job("zero"), m = connectOne(), nc = newcomer("new");
  CHECK(watch(m, g_token));
  WaitingView w;
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 1);
  // not a member yet
  CHECK(refused(ABORT, payload("why")));
  CHECK(commit(j, 2, "table", 5, {w.waiting[0].id}));
  CHECK(integrated(nc, 1, 2, "table"));
  std::string text;
  report_abort(nc, std::string(kMaxTextBytes + 9, 'x').c_str());
  CHECK(await_job_aborted(m, &text) && text.size() == kMaxTextBytes);
  close(nc);
  close(m);
  close(j);
  printf("coordinator_test: PASS\n");
  return 0;
}

int givenUp(pid_t coordinator) {
  int j = job("zero");
  int nc = newcomer("new");
  WaitingView w;
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 1);
  CHECK(kill(coordinator, SIGSTOP) == 0);
  std::vector<uint8_t> p;
  put_u32(p, 2);
  put_bytes(p, "table", 5);
  put_u32_vec(p, {w.waiting[0].id});
  CHECK(send_frame(j, COMMIT, p));
  close(j);
  CHECK(kill(coordinator, SIGCONT) == 0);
  CHECK(closedByPeer(nc));
  close(nc);
  printf("coordinator_test: PASS\n");
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  const std::string mode = argc > 3 ? argv[3] : "";
  if (argc < 3 || (argc > 3 && mode != "fds" && mode != "ended" &&
                   mode != "aborted" &&
                   (mode != "givenup" || argc != 5))) {
    fprintf(stderr, "Usage: %s HOST PORT [fds|ended|aborted|givenup PID]\n", argv[0]);
    return 1;
  }
  g_host = argv[1];
  g_port = atoi(argv[2]);
  const char *tok = getenv("CHARM_COORDINATOR_TOKEN");
  CHECK(tok && *tok);
  g_token = tok;
  if (mode == "fds") return fdExhaustion();
  if (mode == "ended") return jobEnded();
  if (mode == "aborted") return aborted();
  if (mode == "givenup") return givenUp(atoi(argv[4]));

  // Refused before the job registers: a stranger taking its place (which would
  // lock the job out) or joining, without the token, and an address over
  // kMaxAddressBytes.
  const std::string big(kMaxAddressBytes + 1, 'a');
  CHECK(refused(REGISTER_JOB, payload(g_token + "x", "stranger", "")));
  CHECK(refused(REGISTER_NEWCOMER, payload("", "stranger")));
  CHECK(refused(QUERY_WAITING, payload(g_token + "x")));
  CHECK(refused(REGISTER_JOB, payload(g_token, big.c_str(), "")));
  CHECK(refused(REGISTER_JOB, payload(g_token, "no arguments")));
  CHECK(refused(REGISTER_NEWCOMER, payload(g_token, big.c_str())));
  CHECK(refused(QUERY_JOB, payload(g_token + "x")));
  WaitingView w;
  JobView v;
  {
    int x = connectOne();
    CHECK(query_job(x, g_token, &v));
    CHECK(!v.started && v.address.empty() && v.arguments.empty());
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
  const int j = job("proc-0");
  const double took = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - t0).count();
  fprintf(stderr, "registration took %.2f s beside the slow client\n", took);
  dripper.join();
  CHECK(dripClosed);

  // The job's own frame may take longer than --io-timeout.
  {
    const std::vector<uint8_t> q = payload(g_token);
    std::vector<uint8_t> h;
    put_u32(h, static_cast<uint32_t>(4 + q.size()));
    put_u32(h, QUERY_WAITING ^ (kProtocolVersion << 16));
    CHECK(write_all(j, h.data(), h.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(write_all(j, q.data(), q.size()));
    CHECK(read_frame(j).type == QUERY_WAITING_REPLY);
  }

  // Refused: a frame header that claims more than kMaxFrameBytes (what a
  // stray HTTP request looks like), a second job, a type of another version of
  // the protocol, a COMMIT from another process, a payload that is too short.
  {
    int junk = connectOne();
    const char req[] = "GET / HTTP/1.0\r\n\r\n";
    CHECK(write_all(junk, req, sizeof(req) - 1));
    CHECK(closedByPeer(junk));
    close(junk);
  }
  CHECK(refused(REGISTER_JOB, payload(g_token, "second", "")));
  CHECK(refused(QUERY_WAITING ^ ((kProtocolVersion ^ (kProtocolVersion + 1))
                                 << 16), payload(g_token)));
  {
    std::vector<uint8_t> p;
    put_u32(p, 2);
    put_bytes(p, "t", 1);
    put_u32_vec(p, {});
    CHECK(refused(COMMIT, p));
    p = payload(g_token);
    put_u32(p, 9);  // claims 9 bytes, none follow
    CHECK(refused(REGISTER_NEWCOMER, p));
  }

  // Three newcomers; one exits. On loopback its close reaches the coordinator
  // before the query.
  const int a = newcomer("new-a"), gone = newcomer("new-b"), c = newcomer("new-c");
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 3);
  const uint32_t goneId = w.waiting[1].id;
  close(gone);
  CHECK(query_waiting(j, g_token, &w));
  CHECK(w.waiting.size() == 2);
  CHECK(query_job(c, g_token, &v) && v.started && v.address == "proc-0" &&
        v.arguments == std::string("-a\0+b", 5));
  CHECK(w.waiting[0].address == "new-a" && w.waiting[1].address == "new-c");
  const uint32_t ida = w.waiting[0].id, idc = w.waiting[1].id;

  // Process 0 as a member, and one without the token.
  CHECK(refused(WATCH, payload(g_token + "x")));
  const int m = connectOne();
  CHECK(watch(m, g_token));

  // Admitted: c as 3 and a as 4 of 5. a leaves, which nobody is told.
  CHECK(commit(j, 5, "table-1", 7, {idc, ida}));
  CHECK(integrated(c, 3, 5, "table-1") && integrated(a, 4, 5, "table-1"));
  CHECK(leave(a));
  close(a);
  CHECK(query_waiting(j, g_token, &w) && w.waiting.empty());
  CHECK(pending(m) == 0 && pending(c) == 0);

  // Not admitted: d with one that has gone, with one already admitted, twice.
  const int d = newcomer("new-d");
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 1);
  const uint32_t idd = w.waiting[0].id;
  CHECK(!commit(j, 7, "table-2", 7, {idd, goneId}));
  CHECK(!commit(j, 7, "table-2", 7, {idd, idc}));
  CHECK(!commit(j, 7, "table-2", 7, {idd, idd}));
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 1);
  CHECK(commit(j, 6, "table-3", 7, {idd}));
  CHECK(integrated(d, 5, 6, "table-3"));

  // c ends without LEAVE: d and process 0 are told, once. Then none is
  // admitted.
  const int e = newcomer("new-e");
  CHECK(query_waiting(j, g_token, &w) && w.waiting.size() == 1);
  std::string text;
  close(c);
  CHECK(await_job_aborted(d, &text) && await_job_aborted(m, &text));
  CHECK(text.find("without exiting") != std::string::npos);
  report_abort(d, "late");
  CHECK(!commit(j, 7, "table-4", 7, {w.waiting[0].id}));
  CHECK(pending(m) == 0);
  close(d);
  close(e);
  close(m);
  close(j);

  printf("coordinator_test: PASS\n");
  return 0;
}
