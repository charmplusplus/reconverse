/***************************************************************
  Regions and counters with origins in every locality (conv-region.h):
  PE 0 owns the regions and counters, and the origins are PE 0 itself,
  the other PEs of its process and the PEs of the other processes. Run it
  with one process (no network) or several. The argument names the case;
  it prints "<case> PASS" or aborts. owner=last makes the last PE the owner
  (with +lci_ndevices 2, a PE on the second device) in mixed, nocounter
  and get (which every PE owns a region in, and the owner coordinates).

    mixed     a piece per PE and one counter: every PE puts into its piece
              every round, at sizes from 1 byte to 64 KiB; every byte is
              checked and every round fires exactly once. Each origin's
              local counter must see every put complete
    threshold the same with puts of CmiRegionPutMessageMaxBytes() bytes and
              of one byte more, in turn: the first go in a message, the
              others as puts with signal
    signal    counter-only targets, CmiSignal from every PE, N varying per
              round (1 to 7)
    get       each PE reads, at four sizes and offsets, the regions of the
              next PE and of the PE half the job away
    nocounter puts without a counter, each to its own place; the region's
              destroy completes only once every one has landed, so its
              done callback checks every byte
    reuse     the other processes put and signal without waiting and
              detach at once; the owner destroys the counter as soon as
              they say they are done (from their detach callbacks), and
              the destroy must wait for every contribution to land: a new
              counter in the same index then sees no late one
    zero      every PE puts 0 bytes through a target with a counter and
              one without, and gets 0 bytes, whose local counter must have
              fired when CmiGet returns; the round fires once every PE's
              put has landed, and the region's destroy waits for the others
    detach_stress  half the PEs of the other processes attach, put or
              get, and detach, rounds= times each, without waiting for the
              transfer, so that the last detach of a registration finds it
              in flight and its notice waits for its completion, which runs
              on another PE, one that polls; every other cycle the next PE
              of the process does the detach. Each new attachment must have
              no transfer in flight (CmiAttachmentInFlight), reused handles
              included
    qd_remote  an origin in another process signals and puts 4 times each
              into a counter with no action: its process counts 8 created
              and none processed before they land, and the owner's process
              counts them processed where they land. From a host peer
              (+ipc), the signals through the counter area count nothing,
              nor do the puts with mem=alloc, which go through the region
              arena: they have landed when the call returns
    detach_done  the teardown that CmiRegionDestroy's rule gives for puts
              without a counter and for a counter destroyed before its last
              round fired: the origins (the PEs of the other processes, or
              every PE of a single process) put without a counter, put
              through a counter that never fires and signal it through a
              counter-only target, then detach with done callbacks (one
              CmiDetachTargets, one CmiDetachTarget) and tell the owner from
              the callbacks. The owner destroys the region and the counter
              on the last message; the region's destroy checks every byte,
              and both destroys must complete. Also run with
              +region_test_registration_delay d (error-checking builds):
              each origin's registrations are queued after the owner
              starts it and held d ms, so a destroy that completes less
              than d ms after the start, on the owner's clock, did not wait
              for them, and the case fails
    withheld  two processes on one host (+ipc), with
              +region_test_take_delay d (error-checking builds): a host
              peer completes a round (N = 1) with a CmiSignal through shared
              memory, which pushes the counter onto the owner PE's fired
              list, and detaches with a done callback that tells the owner;
              the owner, whose take of the list is held d ms, destroys the
              counter then. The destroy completes at once and must withhold
              the index: a counter created from its done callback must get
              another index. Once the take has queued the round's message
              and its handler has run, the destroyed counter's action must
              not have run, the next counter created must get the old index
              back with the next generation, and neither later counter may
              be decremented or fire
  nocounter and reuse destroy on the origins' messages sent from their
  detaches' done callbacks, as CmiRegionDestroy's rule requires for puts
  without a counter and for a counter destroyed before its last round
  fired: a message sent right after the detach could overtake the
  origin's registration, and the destroy would then not wait for it.
  Every case that passes first checks quiescence detection's counts: each
  process installs a QD hook, and the owner adds up created and processed
  over the processes, which must balance once the case is done.
  mem= chooses the regions' memory: create (CmiRegionCreate of the test's
  own memory, the default), alloc (CmiRegionAlloc) or both. With both,
  mixed, threshold, nocounter and reuse use one region of each kind with
  the same counter, and get gives every other PE a region of each kind;
  zero, detach_done and qd_remote have one region, CmiRegionAlloc's with
  alloc or both.
  With +ipc and two processes on one host, CmiRegionAlloc's regions are in
  the owner's region arena, which the other process copies into directly,
  and CmiRegionCreate's are reached through the network in shm mode (through
  xpmem in xpmem mode), so one counter then receives, in one round,
  contributions from its own PE, from another PE of its process, through
  shared memory and through the network. A run given +ipc whose processes
  are not all on one host (a launcher that puts them on different nodes)
  prints "<case> SKIP" and exits: such a case needs a host peer.
    contribute  owner-side contributions (CmiCounterContribute) in rounds
              that also take a signal from every PE; a partly filled round
              at the destroy, whose unconsumed contribution QD counts
    contribute_destroy  (two processes, the owner's with two PEs or more;
              puts as messages: +nordma, +put_message_max_bytes or LCW)
              the owner contributes 1 to a counter with no action, an
              origin in the other process puts once through the counter's
              target and detaches with a done callback, and the owner
              destroys the region and the counter on the message from it,
              while its PE works through a backlog that the put waits
              behind; both destroys must complete only after the put's data
              is in place, the owner's contribution not standing in for it
    landed    CmiCounterLanded and CmiRegionLandedUncounted: every PE puts
              through a counter with no action, puts without a counter and
              signals; the owner, which learns of the landings only from the
              counts, waits until they reach every contribution and every
              put without a counter from another process, and checks every
              byte
    late_registration  (error-checking builds, under
              +region_test_registration_delay d) region_counter_local's
              case with the origin in the other process: registrations, or
              with +region_test_notice_first notices, that reach the owner
              after their objects' destroys are dropped, and do not count
              for the new objects in the same slot and index
    move      CmiCounterMove and CmiCounterCreateFrom between processes:
              in round 2 the even PEs' signals land, the counter migrates
              to the last PE, and the odd PEs complete the round there through
              a new target; round numbers, landed counts (from 0 after the
              migration) and QD continue, and round 3 runs on the new PE
    late_move  late_registration with the counter ended by CmiCounterMove
    inflight  CmiAttachmentInFlight: puts and gets of 1 MiB through one
              attachment to the owner's region; the count stays between
              the transfers issued less those completed (the local
              counter's landed count) and those issued, another attachment
              to the same region counts 0, and 0 means every completion
              has run. Puts as messages (+nordma) and transfers within the
              process or through the region arena must never be seen in
              flight; how many puts with signal and gets were seen is
              reported
    reuse_inflight  (two processes, gets as a request and a reply: +nordma
              or LCW) a handle detached with a get in flight is not given
              to a new attachment until the get has completed, and comes
              back at 0 after it
  These must abort (the CTest entry matches the message):
    count_remote  a remote origin's second contribution before the re-arm
                  (error-checking builds)
    stale_remote  a signal from another process through a target whose
                  counter was destroyed
    detach_all_remote  an origin in another process keeps putting while the
                  owner destroys the region with CMI_DESTROY_DETACH_ALL
    stale_peer    the same from a host peer (+ipc): the peer attaches again
                  to the destroyed counter's target, once a new counter has
                  its index, and its CmiSignal checks the line through
                  shared memory
 ****************************************************************/

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "converse.h"
#include "conv-region.h"

static const char *g_mode = "";
static int g_rounds = 1000;
static bool g_ownerLast = false; // owner=last
static bool g_ipc = false;       // +ipc
// +region_test_registration_delay, read here as well (the library reads it
// too): detach_done checks its destroys against it
static int g_regDelayMs = 0;
// +region_test_take_delay, likewise: withheld times its steps against it
static int g_takeDelayMs = 0;
// the PE that owns the case's objects and coordinates it
static int owner() { return g_ownerLast ? CmiNumPes() - 1 : 0; }
enum MemKind { MEM_CREATE, MEM_ALLOC, MEM_BOTH };
static MemKind g_mem = MEM_CREATE;
static const int kSizes[] = {1, 8, 64, 65, 256, 4096, 8200, 65536};
static const int kNumSizes = sizeof(kSizes) / sizeof(kSizes[0]);
static const int kPiece = 65536;

enum Op { OP_ATTACH, OP_DETACH, OP_SIGNAL, OP_ACK, OP_GO, OP_SETUP, OP_END,
          OP_POLL, OP_STEP, OP_HANDOFF, OP_QD, OP_SPIN };

struct Ctl {
  char core[CmiMsgHeaderSizeBytes];
  int op, slot, round, ack, from, tag, arg;
  CmiTarget t, t2, t3;
  CmiAttachment h[2]; // OP_HANDOFF: attachments for this PE to detach
  long long created, processed; // OP_QD's answer: this process's counts
  CmiCounterState cs; // move: a counter's state
};

CpvDeclare(int, ctlIdx);
CpvDeclare(int, movedIdx);

struct PeData {
  std::vector<CmiAttachment> atts;
  std::vector<unsigned char> buf, buf2, dst;
  CmiCounter local = nullptr;
  int completions = 0, issued = 0;
  CmiRegion region = nullptr;
  unsigned char *mem = nullptr;
  CmiTarget t, t2; // detach_stress
  long gets = 0;
  int detachDones = 0; // detach_done
  bool ownMem = false; // mem is the test's, not CmiRegionAlloc's
  // inflight, on an origin: the gets' local counter (local is the puts'),
  // the phase (0 puts, 1 gets), the most seen in flight, the puts' most
  CmiCounter local2 = nullptr;
  int phase = 0, seen = 0, maxPut = 0;
};
CpvDeclare(PeData *, pd);

static void fail(const char *fmt, ...) {
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiAbort("region_counter_mixed %s FAIL on PE %d: %s\n", g_mode, CmiMyPe(), s);
}

// QD's counts, per process (the hook is process-wide)
static std::atomic<long long> g_qdCreated{0}, g_qdProcessed{0};
static void qdHook(int created, int processed) {
  g_qdCreated += created;
  g_qdProcessed += processed;
}
static const char *g_passWhat = nullptr;
static int g_qdAnswers = 0;
static long long g_qdSumCreated = 0, g_qdSumProcessed = 0;

static void send(int pe, struct Ctl *m);
static struct Ctl *newCtl(int op);

// The case is done: ask every process for its QD counts, then pass.
static void pass(const char *what) {
  g_passWhat = what;
  for (int n = 0; n < CmiNumNodes(); n++) send(CmiNodeFirst(n), newCtl(OP_QD));
}

static void qdAnswer(Ctl *m) {
  g_qdSumCreated += m->created;
  g_qdSumProcessed += m->processed;
  if (++g_qdAnswers < CmiNumNodes()) return;
  if (g_qdSumCreated != g_qdSumProcessed)
    fail("QD: created %lld, processed %lld over %d processes", g_qdSumCreated,
         g_qdSumProcessed, CmiNumNodes());
  CmiPrintf("region_counter_mixed %s PASS: %d processes, %d PEs; %s; QD "
            "balanced at %lld\n", g_mode, CmiNumNodes(), CmiNumPes(),
            g_passWhat, g_qdSumCreated);
  CmiExit(0);
}

static unsigned char pat(int round, int origin, size_t i) {
  return (unsigned char)(round * 131 + origin * 31 + i * 7 + 1);
}

static void fill(unsigned char *p, int round, int origin, size_t from, size_t n) {
  for (size_t i = 0; i < n; i++) p[i] = pat(round, origin, from + i);
}

static void expect(const unsigned char *p, int round, int origin, size_t from,
                   size_t n, const char *what) {
  for (size_t i = 0; i < n; i++)
    if (p[i] != pat(round, origin, from + i))
      fail("%s: byte %zu is %d, expected %d (round %d, origin %d)", what,
           from + i, p[i], pat(round, origin, from + i), round, origin);
}

static int npes() { return CmiNumPes(); }

static Ctl *newCtl(int op) {
  Ctl *m = (Ctl *)CmiAlloc(sizeof(Ctl));
  memset((char *)m + CmiMsgHeaderSizeBytes, 0,
         sizeof(Ctl) - CmiMsgHeaderSizeBytes);
  m->op = op;
  m->from = CmiMyPe();
  CmiSetHandler(m, CpvAccess(ctlIdx));
  return m;
}

static void send(int pe, Ctl *m) { CmiSyncSendAndFree(pe, sizeof(Ctl), m); }

static void sendOp(int pe, int op, int slot, const CmiTarget *t, int ack,
                   int round = 0, int arg = 0) {
  Ctl *m = newCtl(op);
  m->slot = slot;
  if (t) m->t = *t;
  m->ack = ack;
  m->round = round;
  m->arg = arg;
  send(pe, m);
}

static void ack0(int tag, int round = 0, const CmiTarget *t = nullptr,
                 int slot = 0) {
  Ctl *m = newCtl(OP_ACK);
  m->tag = tag;
  m->round = round;
  m->slot = slot;
  if (t) m->t = *t;
  send(owner(), m);
}

static CmiAttachment &att(int slot) {
  auto &v = CpvAccess(pd)->atts;
  if ((int)v.size() <= slot) v.resize(slot + 1, nullptr);
  return v[slot];
}

static CmiAttachment attOf(Ctl *m) {
  CmiAttachment &a = att(m->slot);
  if (a == nullptr) a = CmiAttachTarget(&m->t);
  return a;
}

static unsigned char *buf(size_t n, int which = 0) {
  auto &b = which == 0 ? CpvAccess(pd)->buf : CpvAccess(pd)->buf2;
  if (b.size() < n) b.resize(n);
  return b.data();
}

// The regions of a case: n of them, of the kinds mem= asks for, each of
// bytes. Memory from CmiRegionAlloc is freed when the destroy completes;
// the test's own memory stays until the end.
struct Reg {
  CmiRegion r = nullptr;
  unsigned char *mem = nullptr;
  bool alloc = false;
  std::vector<unsigned char> own;
  std::vector<CmiTarget> t;
};
static int numRegs() { return g_mem == MEM_BOTH ? 2 : 1; }
static void makeReg(Reg &g, size_t bytes, bool alloc) {
  g.alloc = alloc;
  if (alloc) {
    g.mem = (unsigned char *)CmiRegionAlloc(bytes, CMI_MEM_HOST, 0, 0, &g.r);
    memset(g.mem, 0, bytes);
  } else {
    g.own.assign(bytes, 0);
    g.mem = g.own.data();
    g.r = CmiRegionCreate(g.mem, bytes, CMI_MEM_HOST, 0, 0);
  }
}
// the i-th of a case's regions: CmiRegionAlloc's first with both
static bool allocAt(int i) {
  return g_mem == MEM_ALLOC || (g_mem == MEM_BOTH && i == 0);
}

static void (*g_onAck)(Ctl *) = nullptr;
static void (*g_onCtl)(Ctl *) = nullptr;

static void ctlHandler(void *vmsg) {
  Ctl *m = (Ctl *)vmsg;
  switch (m->op) {
  case OP_ATTACH:
    attOf(m);
    break;
  case OP_DETACH: {
    CmiAttachment &a = att(m->slot);
    if (a != nullptr) {
      CmiDetachTarget(a, nullptr, nullptr);
      a = nullptr;
    }
    break;
  }
  case OP_SIGNAL:
    if (CmiSignal(attOf(m)) != CMI_REGION_OK) fail("CmiSignal");
    break;
  case OP_ACK:
    if (m->tag == OP_QD) qdAnswer(m);
    else g_onAck(m);
    break;
  case OP_QD: {
    Ctl *r = newCtl(OP_ACK);
    r->tag = OP_QD;
    r->created = g_qdCreated.load();
    r->processed = g_qdProcessed.load();
    send(m->from, r);
    break;
  }
  default:
    g_onCtl(m);
    CmiFree(m);
    return;
  }
  if (m->ack && m->op != OP_ACK) ack0(m->op, m->round, nullptr, m->slot);
  CmiFree(m);
}

// ----------------------------------------------------------------- mixed
namespace mixed {
std::vector<Reg> regs;
CmiCounter c;
int round, acks, dones;
long ipcSent;         // messages the origins sent through the IPC pool
char passWhat[160];
// threshold: puts of exactly CmiRegionPutMessageMaxBytes() bytes and of one
// byte more, in turn; each process computes the same sizes
bool thresholdMode = false;
int size(int rr) {
  if (!thresholdMode) return kSizes[rr % kNumSizes];
  size_t limit = CmiRegionPutMessageMaxBytes();
  if (limit + 1 > (size_t)kPiece) fail("the limit %zu is past a piece", limit);
  return (int)limit + (rr % 2 == 0 ? 1 : 0);
}
// origin o's pattern in region i
int originOf(int o, int i) { return o + i * npes(); }
void sendRound(int rr) {
  for (int o = 0; o < npes(); o++) {
    Ctl *m = newCtl(OP_GO);
    m->slot = o;
    m->round = rr;
    m->t = regs[0].t[o];
    if (regs.size() > 1) {
      m->t2 = regs[1].t[o];
      m->arg = 1;
    }
    send(o, m);
  }
}
void allDone(void *) {
  if (++dones < (int)regs.size() + 1) return;
  snprintf(passWhat, sizeof(passWhat), "%s; %ld messages through the IPC pool",
           thresholdMode
               ? "puts of the message limit and one byte more, in every locality"
               : "same PE, same process and other processes in every round",
           ipcSent);
  pass(passWhat);
}
void onRound(void *, CmiCounter) {
  for (size_t i = 0; i < regs.size(); i++)
    for (int o = 0; o < npes(); o++)
      expect(regs[i].mem + (size_t)o * kPiece, round, originOf(o, (int)i), 0,
             size(round), "piece");
  if (round == g_rounds) {
    for (int o = 0; o < npes(); o++) sendOp(o, OP_END, o, nullptr, 0);
    return;
  }
  round++;
  CmiCounterRearm(c, npes() * (int)regs.size());
  sendRound(round);
}
void onLocal(void *, CmiCounter) { CpvAccess(pd)->completions++; }
void putOne(int slot, const CmiTarget &t, int round, int origin, int which) {
  PeData *p = CpvAccess(pd);
  CmiAttachment &a = att(slot);
  if (a == nullptr) a = CmiAttachTarget(&t);
  int n = size(round);
  unsigned char *b = buf(n, which);
  fill(b, round, origin, 0, n);
  int rc = CmiPut(a, 0, b, n, nullptr, p->local, nullptr);
  if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
  p->issued++;
}
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_GO) {
    if (p->local == nullptr)
      p->local = CmiCounterCreate(1, CmiCounterActionFn(onLocal, nullptr),
                                  CMI_COUNTER_AUTO_REARM);
    // a buffer per region: a put with signal reads its source until its
    // local completion
    putOne(m->slot, m->t, m->round, originOf(m->slot, 0), 0);
    if (m->arg)
      putOne(m->slot + npes(), m->t2, m->round, originOf(m->slot, 1), 1);
  } else if (m->op == OP_END || m->op == OP_POLL) {
    // every source completion has run before the detach
    if (p->completions < p->issued) {
      sendOp(CmiMyPe(), OP_POLL, m->slot, nullptr, 0);
      return;
    }
    if (p->completions != p->issued)
      fail("%d source completions for %d puts", p->completions, p->issued);
    for (int s : {m->slot, m->slot + npes()})
      if (att(s) != nullptr) {
        CmiDetachTarget(att(s), nullptr, nullptr);
        att(s) = nullptr;
      }
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    p->local = nullptr;
    Ctl *a = newCtl(OP_ACK);
    a->tag = OP_END;
    a->arg = (int)CmiIpcMessagesSent(); // through the shared-memory pool
    send(owner(), a);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_END) ipcSent += m->arg;
  if (m->tag == OP_END && ++acks == npes()) {
    for (Reg &g : regs) CmiRegionDestroy(g.r, 0, allDone, nullptr);
    CmiCounterDestroy(c, 0, allDone, nullptr);
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void thresholdHooks() {
  thresholdMode = true;
  hooks();
}
void start() {
  if (thresholdMode)
    CmiPrintf("region_counter_mixed threshold: puts of %zu and %zu bytes\n",
              CmiRegionPutMessageMaxBytes(), CmiRegionPutMessageMaxBytes() + 1);
  regs.resize(numRegs());
  // one counter for every region: the round is every PE's put into each
  c = CmiCounterCreate(npes() * (int)regs.size(),
                       CmiCounterActionFn(onRound, nullptr), 0);
  for (size_t i = 0; i < regs.size(); i++) {
    Reg &g = regs[i];
    makeReg(g, (size_t)npes() * kPiece, allocAt((int)i));
    for (int o = 0; o < npes(); o++) {
      CmiRegionAddPiece(g.r, (size_t)o * kPiece, kPiece, nullptr, 0);
      g.t.push_back(CmiTargetMake(g.r, o, c));
    }
  }
  round = 1;
  sendRound(1);
}
} // namespace mixed

// ---------------------------------------------------------------- signal
namespace sig {
CmiCounter c;
CmiTarget t;
int round, actions, acks;
int N(int r) { return 1 + r % 7; }
void sendRound(int r) {
  for (int i = 0; i < N(r); i++) sendOp((i * 3 + r) % npes(), OP_SIGNAL, 0, &t, 0);
}
void done(void *) {
  if (actions != g_rounds) fail("%d actions for %d rounds", actions, g_rounds);
  pass("each round fired once");
}
void onRound(void *, CmiCounter) {
  actions++;
  if (CmiCounterValue(c) != 0 || actions != round)
    fail("action %d in round %d, value %d", actions, round, CmiCounterValue(c));
  if (round == g_rounds) {
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 1);
    return;
  }
  round++;
  CmiCounterRearm(c, N(round));
  sendRound(round);
}
void onAck(Ctl *) {
  if (++acks == npes()) CmiCounterDestroy(c, 0, done, nullptr);
}
void hooks() { g_onAck = onAck; }
void start() {
  c = CmiCounterCreate(N(1), CmiCounterActionFn(onRound, nullptr), 0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  round = 1;
  sendRound(1);
}
} // namespace sig

// ------------------------------------------------------------------- get
namespace getm {
const int kGets = 4;
const int kGetSize[kGets] = {1, 64, 4096, 65536 - 128};
const int kGetOffset[kGets] = {0, 7, 100, 128};
int got, ended;
int other(int which) {
  return which == 0 ? (CmiMyPe() + 1) % npes()
                    : (CmiMyPe() + npes() / 2) % npes();
}
void onGot(void *, CmiCounter) {
  PeData *p = CpvAccess(pd);
  size_t off = 0;
  for (int w = 0; w < 2; w++)
    for (int g = 0; g < kGets; g++) {
      expect(p->dst.data() + off, 0, other(w), kGetOffset[g], kGetSize[g], "get");
      off += kGetSize[g];
    }
  ack0(OP_GO);
}
void ownerDone(void *) {
  PeData *p = CpvAccess(pd);
  if (p->ownMem) free(p->mem);
  ack0(OP_END);
}
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_SETUP) {
    // with mem=both, the even PEs' regions from CmiRegionAlloc
    if (g_mem == MEM_ALLOC || (g_mem == MEM_BOTH && CmiMyPe() % 2 == 0)) {
      p->mem = (unsigned char *)CmiRegionAlloc(kPiece, CMI_MEM_HOST, 0, 0,
                                               &p->region);
    } else {
      p->mem = (unsigned char *)malloc(kPiece); // freed after the destroy
      p->ownMem = true;
      p->region = CmiRegionCreate(p->mem, kPiece, CMI_MEM_HOST, 0, 0);
    }
    fill(p->mem, 0, CmiMyPe(), 0, kPiece);
    CmiTarget t = CmiTargetMake(p->region, CMI_PIECE_ALL, nullptr);
    // to the PEs that read it: the one before, and the one half the job away
    sendOp((CmiMyPe() + npes() - 1) % npes(), OP_GO, 0, &t, 0);
    sendOp((CmiMyPe() + npes() - npes() / 2) % npes(), OP_GO, 1, &t, 0);
  } else if (m->op == OP_GO) {
    attOf(m);
    if (att(0) == nullptr || att(1) == nullptr) return; // both targets first
    size_t total = 0;
    for (int g = 0; g < kGets; g++) total += kGetSize[g];
    p->dst.assign(2 * total, 0);
    p->local = CmiCounterCreate(2 * kGets, CmiCounterActionFn(onGot, nullptr), 0);
    size_t off = 0;
    for (int w = 0; w < 2; w++)
      for (int g = 0; g < kGets; g++) {
        if (CmiGet(p->dst.data() + off, kGetSize[g], nullptr, att(w),
                   kGetOffset[g], p->local, nullptr) != CMI_REGION_OK)
          fail("CmiGet");
        off += kGetSize[g];
      }
  } else if (m->op == OP_END) {
    CmiDetachTarget(att(0), nullptr, nullptr);
    CmiDetachTarget(att(1), nullptr, nullptr);
    att(0) = att(1) = nullptr;
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    CmiRegionDestroy(p->region, 0, ownerDone, nullptr);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO && ++got == npes()) {
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_END, 0, nullptr, 0);
  } else if (m->tag == OP_END && ++ended == npes()) {
    pass("gets from the next PE's region and from one half the job away");
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_SETUP, 0, nullptr, 0);
}
} // namespace getm

// ------------------------------------------------------------- nocounter
namespace nocount {
const int kPuts = 64, kBytes = 512;
std::vector<Reg> regs;
int acks, dones, polls;
size_t at(int o, int k) { return ((size_t)o * kPuts + k) * kBytes; }
bool landed(const Reg &g) {
  for (int o = 0; o < npes(); o++)
    for (int k = 0; k < kPuts; k++)
      for (int i = 0; i < kBytes; i++)
        if (g.mem[at(o, k) + i] != pat(k, o, i)) return false;
  return true;
}
void check(const Reg &g, const char *what) {
  for (int o = 0; o < npes(); o++)
    for (int k = 0; k < kPuts; k++)
      expect(g.mem + at(o, k), k, o, 0, kBytes, what);
}
void regionDone(void *arg) {
  Reg *g = (Reg *)arg;
  if (!g->alloc) check(*g, "a put without a counter, after the destroy");
  if (++dones == (int)regs.size())
    pass("the destroy waited for every put without a counter");
}
// CmiRegionAlloc's memory is freed when the destroy completes, so its puts
// are checked before: they have landed when CmiPut returns through shared
// memory, and land at poll time through the network
void destroyAll(void *, double) {
  for (Reg &g : regs)
    if (g.alloc && !landed(g) && ++polls < 10000) {
      CcdCallFnAfter(destroyAll, nullptr, 1.0);
      return;
    }
  for (Reg &g : regs) {
    if (g.alloc) check(g, "a put without a counter, before the destroy");
    CmiRegionDestroy(g.r, 0, regionDone, &g);
  }
}
CmiAttachment putAll(const CmiTarget &t, int origin) {
  CmiAttachment a = CmiAttachTarget(&t);
  // the sources stay untouched until the end: a put with no local counter
  // may still be reading its source after CmiPut returns
  unsigned char *b = buf((size_t)kPuts * kBytes);
  for (int k = 0; k < kPuts; k++) {
    fill(b + (size_t)k * kBytes, k, origin, 0, kBytes);
    if (CmiPut(a, (size_t)k * kBytes, b + (size_t)k * kBytes, kBytes, nullptr,
               nullptr, nullptr) != CMI_REGION_OK)
      fail("CmiPut");
  }
  return a;
}
// Puts without a counter: the owner may destroy only on a message sent from
// the detach's done callback (CmiRegionDestroy, point 2). A message sent
// right after the detach can overtake this process's registration, and the
// destroy then completes without waiting for these puts.
void detached(void *) { ack0(OP_GO); }
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a[2];
  int n = 0;
  a[n++] = putAll(m->t, m->slot);
  if (m->arg) a[n++] = putAll(m->t2, m->slot);
  CmiDetachTargets(a, n, detached, nullptr);
}
void onAck(Ctl *) {
  if (++acks == npes()) destroyAll(nullptr, 0);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  regs.resize(numRegs());
  for (size_t i = 0; i < regs.size(); i++) {
    makeReg(regs[i], (size_t)npes() * kPuts * kBytes, allocAt((int)i));
    for (int o = 0; o < npes(); o++) {
      CmiRegionAddPiece(regs[i].r, at(o, 0), (size_t)kPuts * kBytes, nullptr, 0);
      regs[i].t.push_back(CmiTargetMake(regs[i].r, o, nullptr));
    }
  }
  for (int o = 0; o < npes(); o++) {
    Ctl *m = newCtl(OP_GO);
    m->slot = o;
    m->t = regs[0].t[o];
    if (regs.size() > 1) {
      m->t2 = regs[1].t[o];
      m->arg = 1;
    }
    send(o, m);
  }
}
} // namespace nocount

// ----------------------------------------------------------------- reuse
namespace reuse {
const int kEach = 200;
std::vector<Reg> regs;
CmiCounter c, c2;
CmiTarget tc, t2; // on PE 0
int acks, origins, dones;
void never(void *, CmiCounter) {
  fail("a contribution of the destroyed counter reached the counter that "
       "reused its index");
}
void finish(void *, double) {
  CmiCounterDestroy(c2, 0, nullptr, nullptr);
  pass("the destroy waited for every contribution in flight");
}
void bothDone() {
  if (++dones < (int)regs.size() + 1) return;
  // the index again, with a new generation; a late contribution of the old
  // counter would decrement it
  c2 = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, c2);
  if (t2.counterIndex != tc.counterIndex || t2.counterGen != tc.counterGen + 1)
    fail("the new counter has index %u generation %u, not %u and %u",
         t2.counterIndex, t2.counterGen, tc.counterIndex, tc.counterGen + 1);
  CcdCallFnAfter(finish, nullptr, 50.0);
}
void regionDone(void *) { bothDone(); }
void counterDone(void *) { bothDone(); }
void detached(void *) { ack0(OP_GO); }
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  // m->t: a piece of the first region, and with m->arg m->t3 one of the
  // second; m->t2: the counter alone
  CmiAttachment ar[2] = {CmiAttachTarget(&m->t),
                         m->arg ? CmiAttachTarget(&m->t3) : nullptr};
  CmiAttachment as = CmiAttachTarget(&m->t2);
  // one source, never changed: puts with no local counter read it later
  unsigned char *b = buf(kSizes[kNumSizes - 1]);
  fill(b, 0, CmiMyPe(), 0, kSizes[kNumSizes - 1]);
  for (int k = 0; k < kEach; k++) {
    if (CmiPut(ar[m->arg ? k % 2 : 0], 0, b, kSizes[k % kNumSizes], nullptr,
               nullptr, nullptr) != CMI_REGION_OK)
      fail("CmiPut");
    if (CmiSignal(as) != CMI_REGION_OK) fail("CmiSignal");
  }
  // the counter is destroyed before its last round fired: the owner may
  // destroy only on a message sent from the detach's done callback
  // (CmiRegionDestroy, point 2); the contributions may still be in flight
  // then, and the destroys must wait for them
  CmiAttachment v[3] = {ar[0], as, ar[1]};
  CmiDetachTargets(v, ar[1] != nullptr ? 3 : 2, detached, nullptr);
}
void onAck(Ctl *) {
  if (++acks < origins) return;
  for (Reg &g : regs) CmiRegionDestroy(g.r, 0, regionDone, nullptr);
  CmiCounterDestroy(c, 0, counterDone, nullptr);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  // the PEs of the other processes, or every PE of a single process
  std::vector<int> pes;
  for (int pe = 0; pe < npes(); pe++)
    if (CmiNumNodes() == 1 || CmiNodeOf(pe) != CmiMyNode()) pes.push_back(pe);
  origins = (int)pes.size();
  const size_t piece = kSizes[kNumSizes - 1];
  c = CmiCounterCreate(1 << 30, CmiCounterActionFn(never, nullptr), 0);
  tc = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  regs.resize(numRegs());
  for (size_t i = 0; i < regs.size(); i++) {
    makeReg(regs[i], (size_t)npes() * piece, allocAt((int)i));
    for (size_t k = 0; k < pes.size(); k++) {
      CmiRegionAddPiece(regs[i].r, (size_t)pes[k] * piece, piece, nullptr, 0);
      regs[i].t.push_back(CmiTargetMake(regs[i].r, (int)k, c));
    }
  }
  for (size_t k = 0; k < pes.size(); k++) {
    Ctl *m = newCtl(OP_GO);
    m->t = regs[0].t[k];
    m->t2 = tc;
    if (regs.size() > 1) {
      m->t3 = regs[1].t[k];
      m->arg = 1;
    }
    send(pes[k], m);
  }
}
} // namespace reuse

// ------------------------------------------------------------------ zero
namespace zero {
const int kPieceBytes = 64;
Reg reg;
CmiRegion r;
CmiCounter c;
int acks, dones;
void done(void *) {
  if (++dones == 2) pass("zero-byte puts and gets in every locality");
}
void onRound(void *, CmiCounter) {
  for (int o = 0; o < npes(); o++) sendOp(o, OP_END, 0, nullptr, 0);
}
void onCtl(Ctl *m) {
  if (m->op == OP_GO) {
    CmiAttachment a = attOf(m); // a piece with the counter
    CmiAttachment &b = att(1);  // the same piece, no counter
    b = CmiAttachTarget(&m->t2);
    CmiCounter L = CmiCounterCreate(1, CmiCounterActionNone(), 0);
    unsigned char *dummy = buf(1);
    int rc = CmiGet(dummy, 0, nullptr, a, 0, L, nullptr);
    if (rc != CMI_REGION_OK) fail("CmiGet returned %d", rc);
    if (CmiCounterValue(L) != 0)
      fail("a zero-byte get had not completed when CmiGet returned");
    CmiCounterDestroy(L, 0, nullptr, nullptr);
    rc = CmiPut(b, kPieceBytes, dummy, 0, nullptr, nullptr, nullptr);
    if (rc == CMI_REGION_OK)
      rc = CmiPut(a, kPieceBytes, dummy, 0, nullptr, nullptr, nullptr);
    if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
  } else if (m->op == OP_END) {
    CmiAttachment v[2] = {att(0), att(1)};
    CmiDetachTargets(v, 2, nullptr, nullptr);
    att(0) = att(1) = nullptr;
    ack0(OP_END);
  }
}
void onAck(Ctl *m) {
  if (m->tag != OP_END || ++acks < npes()) return;
  CmiRegionDestroy(r, 0, done, nullptr);
  CmiCounterDestroy(c, 0, done, nullptr);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  // mem=alloc: from the region arena with +ipc, so that a host peer's
  // zero-byte puts and get go through shared memory
  makeReg(reg, (size_t)npes() * kPieceBytes, allocAt(0));
  r = reg.r;
  c = CmiCounterCreate(npes(), CmiCounterActionFn(onRound, nullptr), 0);
  for (int o = 0; o < npes(); o++) {
    CmiRegionAddPiece(r, (size_t)o * kPieceBytes, kPieceBytes, nullptr, 0);
    Ctl *m = newCtl(OP_GO);
    m->t = CmiTargetMake(r, o, c);
    m->t2 = CmiTargetMake(r, o, nullptr);
    send(o, m);
  }
}
} // namespace zero

// --------------------------------------------------------- detach_stress
// Half the PEs of each other process (even ranks) run the cycles; the others
// only poll, so that a cycle's completions run on another PE than its
// detach. Each cycling PE has a region of its own: a piece that its puts
// with a counter fill (a counter with no action, shared by every region),
// then an area for its puts without a counter, then one it reads. A cycle
// attaches to two targets of it, issues one transfer (every eighth cycle,
// one of each kind), waits up to 210 us, about when the transfer completes,
// and detaches; odd cycles hand the attachments to the next PE of the
// process, which detaches them. The registration ends with most cycles, and
// the next cycle registers again.
namespace dstress {
const int kBytes = 16384;
const int32_t kBig = 1 << 30;
std::vector<CmiRegion> regions;
CmiCounter c;
int origins, acks, dones;
void spinUs(int us) {
  double end = CmiWallTimer() + us * 1e-6;
  while (CmiWallTimer() < end) {
  }
}
int nextPeOfProcess() {
  int first = CmiNodeFirst(CmiMyNode());
  return first + (CmiMyPe() - first + 1) % CmiMyNodeSize();
}
void detachBoth(CmiAttachment a, CmiAttachment b, bool batch) {
  if (batch) {
    CmiAttachment v[2] = {a, b};
    CmiDetachTargets(v, 2, nullptr, nullptr);
  } else {
    CmiDetachTarget(a, nullptr, nullptr);
    CmiDetachTarget(b, nullptr, nullptr);
  }
}
void cycle(PeData *p, int k) {
  CmiAttachment a = CmiAttachTarget(&p->t), b = CmiAttachTarget(&p->t2);
  // a handle comes back for reuse after 4096 detaches, and only with no
  // transfer of its last attachment still in flight
  if (CmiAttachmentInFlight(a) != 0 || CmiAttachmentInFlight(b) != 0)
    fail("a new attachment has %d and %d transfers in flight",
         CmiAttachmentInFlight(a), CmiAttachmentInFlight(b));
  unsigned char *src = buf(kBytes); // filled once; read until local completion
  int kind = k % 8 == 7 ? -1 : k % 3;
  int rc = CMI_REGION_OK;
  if (kind < 0 || kind == 0)
    rc = CmiPut(a, 0, src, kBytes, nullptr, nullptr, nullptr);
  if (rc == CMI_REGION_OK && (kind < 0 || kind == 1))
    rc = CmiPut(b, kBytes, src, kBytes, nullptr, nullptr, nullptr);
  if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
  if (kind < 0 || kind == 2) {
    rc = CmiGet(p->dst.data(), kBytes, nullptr, b, 2 * kBytes, p->local,
                nullptr);
    if (rc != CMI_REGION_OK) fail("CmiGet returned %d", rc);
    p->gets++;
  }
  spinUs(k % 211);
  if (k & 1) {
    Ctl *m = newCtl(OP_HANDOFF);
    m->h[0] = a;
    m->h[1] = b;
    m->round = k;
    send(nextPeOfProcess(), m);
  } else {
    detachBoth(a, b, (k & 2) != 0);
  }
}
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_GO) {
    p->t = m->t;
    p->t2 = m->t2;
    fill(buf(kBytes), 1, CmiMyPe(), 0, kBytes);
    p->dst.assign(kBytes, 0);
    p->local = CmiCounterCreate(kBig, CmiCounterActionNone(), 0);
    sendOp(CmiMyPe(), OP_STEP, 0, nullptr, 0, 0);
  } else if (m->op == OP_STEP) {
    cycle(p, m->round);
    if (m->round + 1 < g_rounds)
      sendOp(CmiMyPe(), OP_STEP, 0, nullptr, 0, m->round + 1);
    else
      sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
  } else if (m->op == OP_HANDOFF) {
    detachBoth(m->h[0], m->h[1], (m->round & 2) != 0);
  } else if (m->op == OP_POLL) {
    // every get has completed
    if (CmiCounterValue(p->local) != kBig - p->gets) {
      sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
      return;
    }
    expect(p->dst.data(), 0, CmiMyPe(), 0, kBytes, "a get");
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    p->local = nullptr;
    ack0(OP_END);
  }
}
void done(void *) {
  if (++dones == origins + 1)
    pass("attach, put, get and detach cycles with transfers in flight");
}
void destroyAll(void *, double) {
  for (CmiRegion r : regions) CmiRegionDestroy(r, 0, done, nullptr);
  CmiCounterDestroy(c, 0, done, nullptr);
}
void onAck(Ctl *m) {
  if (m->tag != OP_END || ++acks < origins) return;
  // The last cycles' registrations and notices are urgent messages sent
  // before the acknowledgements, but no message order is guaranteed, and
  // these puts have no round whose firing would show that they landed
  // (CmiRegionDestroy): wait for those messages a while. This wait is a
  // heuristic for this test only; the header's rule says an application
  // must not destroy a region that took puts without a counter this way,
  // but tell the owner from a detach callback (the detach_done case).
  CcdCallFnAfter(destroyAll, nullptr, 200.0);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  c = CmiCounterCreate(kBig, CmiCounterActionNone(), 0);
  for (int pe = 0; pe < npes(); pe++) {
    if (CmiNumNodes() > 1 ? CmiNodeOf(pe) == CmiMyNode() : pe == CmiMyPe())
      continue;
    if (CmiMyNodeSize() > 1 && CmiRankOf(pe) % 2 != 0) continue; // a poller
    CmiRegion r;
    unsigned char *mem = (unsigned char *)CmiRegionAlloc(
        3 * kBytes, CMI_MEM_HOST, 0, 0, &r);
    fill(mem + 2 * kBytes, 0, pe, 0, kBytes);
    CmiRegionAddPiece(r, 0, kBytes, nullptr, 0);
    regions.push_back(r);
    Ctl *m = newCtl(OP_GO);
    m->t = CmiTargetMake(r, 0, c);
    m->t2 = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
    send(pe, m);
  }
  origins = (int)regions.size();
}
} // namespace dstress

// ----------------------------------------------------------- detach_done
// Origin i has two pieces: puts without a counter fill the first, puts
// through the counter the second. The counter (N = 2^30, an action that
// fails) never fires; it is destroyed once every origin has said done. The
// puts are large enough to travel as puts with signal where there are
// any, so that the detach can find them in flight and its notice wait.
namespace ddone {
const int kPuts = 8, kBytes = 16384;
const int32_t kBig = 1 << 30;
Reg reg;
std::vector<int> pes;
CmiRegion r;
CmiCounter c;
int acks, dones;
double started; // on the owner: when start() sent the first OP_GO
size_t pieceBytes() { return (size_t)kPuts * kBytes; }
void never(void *, CmiCounter) { fail("the counter fired"); }
const unsigned char *pieceOf(size_t i) {
  return reg.mem + 2 * i * pieceBytes();
}
bool landed() {
  for (size_t i = 0; i < pes.size(); i++)
    for (int k = 0; k < kPuts; k++)
      for (size_t b = 0; b < (size_t)kBytes; b++)
        if (pieceOf(i)[(size_t)k * kBytes + b] != pat(k, (int)i, b) ||
            pieceOf(i)[pieceBytes() + (size_t)k * kBytes + b] !=
                pat(kPuts + k, (int)i, b))
          return false;
  return true;
}
void checkAll(const char *when) {
  char what[96];
  for (size_t i = 0; i < pes.size(); i++)
    for (int k = 0; k < kPuts; k++) {
      snprintf(what, sizeof(what), "a put without a counter, %s", when);
      expect(pieceOf(i) + (size_t)k * kBytes, k, (int)i, 0, kBytes, what);
      snprintf(what, sizeof(what), "a put through the counter, %s", when);
      expect(pieceOf(i) + pieceBytes() + (size_t)k * kBytes, kPuts + k,
             (int)i, 0, kBytes, what);
    }
}
void destroyed(void *what) {
  // every origin queued its registrations after started and they were held
  // g_regDelayMs before being sent: a destroy that waited for them cannot
  // complete earlier. Without a delay there is nothing to check.
  double ms = (CmiWallTimer() - started) * 1e3;
  if (g_regDelayMs > 0 && ms < g_regDelayMs)
    fail("the %s's destroy completed %.1f ms after the origins were started, "
         "before the registrations could arrive (held %d ms)",
         (const char *)what, ms, g_regDelayMs);
  if (++dones < 2) return;
  // CmiRegionAlloc's memory is freed when the destroy completes: checked
  // before it (destroyAll)
  if (!reg.alloc) checkAll("after the destroy");
  static char what2[256];
  int n = snprintf(what2, sizeof(what2),
                   "origins said done from their detach callbacks; the "
                   "destroys waited for every put, with and without a "
                   "counter");
  if (g_regDelayMs > 0)
    snprintf(what2 + n, sizeof(what2) - n,
             "; the second completed %.1f ms after the origins were started "
             "(registrations held %d ms)", ms, g_regDelayMs);
  pass(what2);
}
void originDetached(void *) {
  if (++CpvAccess(pd)->detachDones == 2) ack0(OP_END);
}
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  // m->t: the first piece, no counter; m->t2: the second piece, with the
  // counter; m->t3: the counter alone
  CmiAttachment aU = CmiAttachTarget(&m->t), aC = CmiAttachTarget(&m->t2),
                aS = CmiAttachTarget(&m->t3);
  // the sources stay untouched: a put with no local counter may read its
  // source until its local completion
  unsigned char *b = buf(2 * pieceBytes());
  for (int k = 0; k < kPuts; k++) {
    unsigned char *u = b + (size_t)k * kBytes;
    unsigned char *w = b + pieceBytes() + (size_t)k * kBytes;
    fill(u, k, m->slot, 0, kBytes);
    fill(w, kPuts + k, m->slot, 0, kBytes);
    int rc = CmiPut(aU, (size_t)k * kBytes, u, kBytes, nullptr, nullptr, nullptr);
    if (rc == CMI_REGION_OK)
      rc = CmiPut(aC, (size_t)k * kBytes, w, kBytes, nullptr, nullptr, nullptr);
    if (rc == CMI_REGION_OK) rc = CmiSignal(aS);
    if (rc != CMI_REGION_OK) fail("returned %d", rc);
  }
  CmiAttachment v[2] = {aU, aC};
  CmiDetachTargets(v, 2, originDetached, nullptr);
  CmiDetachTarget(aS, originDetached, nullptr);
}
int polls;
void destroyAll(void *, double) {
  // CmiRegionAlloc's memory is checked before the destroy frees it: its
  // puts have landed when CmiPut returns through shared memory, and land at
  // poll time through the network
  if (reg.alloc) {
    if (!landed() && ++polls < 10000) {
      CcdCallFnAfter(destroyAll, nullptr, 1.0);
      return;
    }
    checkAll("before the destroy");
  }
  // every origin's notices have been applied: the destroys wait for
  // everything they reported
  CmiRegionDestroy(r, 0, destroyed, (void *)"region");
  // before its last round
  CmiCounterDestroy(c, 0, destroyed, (void *)"counter");
}
void onAck(Ctl *m) {
  if (m->tag != OP_END || ++acks < (int)pes.size()) return;
  destroyAll(nullptr, 0);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  for (int pe = 0; pe < npes(); pe++)
    if (CmiNumNodes() == 1 ? pe != CmiMyPe() : CmiNodeOf(pe) != CmiMyNode())
      pes.push_back(pe);
  if (pes.empty()) fail("needs two PEs or more");
  // mem=alloc: from the region arena with +ipc, so that a host peer's puts
  // go through shared memory
  makeReg(reg, 2 * pes.size() * pieceBytes(), allocAt(0));
  r = reg.r;
  c = CmiCounterCreate(kBig, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget ts = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  started = CmiWallTimer();
  for (size_t i = 0; i < pes.size(); i++) {
    int pu = CmiRegionAddPiece(r, 2 * i * pieceBytes(), pieceBytes(), nullptr, 0);
    int pc = CmiRegionAddPiece(r, (2 * i + 1) * pieceBytes(), pieceBytes(),
                               nullptr, 0);
    Ctl *m = newCtl(OP_GO);
    m->slot = (int)i;
    m->t = CmiTargetMake(r, pu, nullptr);
    m->t2 = CmiTargetMake(r, pc, c);
    m->t3 = ts;
    send(pes[i], m);
  }
}
} // namespace ddone

// ------------------------------------------------------------- qd_remote
namespace qdr {
const int kEach = 4, kBytes = 64;
Reg reg;
CmiRegion r;
CmiCounter c;
int dones;
int originPe() { return CmiNumNodes() > 1 ? CmiNodeFirst(1) : npes() - 1; }
void done(void *) {
  if (++dones == 2) pass("contributions to a counter with no action");
}
void onCtl(Ctl *m) {
  if (m->op == OP_GO) {
    CmiAttachment a = attOf(m);
    // sources that stay untouched: a put with no local counter may read its
    // source until its local completion
    unsigned char *b = buf((size_t)kEach * kBytes);
    for (int i = 0; i < kEach; i++) {
      fill(b + (size_t)i * kBytes, 0, i, 0, kBytes);
      int rc = CmiSignal(a);
      if (rc == CMI_REGION_OK)
        rc = CmiPut(a, (size_t)i * kBytes, b + (size_t)i * kBytes, kBytes,
                    nullptr, nullptr, nullptr);
      if (rc != CMI_REGION_OK) fail("returned %d", rc);
    }
    // issued, and counted created here; processed only where they land, in
    // the owner's process (in one process, not counted at all). From a host
    // peer (+ipc), a signal through the owner's counter area, and a put into
    // the region arena (mem=alloc), have landed when the call returns and
    // are not counted either; a put into the test's own memory goes through
    // the network in shm mode (this case is not run in xpmem mode, where it
    // would go through xpmem)
    long long cr = g_qdCreated.load(), pr = g_qdProcessed.load();
    bool sameHost = CmiIpcEnabled() && CmiIpcNumPeers() > 1;
    long long want = 0;
    if (CmiNumNodes() > 1)
      want = (sameHost ? 0 : kEach) + (sameHost && allocAt(0) ? 0 : kEach);
    if (cr != want || pr != 0)
      fail("after issuing: created %lld, processed %lld in this process, "
           "expected %lld and 0", cr, pr, want);
    ack0(OP_GO);
  } else if (m->op == OP_END) {
    CmiDetachTarget(att(0), nullptr, nullptr);
    att(0) = nullptr;
    ack0(OP_END);
  } else if (m->op == OP_POLL) {
    if (CmiCounterValue(c) > 0) {
      sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
      return;
    }
    for (int i = 0; i < kEach; i++)
      expect(reg.mem + (size_t)i * kBytes, 0, i, 0, kBytes, "a put");
    sendOp(originPe(), OP_END, 0, nullptr, 0);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO) {
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
  } else if (m->tag == OP_END) {
    CmiRegionDestroy(r, 0, done, nullptr);
    CmiCounterDestroy(c, 0, done, nullptr);
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  makeReg(reg, (size_t)kEach * kBytes, allocAt(0));
  r = reg.r;
  c = CmiCounterCreate(2 * kEach, CmiCounterActionNone(), 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  sendOp(originPe(), OP_GO, 0, &t, 0);
}
} // namespace qdr

// ------------------------------------------------------------ contribute
// Owner-side contributions (CmiCounterContribute) in rounds that also take
// a signal from every PE, in every locality: N = PEs + 2, the owner
// contributing 1 before it sends the signals and 1 after. The last step
// leaves a partly filled round (the owner's 1 of N) and destroys the
// counter, which reports the unconsumed contribution: QD balances over the
// processes.
namespace contribm {
CmiCounter c;
CmiTarget t;
int round, rounds, actions, acks;
int N() { return npes() + 2; }
void sendRound() {
  CmiCounterContribute(c, 1);
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_SIGNAL, 0, &t, 0);
  CmiCounterContribute(c, 1);
}
void done(void *) {
  if (actions != rounds) fail("%d actions for %d rounds", actions, rounds);
  pass("owner-side contributions beside signals from every locality; a "
       "partly filled round at the destroy");
}
void onRound(void *, CmiCounter) {
  if (++actions != round) fail("action %d in round %d", actions, round);
  CmiCounterRearm(c, N());
  if (round == rounds) {
    CmiCounterContribute(c, 1); // a partly filled round
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 1);
    return;
  }
  round++;
  sendRound();
}
void onAck(Ctl *m) {
  if (m->tag == OP_DETACH && ++acks == npes())
    CmiCounterDestroy(c, 0, done, nullptr);
}
void hooks() { g_onAck = onAck; }
void start() {
  rounds = g_rounds < 200 ? g_rounds : 200;
  c = CmiCounterCreate(N(), CmiCounterActionFn(onRound, nullptr), 0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  round = 1;
  sendRound();
}
} // namespace contribm

// ---------------------------------------------------- contribute_destroy
// A destroy after an owner-side contribution waits for the put that a
// notice reported (rule (2) of CmiRegionDestroy's documentation). The owner
// makes R and C (N = 5, no action) in one target and contributes 1 to C.
// The origin, the first PE of process 1, attaches; then the owner's
// process's next PE queues kSpins messages of 1 ms of work each on the
// owner PE and starts the origin, which puts once, detaches with a done
// callback, and tells the owner from the callback with an urgent message.
// The put travels as a message and waits in the owner PE's queue behind the
// backlog, while the notice and the done message, both urgent, are handled
// first. The owner destroys R and C on the done message: both destroys must
// complete only once the put's data is in place, since the owner's
// contribution must not make up for the put. The case fails if the put had
// landed before the destroys were called, which would test nothing.
namespace contribDestroy {
const int kBytes = 64, kSpins = 600;
Reg reg;
CmiCounter c;
CmiAttachment a;           // on the origin
int dones, spins, spinsAtDestroy; // on the owner
int originPe() { return CmiNodeFirst(1); }
int busyPe() { return owner() + 1; }
bool landed() {
  for (int i = 0; i < kBytes; i++)
    if (reg.mem[i] != pat(1, originPe(), i)) return false;
  return true;
}
void destroyed(void *what) {
  if (!landed())
    fail("the %s's destroy completed before the put that the origin's "
         "notice reported had landed", (const char *)what);
  if (++dones < 2) return;
  expect(reg.mem, 1, originPe(), 0, kBytes, "the put");
  static char s[200];
  snprintf(s, sizeof(s), "both destroys waited for the put a notice "
           "reported, beside the owner's contribution; the put was queued "
           "behind %d of %d spins when they were called",
           kSpins - spinsAtDestroy, kSpins);
  pass(s);
}
void detached(void *) {
  Ctl *m = newCtl(OP_ACK);
  m->tag = OP_END;
  CmiSyncSendAndFreeUrgent(owner(), sizeof(Ctl), m);
}
void onCtl(Ctl *m) {
  if (m->op == OP_GO) { // the origin
    a = CmiAttachTarget(&m->t);
    ack0(OP_GO);
  } else if (m->op == OP_SETUP) { // the busy PE, in the owner's process
    for (int i = 0; i < kSpins; i++) sendOp(owner(), OP_SPIN, 0, nullptr, 0);
    sendOp(originPe(), OP_STEP, 0, nullptr, 0);
  } else if (m->op == OP_SPIN) { // the owner
    spins++;
    double end = CmiWallTimer() + 1e-3;
    while (CmiWallTimer() < end) {
    }
  } else if (m->op == OP_STEP) { // the origin
    // the source stays untouched: a put with no local counter may read it
    // until its local completion
    unsigned char *b = buf(kBytes);
    fill(b, 1, CmiMyPe(), 0, kBytes);
    if (CmiPut(a, 0, b, kBytes, nullptr, nullptr, nullptr) != CMI_REGION_OK)
      fail("CmiPut");
    CmiDetachTarget(a, detached, nullptr);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO) {
    sendOp(busyPe(), OP_SETUP, 0, nullptr, 0);
  } else if (m->tag == OP_END) {
    // the origin's notice has been applied: the destroys may be called
    if (landed())
      fail("the put had landed before the destroys were called (%d of %d "
           "spins done), so the case tested nothing; run it with puts as "
           "messages (+nordma)", spins, kSpins);
    spinsAtDestroy = spins;
    CmiRegionDestroy(reg.r, 0, destroyed, (void *)"region");
    CmiCounterDestroy(c, 0, destroyed, (void *)"counter");
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  if (CmiNumNodes() < 2 || busyPe() >= npes() ||
      CmiNodeOf(busyPe()) != CmiNodeOf(owner()))
    fail("needs two processes, the owner's with two PEs or more");
  // the test's own memory, which stays after the destroy for the checks
  makeReg(reg, kBytes, false);
  c = CmiCounterCreate(5, CmiCounterActionNone(), 0);
  Ctl *m = newCtl(OP_GO);
  m->t = CmiTargetMake(reg.r, CMI_PIECE_ALL, c);
  CmiCounterContribute(c, 1);
  send(originPe(), m);
}
} // namespace contribDestroy

// ---------------------------------------------------------------- landed
// CmiCounterLanded and CmiRegionLandedUncounted with origins in every
// locality. Each PE has two pieces of the owner's region: it puts kPuts
// times through the counter into the first, kPuts times without a counter
// into the second, and signals kPuts times; the owner contributes once.
// The counter (no action) never fires: the owner learns that everything
// has landed only from the counts, which must reach exactly every
// contribution, and every put without a counter from another process
// (one within the owner's process is not counted). Then every byte is
// checked.
namespace landedx {
const int kPuts = 4, kBytes = 16384;
const int32_t kBig = 1 << 30;
Reg reg;
CmiCounter c;
int acks, polls, dones;
size_t pieceBytes() { return (size_t)kPuts * kBytes; }
int64_t wantLanded() { return (int64_t)2 * kPuts * npes() + 1; }
uint64_t wantUncounted() {
  uint64_t n = 0;
  for (int pe = 0; pe < npes(); pe++)
    if (CmiNodeOf(pe) != CmiMyNode()) n += kPuts;
  return n;
}
unsigned char *pieceOf(int pe, int which) {
  return reg.mem + (2 * (size_t)pe + which) * pieceBytes();
}
void checkAll() {
  for (int pe = 0; pe < npes(); pe++)
    for (int k = 0; k < kPuts; k++) {
      expect(pieceOf(pe, 0) + (size_t)k * kBytes, k, pe, 0, kBytes,
             "a put through the counter");
      expect(pieceOf(pe, 1) + (size_t)k * kBytes, kPuts + k, pe, 0, kBytes,
             "a put without a counter");
    }
}
void done(void *) {
  if (++dones < 2) return;
  pass("the landed counts reached every contribution and every put without "
       "a counter from another process");
}
void poll() {
  int64_t l = CmiCounterLanded(c);
  uint64_t u = CmiRegionLandedUncounted(reg.r);
  if (l > wantLanded() || u > wantUncounted())
    fail("%lld contributions and %llu puts without a counter landed, more "
         "than the %lld and %llu made", (long long)l, (unsigned long long)u,
         (long long)wantLanded(), (unsigned long long)wantUncounted());
  if (l < wantLanded() || u < wantUncounted()) {
    if (++polls > 2000000)
      fail("only %lld of %lld contributions and %llu of %llu puts without a "
           "counter landed", (long long)l, (long long)wantLanded(),
           (unsigned long long)u, (unsigned long long)wantUncounted());
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
    return;
  }
  checkAll();
  acks = 0;
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_END, 0, nullptr, 0);
}
void onCtl(Ctl *m) {
  if (m->op == OP_POLL) {
    poll();
  } else if (m->op == OP_GO) {
    att(0) = CmiAttachTarget(&m->t);
    att(1) = CmiAttachTarget(&m->t2);
    att(2) = CmiAttachTarget(&m->t3);
    // sources that stay untouched: a put with signal reads its source until
    // its local completion
    unsigned char *b = buf(2 * pieceBytes());
    for (int k = 0; k < kPuts; k++) {
      unsigned char *w = b + (size_t)k * kBytes;
      unsigned char *u = b + pieceBytes() + (size_t)k * kBytes;
      fill(w, k, CmiMyPe(), 0, kBytes);
      fill(u, kPuts + k, CmiMyPe(), 0, kBytes);
      int rc = CmiPut(att(0), (size_t)k * kBytes, w, kBytes, nullptr, nullptr,
                      nullptr);
      if (rc == CMI_REGION_OK)
        rc = CmiPut(att(1), (size_t)k * kBytes, u, kBytes, nullptr, nullptr,
                    nullptr);
      if (rc == CMI_REGION_OK) rc = CmiSignal(att(2));
      if (rc != CMI_REGION_OK) fail("returned %d", rc);
    }
    ack0(OP_GO);
  } else if (m->op == OP_END) {
    for (int slot = 0; slot < 3; slot++) {
      CmiDetachTarget(att(slot), nullptr, nullptr);
      att(slot) = nullptr;
    }
    ack0(OP_END);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO && ++acks == npes()) {
    poll();
  } else if (m->tag == OP_END && ++acks == npes()) {
    CmiRegionDestroy(reg.r, 0, done, nullptr);
    CmiCounterDestroy(c, 0, done, nullptr);
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  makeReg(reg, 2 * (size_t)npes() * pieceBytes(), allocAt(0));
  c = CmiCounterCreate(kBig, CmiCounterActionNone(), 0);
  CmiTarget ts = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  CmiCounterContribute(c, 1);
  for (int pe = 0; pe < npes(); pe++) {
    int pc = CmiRegionAddPiece(reg.r, 2 * (size_t)pe * pieceBytes(),
                               pieceBytes(), nullptr, 0);
    int pu = CmiRegionAddPiece(reg.r, (2 * (size_t)pe + 1) * pieceBytes(),
                               pieceBytes(), nullptr, 0);
    Ctl *m = newCtl(OP_GO);
    m->t = CmiTargetMake(reg.r, pc, c);
    m->t2 = CmiTargetMake(reg.r, pu, nullptr);
    m->t3 = ts;
    send(pe, m);
  }
}
} // namespace landedx

// ---------------------------------------------------- late_registration
// region_counter_local's late_registration with the origin in the other
// process (the last PE with one process), under
// +region_test_registration_delay d (error-checking builds): the origin's
// put and signal land and fire the round, whose action destroys the region
// and the counter at once, before the origin's registrations arrive. New
// objects take the slot and index. Without +region_test_notice_first the
// origin stays attached, and its late registrations must be answered with
// detach requests and not counted for the new objects, whose destroys 3 d
// later must complete at once; with it, the origin detaches with a done
// callback after the destroys, and its notices, which arrive first, must
// be dropped and answered before the new objects' destroys, which must
// complete before the registrations arrive.
namespace latex {
// late_move: the round's action destroys the region and migrates the
// counter
bool moveMode = false;
alignas(64) unsigned char mem[64], mem2[64];
CmiRegion r, r2;
CmiCounter c, c2;
CmiTarget tr;
double t0;
int dones, dones2;
bool finished;
bool g_noticeFirst = false; // +region_test_notice_first
int originPe() { return CmiNumNodes() > 1 ? CmiNodeFirst(1) : npes() - 1; }
void lateFail(void *, double) {
  if (!finished)
    fail("the destroys of the new objects in the old slot and index did not "
         "complete: a late registration or notice of the old ones was "
         "counted for them");
}
void finish(void *, double) {
  pass(g_noticeFirst
           ? "late notices were dropped and answered, before their "
             "registrations; the new objects in the same slot and index "
             "did not wait for them"
           : "late registrations were answered with detach requests and not "
             "counted for the new objects in the same slot and index");
}
void newDone(void *) {
  if (++dones2 < 2) return;
  finished = true;
  if (!g_noticeFirst) {
    sendOp(originPe(), OP_END, 0, nullptr, 0);
    return;
  }
  if (CmiWallTimer() - t0 >= g_regDelayMs * 1e-3)
    fail("the new objects' destroys completed %.1f ms after the attach, not "
         "before the registrations (held %d ms)", (CmiWallTimer() - t0) * 1e3,
         g_regDelayMs);
  CcdCallFnAfter(finish, nullptr, 2.0 * g_regDelayMs);
}
void destroyNew(void *, double) {
  CmiRegionDestroy(r2, 0, newDone, nullptr);
  CmiCounterDestroy(c2, 0, newDone, nullptr);
  CcdCallFnAfter(lateFail, nullptr,
                 g_noticeFirst ? 0.5 * g_regDelayMs : 1000.0);
}
void oldDone(void *) {
  if (++dones < 2) return;
  if (CmiWallTimer() - t0 >= g_regDelayMs * 1e-3)
    fail("the destroys completed %.1f ms after the origin was started, so "
         "the registrations (held %d ms) were not late",
         (CmiWallTimer() - t0) * 1e3, g_regDelayMs);
  r2 = CmiRegionCreate(mem2, sizeof(mem2), CMI_MEM_HOST, 0, 0);
  c2 = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiTarget t2 = CmiTargetMake(r2, CMI_PIECE_ALL, c2);
  if (t2.regionSlot != tr.regionSlot || t2.regionGen == tr.regionGen ||
      t2.counterIndex != tr.counterIndex || t2.counterGen == tr.counterGen)
    fail("the new objects are region slot %u (generation %u), counter %u "
         "(generation %u); the old ones were %u (%u), %u (%u)",
         t2.regionSlot, t2.regionGen, t2.counterIndex, t2.counterGen,
         tr.regionSlot, tr.regionGen, tr.counterIndex, tr.counterGen);
  if (g_noticeFirst) sendOp(originPe(), OP_STEP, 0, nullptr, 0);
  else CcdCallFnAfter(destroyNew, nullptr, 3.0 * g_regDelayMs);
}
void onRound(void *, CmiCounter) {
  CmiRegionDestroy(r, 0, oldDone, nullptr);
  if (!moveMode) {
    CmiCounterDestroy(c, 0, oldDone, nullptr);
    return;
  }
  CmiCounterState st;
  CmiCounterMove(c, &st); // ended at once; the state is not used here
  oldDone(nullptr);
}
void originDetached(void *) { ack0(OP_STEP); }
void onCtl(Ctl *m) {
  if (m->op == OP_GO) {
    att(0) = CmiAttachTarget(&m->t);
    att(1) = CmiAttachTarget(&m->t2);
    unsigned char *b = buf(8);
    memset(b, 7, 8);
    if (CmiPut(att(0), 0, b, 8, nullptr, nullptr, nullptr) != CMI_REGION_OK ||
        CmiSignal(att(1)) != CMI_REGION_OK)
      fail("CmiPut or CmiSignal");
  } else if (m->op == OP_STEP || m->op == OP_END) {
    CmiAttachment v[2] = {att(0), att(1)};
    CmiDetachTargets(v, 2, originDetached, nullptr);
    att(0) = att(1) = nullptr;
  }
}
void onAck(Ctl *m) {
  if (m->tag != OP_STEP) return;
  if (g_noticeFirst) destroyNew(nullptr, 0);
  else finish(nullptr, 0);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  if (g_regDelayMs <= 0) fail("needs +region_test_registration_delay");
  moveMode = strcmp(g_mode, "late_move") == 0;
  r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  c = CmiCounterCreate(2, CmiCounterActionFn(onRound, nullptr), 0);
  tr = CmiTargetMake(r, CMI_PIECE_ALL, c);
  t0 = CmiWallTimer();
  Ctl *m = newCtl(OP_GO);
  m->t = tr;
  m->t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  send(originPe(), m);
}
} // namespace latex

// ------------------------------------------------------------------ move
// CmiCounterMove and CmiCounterCreateFrom between processes. The owner's
// counter (a handler action, N = PEs) takes a signal from every PE in round
// 1. In round 2 the even PEs signal; once CmiCounterLanded shows their
// contributions, the owner migrates the counter to the last PE (in the other
// process with two), which makes it there with a new counter-only target
// for the odd PEs. Round 2 fires on the last PE as round 2, with a landed
// count of the odd PEs' contributions only; round 3 takes every PE's signal
// through the new target. QD balances over the processes: round 2's
// contributions made before the migration are created in their processes and
// processed with the round's N on the last PE.
namespace movex {
CmiCounter c, c2;
CmiTarget t, t2;
int polls, acks;
// per process: the owner's, then the new PE's (set as the state arrives)
std::atomic<int> stage{1};
int newPe() { return npes() - 1; }
int nEven() { return (npes() + 1) / 2; }
int nOdd() { return npes() / 2; }
void poll() {
  int64_t l = CmiCounterLanded(c);
  if (l < npes() + nEven()) {
    if (++polls > 2000000)
      fail("%lld contributions landed before the migration, expected %d",
           (long long)l, npes() + nEven());
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
    return;
  }
  if (l != npes() + nEven() || CmiCounterActionPending(c) != 0)
    fail("before the migration: landed %lld, action pending %d", (long long)l,
         CmiCounterActionPending(c));
  Ctl *m = newCtl(OP_SETUP);
  CmiCounterMove(c, &m->cs);
  if (m->cs.word != nOdd() || m->cs.curN != npes() || m->cs.roundsArmed != 2 ||
      m->cs.roundsStarted != 1)
    fail("the state: word %d, N %d, rounds armed %u, started %u",
         (int)m->cs.word, (int)m->cs.curN, m->cs.roundsArmed,
         m->cs.roundsStarted);
  stage = 2;
  send(newPe(), m);
}
void done(void *) { ack0(OP_END); }
// a round after the migration: the new counter's action, on the new PE
void expectMoved(CmiCounterFiredMsg *f) {
  if (f->counter != c2)
    fail("round %u's action names another counter than the migrated one",
         f->round);
  if (CmiMyPe() != newPe())
    fail("round %u's action ran on PE %d, not on the new PE %d", f->round,
         CmiMyPe(), newPe());
}
void fired(CmiCounterFiredMsg *f) {
  int st = stage.load();
  if (st == 1) { // round 1, on the owner
    if (f->round != 1) fail("round %u, expected 1", f->round);
    CmiCounterRearm(c, npes());
    for (int pe = 0; pe < npes(); pe += 2) sendOp(pe, OP_SIGNAL, 0, &t, 0);
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
  } else if (st == 2) { // round 2, on the new PE
    expectMoved(f);
    if (f->round != 2) fail("round %u after the migration, expected 2", f->round);
    if (CmiCounterLanded(c2) != nOdd())
      fail("%lld landed after the migration, expected %d",
           (long long)CmiCounterLanded(c2), nOdd());
    stage = 3;
    CmiCounterRearm(c2, npes());
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_SIGNAL, 1, &t2, 0);
  } else if (st == 3) { // round 3, on the new PE
    expectMoved(f);
    if (f->round != 3) fail("round %u, expected 3", f->round);
    if (CmiCounterLanded(c2) != nOdd() + npes())
      fail("%lld landed after round 3, expected %d",
           (long long)CmiCounterLanded(c2), nOdd() + npes());
    stage = 4;
    ack0(OP_STEP);
  } else {
    fail("an action in stage %d", st);
  }
}
void onCtl(Ctl *m) {
  if (m->op == OP_POLL) {
    poll();
  } else if (m->op == OP_SETUP) { // the new PE, perhaps in another process
    stage = 2;
    c2 = CmiCounterCreateFrom(&m->cs,
                              CmiCounterActionHandler(CpvAccess(movedIdx)), 0);
    if (CmiCounterValue(c2) != nOdd() || CmiCounterLanded(c2) != 0)
      fail("after the migration: value %d, landed %lld", CmiCounterValue(c2),
           (long long)CmiCounterLanded(c2));
    t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, c2);
    for (int pe = 1; pe < npes(); pe += 2) sendOp(pe, OP_SIGNAL, 1, &t2, 0);
  } else if (m->op == OP_END) { // the new PE
    CmiCounterDestroy(c2, 0, done, nullptr);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_STEP) {
    acks = 0;
    for (int pe = 0; pe < npes(); pe++)
      for (int slot = 0; slot < 2; slot++)
        sendOp(pe, OP_DETACH, slot, nullptr, 1);
  } else if (m->tag == OP_DETACH && ++acks == 2 * npes()) {
    sendOp(newPe(), OP_END, 0, nullptr, 0);
  } else if (m->tag == OP_END) {
    pass("a counter migrated between processes in a partly filled round; round "
         "numbers and landed counts continue");
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  c = CmiCounterCreate(npes(), CmiCounterActionHandler(CpvAccess(movedIdx)),
                       0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_SIGNAL, 0, &t, 0);
}
} // namespace movex

static void movedHandler(void *vm) {
  auto *f = (CmiCounterFiredMsg *)vm;
  movex::fired(f);
  CmiFree(f);
}

// -------------------------------------------------------------- inflight
// CmiAttachmentInFlight with large transfers to another process. Each
// origin (the PEs of the other processes; every PE but the owner's with one
// process) attaches three times to the owner's region: A to its put piece,
// B to a small piece it never uses, G to a piece the owner filled. It puts
// kPuts times kBytes through A with a local counter that has no action, so
// that CmiCounterLanded of the local counter counts the completions; after
// each put the count of A is between the puts issued less those completed
// and the puts issued, and B's is 0, since the count is the handle's, not
// the registration's. It then polls until A's count is 0, when every
// completion must have been counted, and gets kGets times kBytes through G
// in the same way, checking the data once G's count is 0. Puts with signal
// and gets from another process are counted until they complete, which the
// network may do during the call; puts that travel as messages (+nordma),
// and transfers within the process or through the region arena, are
// complete when the call returns and must never be seen in flight. Each
// origin reports the most it saw, and the PASS line says how many.
namespace inflightx {
const int kPuts = 4, kGets = 4, kBytes = 1 << 20;
Reg reg;
std::vector<int> pes;
int acks, dones, maxPut, maxGet; // on the owner
size_t perOrigin() { return 2 * (size_t)kPuts * kBytes + 64; }
size_t putAt(size_t i) { return i * perOrigin(); }
size_t getAt(size_t i) { return putAt(i) + (size_t)kPuts * kBytes; }
size_t freeAt(size_t i) { return getAt(i) + (size_t)kGets * kBytes; }
void bounds(CmiAttachment a, CmiCounter local, int n, const char *what) {
  int v = CmiAttachmentInFlight(a); // first: completions lower it last
  int64_t completed = CmiCounterLanded(local);
  if (v < 0 || v > n || v < n - completed)
    fail("%s: %d in flight with %d issued and %lld completed", what, v, n,
         (long long)completed);
  PeData *p = CpvAccess(pd);
  if (v > p->seen) p->seen = v;
  if (CmiAttachmentInFlight(att(1)) != 0)
    fail("%s: an attachment with no transfers of its own counts %d", what,
         CmiAttachmentInFlight(att(1)));
}
void pollOrigin() {
  PeData *p = CpvAccess(pd);
  CmiAttachment a = att(p->phase == 0 ? 0 : 2);
  CmiCounter local = p->phase == 0 ? p->local : p->local2;
  const char *what = p->phase == 0 ? "puts" : "gets";
  bounds(a, local, p->issued, what);
  if (CmiAttachmentInFlight(a) != 0) {
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
    return;
  }
  // 0 read with acquire: every completion has decremented the local counter
  if (CmiCounterLanded(local) != p->issued)
    fail("%s: none in flight, but %lld of %d completed", what,
         (long long)CmiCounterLanded(local), p->issued);
  if (p->phase == 0) {
    p->maxPut = p->seen;
    p->phase = 1;
    p->issued = p->seen = 0;
    p->dst.assign((size_t)kGets * kBytes, 0);
    for (int k = 0; k < kGets; k++) {
      if (CmiGet(p->dst.data() + (size_t)k * kBytes, kBytes, nullptr, att(2),
                 (size_t)k * kBytes, p->local2, nullptr) != CMI_REGION_OK)
        fail("CmiGet");
      bounds(att(2), p->local2, ++p->issued, "a get just issued");
    }
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
    return;
  }
  for (int k = 0; k < kGets; k++)
    expect(p->dst.data() + (size_t)k * kBytes, 100 + k, CmiMyPe(), 0, kBytes,
           "a get");
  Ctl *r = newCtl(OP_ACK);
  r->tag = OP_GO;
  r->round = p->maxPut;
  r->arg = p->seen;
  send(owner(), r);
}
void done(void *) {
  if (++dones < 1) return;
  char *what = (char *)malloc(200);
  snprintf(what, 200, "at most %d puts and %d gets of 1 MiB in flight through "
           "one attachment", maxPut, maxGet);
  pass(what);
}
void onCtl(Ctl *m) {
  if (m->op == OP_POLL) {
    pollOrigin();
  } else if (m->op == OP_GO) {
    att(0) = CmiAttachTarget(&m->t);
    att(1) = CmiAttachTarget(&m->t2);
    att(2) = CmiAttachTarget(&m->t3);
    PeData *p = CpvAccess(pd);
    p->local = CmiCounterCreate(1 << 30, CmiCounterActionNone(), 0);
    p->local2 = CmiCounterCreate(1 << 30, CmiCounterActionNone(), 0);
    p->phase = p->issued = p->seen = 0;
    // sources that stay untouched until their local completion
    unsigned char *b = buf((size_t)kPuts * kBytes);
    for (int k = 0; k < kPuts; k++) {
      fill(b + (size_t)k * kBytes, k, CmiMyPe(), 0, kBytes);
      if (CmiPut(att(0), (size_t)k * kBytes, b + (size_t)k * kBytes, kBytes,
                 nullptr, p->local, nullptr) != CMI_REGION_OK)
        fail("CmiPut");
      bounds(att(0), p->local, ++p->issued, "a put just issued");
    }
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
  } else if (m->op == OP_END) {
    for (int slot = 0; slot < 3; slot++) {
      CmiDetachTarget(att(slot), nullptr, nullptr);
      att(slot) = nullptr;
    }
    PeData *p = CpvAccess(pd);
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    CmiCounterDestroy(p->local2, 0, nullptr, nullptr);
    p->local = p->local2 = nullptr;
    ack0(OP_END);
  }
}
// Whether an origin's gets, and its puts, go through the network: from
// another process, unless it is a host peer copying through the region
// arena (+ipc, mem=alloc); puts only as puts with signal, not as messages.
bool getCounted(int pe) {
  bool remote = CmiNodeOf(pe) != CmiMyNode();
  bool arena = CmiIpcEnabled() && CmiIpcNumPeers() > 1 && allocAt(0);
  return remote && !arena;
}
bool putCounted(int pe) {
  return getCounted(pe) && (size_t)kBytes > CmiRegionPutMessageMaxBytes();
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO) {
    if (!putCounted(m->from) && m->round != 0)
      fail("PE %d saw %d puts in flight; none should count", m->from, m->round);
    if (!getCounted(m->from) && m->arg != 0)
      fail("PE %d saw %d gets in flight; none should count", m->from, m->arg);
    if (m->round > maxPut) maxPut = m->round;
    if (m->arg > maxGet) maxGet = m->arg;
    if (++acks < (int)pes.size()) return;
    // How many were seen in flight through the network is reported, not
    // required: a network may complete even a 1 MiB transfer during the call
    // (libfabric's shared-memory provider, between two processes of one
    // node, reads and writes the other process's memory directly).
    acks = 0;
    for (int pe : pes) sendOp(pe, OP_END, 0, nullptr, 0);
  } else if (m->tag == OP_END && ++acks == (int)pes.size()) {
    CmiRegionDestroy(reg.r, 0, done, nullptr);
  }
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  for (int pe = 0; pe < npes(); pe++)
    if (CmiNumNodes() == 1 ? pe != CmiMyPe() : CmiNodeOf(pe) != CmiMyNode())
      pes.push_back(pe);
  if (pes.empty()) fail("needs two PEs or more");
  makeReg(reg, pes.size() * perOrigin(), allocAt(0));
  for (size_t i = 0; i < pes.size(); i++) {
    for (int k = 0; k < kGets; k++)
      fill(reg.mem + getAt(i) + (size_t)k * kBytes, 100 + k, pes[i], 0, kBytes);
    int pp = CmiRegionAddPiece(reg.r, putAt(i), (size_t)kPuts * kBytes,
                               nullptr, 0);
    int pf = CmiRegionAddPiece(reg.r, freeAt(i), 64, nullptr, 0);
    int pg = CmiRegionAddPiece(reg.r, getAt(i), (size_t)kGets * kBytes,
                               nullptr, 0);
    Ctl *m = newCtl(OP_GO);
    m->t = CmiTargetMake(reg.r, pp, nullptr);
    m->t2 = CmiTargetMake(reg.r, pf, nullptr);
    m->t3 = CmiTargetMake(reg.r, pg, nullptr);
    send(pes[i], m);
  }
}
} // namespace inflightx

// -------------------------------------------------------- reuse_inflight
// A detached handle is reused only once its transfers have completed
// (CmiAttachTargets). Two processes or more, with +nordma (or a backend
// without one-sided gets): a get from another process is then a request
// and a reply, and the reply runs on the origin's PE only after the
// handler that issued the get returns. The origin, the first PE of
// process 1, attaches K to the owner's region (K keeps the registration,
// so the cycles below send nothing), then H, gets through H, and detaches
// H with the get in flight. 4096 attach-detach cycles follow, none of
// which may return H; the free list's front is then H, and the next
// attachment, Y, must not be H and must count 0. Once the reply has run,
// Y must still count 0, and 4097 more cycles must bring H back, at 0.
namespace reuseInflight {
const int kBytes = 64, kKept = 4096; // kKept: CmiDetachTarget's 4096
Reg reg;
CmiAttachment K, H, Y;
int polls;
int originPe() { return CmiNodeFirst(1); }
void done(void *) {
  pass("a detached handle with a get in flight was not reused, and came "
       "back once the get had completed");
}
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_GO) {
    p->t = m->t;
    K = CmiAttachTarget(&p->t);
    H = CmiAttachTarget(&p->t);
    p->local = CmiCounterCreate(1, CmiCounterActionNone(), 0);
    p->dst.assign(kBytes, 0);
    if (CmiGet(p->dst.data(), kBytes, nullptr, H, 0, p->local, nullptr) !=
        CMI_REGION_OK)
      fail("CmiGet");
    if (CmiAttachmentInFlight(H) != 1)
      fail("the get counts %d in flight when CmiGet returns; run with "
           "+nordma, where its reply runs after this handler",
           CmiAttachmentInFlight(H));
    CmiDetachTarget(H, nullptr, nullptr); // allowed with the get in flight
    for (int i = 0; i < kKept; i++) {
      CmiAttachment x = CmiAttachTarget(&p->t);
      if (x == H)
        fail("the detached handle came back after %d later detaches", i);
      if (CmiAttachmentInFlight(x) != 0)
        fail("a new attachment counts %d in flight", CmiAttachmentInFlight(x));
      CmiDetachTarget(x, nullptr, nullptr);
    }
    // 4097 detached handles wait; the oldest is H, whose get is in flight
    Y = CmiAttachTarget(&p->t);
    if (Y == H)
      fail("a detached handle was reused while its get was in flight: the "
           "new attachment counts %d in flight", CmiAttachmentInFlight(Y));
    if (CmiAttachmentInFlight(Y) != 0)
      fail("the new attachment counts %d in flight", CmiAttachmentInFlight(Y));
    if (CmiCounterValue(p->local) != 1)
      fail("the get completed inside the handler that issued it; the case "
           "tested nothing");
    sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
  } else if (m->op == OP_POLL) {
    if (CmiCounterValue(p->local) > 0) {
      if (++polls > 2000000) fail("the get never completed");
      sendOp(CmiMyPe(), OP_POLL, 0, nullptr, 0);
      return;
    }
    expect(p->dst.data(), 1, owner(), 0, kBytes, "the get");
    if (CmiAttachmentInFlight(Y) != 0)
      fail("the get's completion changed another attachment's count to %d",
           CmiAttachmentInFlight(Y));
    bool back = false;
    for (int i = 0; i <= kKept && !back; i++) {
      CmiAttachment x = CmiAttachTarget(&p->t);
      if (x == H) {
        back = true;
        if (CmiAttachmentInFlight(x) != 0)
          fail("the handle came back counting %d", CmiAttachmentInFlight(x));
      }
      CmiDetachTarget(x, nullptr, nullptr);
    }
    if (!back) fail("the handle never came back after its get completed");
    CmiDetachTarget(Y, nullptr, nullptr);
    CmiDetachTarget(K, nullptr, nullptr);
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    p->local = nullptr;
    ack0(OP_END);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_END) CmiRegionDestroy(reg.r, 0, done, nullptr);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  if (CmiNumNodes() < 2) fail("needs two processes or more");
  makeReg(reg, kBytes, allocAt(0));
  fill(reg.mem, 1, owner(), 0, kBytes);
  Ctl *m = newCtl(OP_GO);
  m->t = CmiTargetMake(reg.r, CMI_PIECE_ALL, nullptr);
  send(originPe(), m);
}
} // namespace reuseInflight

// --------------------------------------------------------------- withheld
// The owner (PE 0) and one host peer, the first PE of process 1. The case's
// steps on the owner must come before the held take (the delay counted from
// start, before the peer's signal); each checks that, so that a slow run
// fails as too slow rather than as a wrong index.
namespace withheld {
CmiCounter c, c2, c3;
CmiTarget t;
bool actionRan = false;
double startedAt; // on the owner, before the peer's signal
int dones;
const char *const kBefore = "the counter created before the take";
const char *const kAfter = "the counter created after the take";
int originPe() { return CmiNodeFirst(1); }
void ran(void *, CmiCounter) { actionRan = true; }
void never(void *what, CmiCounter) { fail("%s fired", (const char *)what); }
void beforeTake(const char *step) {
  double ms = (CmiWallTimer() - startedAt) * 1e3;
  if (ms >= g_takeDelayMs)
    fail("%s came %.0f ms after the start, not before the held take (%d ms); "
         "raise +region_test_take_delay", step, ms, g_takeDelayMs);
}
void done(void *) {
  if (++dones == 2)
    pass("a destroy while the round was on the owner's fired list withheld "
         "the index until the round's message was handled");
}
void finish(void *, double) {
  // a late decrement or firing would show on either later counter
  if (CmiCounterValue(c2) != 1 || CmiCounterValue(c3) != 1)
    fail("a counter created after the destroy was decremented (values %d "
         "and %d, expected 1 and 1)", CmiCounterValue(c2), CmiCounterValue(c3));
  CmiCounterDestroy(c2, 0, done, nullptr);
  CmiCounterDestroy(c3, 0, done, nullptr);
}
void afterTake(void *, double) {
  if (actionRan) fail("the destroyed counter's action ran");
  // the take queued the round's message, and its handler, finding the
  // counter gone, gave the index back: the next counter gets it
  c3 = CmiCounterCreate(1, CmiCounterActionFn(never, (void *)kAfter), 0);
  CmiTarget t3 = CmiTargetMake(nullptr, CMI_PIECE_ALL, c3);
  if (t3.counterIndex != t.counterIndex || t3.counterGen != t.counterGen + 1)
    fail("the counter created after the take has index %u generation %u, "
         "not %u and %u: the withheld index did not come back once the "
         "round's message was handled", t3.counterIndex, t3.counterGen,
         t.counterIndex, t.counterGen + 1);
  CcdCallFnAfter(finish, nullptr, 200.0);
}
void destroyed(void *) {
  beforeTake("the destroy's done callback");
  // the index is still on the fired list (or its message queued): a new
  // counter must not get it
  c2 = CmiCounterCreate(1, CmiCounterActionFn(never, (void *)kBefore), 0);
  CmiTarget t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, c2);
  if (t2.counterIndex == t.counterIndex)
    fail("the counter created after the destroy has index %u, the destroyed "
         "counter's, while that counter's round was still on the fired list",
         t2.counterIndex);
  // after the take and the message's handler, with a margin
  double at = startedAt + (g_takeDelayMs + 300) * 1e-3;
  CcdCallFnAfter(afterTake, nullptr, (at - CmiWallTimer()) * 1e3);
}
void originDetached(void *) { ack0(OP_END); }
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a = CmiAttachTarget(&m->t);
  // through the owner's counter area: the round completes here, and the
  // counter goes onto the owner PE's fired list
  if (CmiSignal(a) != CMI_REGION_OK) fail("CmiSignal");
  CmiDetachTarget(a, originDetached, nullptr);
}
void onAck(Ctl *m) {
  if (m->tag != OP_END) return;
  // the peer's detach notice has been applied
  beforeTake("the peer's message");
  if (actionRan)
    fail("the round's action ran before the destroy: the take was not held");
  if (CmiCounterValue(c) != 0)
    fail("the counter is at %d after the peer's signal, not 0",
         CmiCounterValue(c));
  CmiCounterDestroy(c, 0, destroyed, nullptr);
}
void hooks() {
  g_onAck = onAck;
  g_onCtl = onCtl;
}
void start() {
  if (CmiNumNodes() < 2 || !CmiIpcEnabled() || g_takeDelayMs <= 0)
    fail("needs two processes on one host, +ipc and +region_test_take_delay");
  c = CmiCounterCreate(1, CmiCounterActionFn(ran, nullptr), 0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  startedAt = CmiWallTimer();
  sendOp(originPe(), OP_GO, 0, &t, 0);
}
} // namespace withheld

// ---------------------------------------------------------------- aborts
namespace aborts {
CmiCounter c;
CmiTarget t;
unsigned char mem[64];
int remotePe() { return CmiNumNodes() > 1 ? CmiNodeFirst(1) : 0; }
void quiet(void *, CmiCounter) {}
void countOnCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a = attOf(m);
  unsigned char *b = buf(64);
  int rc = CmiPut(a, 0, b, 64, nullptr, nullptr, nullptr);
  if (rc == CMI_REGION_OK)
    rc = CmiPut(a, 0, b, 64, nullptr, nullptr, nullptr); // before the re-arm
  if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
}
void countHooks() { g_onCtl = countOnCtl; }
void countRemote() {
  // mem=alloc: from the region arena, so that a host peer's puts copy
  // through shared memory and the count check runs in the peer
  CmiRegion r;
  if (g_mem == MEM_ALLOC)
    CmiRegionAlloc(sizeof(mem), CMI_MEM_HOST, 0, 0, &r);
  else
    r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  c = CmiCounterCreate(1, CmiCounterActionFn(quiet, nullptr), 0);
  t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  sendOp(remotePe(), OP_GO, 0, &t, 0);
}
void staleOnCtl(Ctl *m) {
  if (m->op == OP_SETUP) {
    attOf(m);
    ack0(OP_SETUP);
  } else if (m->op == OP_GO) {
    // through the destroyed counter's target
    if (CmiSignal(att(0)) != CMI_REGION_OK) fail("CmiSignal");
  }
}
void staleDone(void *) {
  // the index again, so a stale signal would find a live counter there
  CmiCounter c2 = CmiCounterCreate(5, CmiCounterActionFn(quiet, nullptr), 0);
  (void)c2;
  sendOp(remotePe(), OP_GO, 0, nullptr, 0);
}
void staleAck(Ctl *) { CmiCounterDestroy(c, CMI_DESTROY_DETACH_ALL, staleDone, nullptr); }
void staleHooks() {
  g_onCtl = staleOnCtl;
  g_onAck = staleAck;
}
void staleRemote() {
  c = CmiCounterCreate(5, CmiCounterActionFn(quiet, nullptr), 0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  sendOp(remotePe(), OP_SETUP, 0, &t, 0);
}
// The last PE puts without pause into a region of PE 0, yielding to its
// scheduler every 16 puts; PE 0 destroys the region with
// CMI_DESTROY_DETACH_ALL once the first puts have been issued. The origin's
// first put after the detach request must abort; the puts before it are
// counted, and the destroy waits for them.
// This assumes that the origin's registration reaches PE 0 before its
// acknowledgement, which it sends later. Across processes nothing
// guarantees that, and the API gives an owner no way to learn that a
// registration has arrived. If the acknowledgement came first, the destroy
// would complete at once and the puts already issued could land in freed
// memory. It has not been seen to fail. The single-process version
// (region_counter_local detach_all_put) waits one scheduler pass instead,
// which is enough within a process.
// PE 0 tells the origin once the destroy is done, and an origin still
// running 3 s later fails itself. The destroy completes only after the
// origin's process has marked its registration detached
// (detachRequestHandler), so once OP_END arrives the origin's next put must
// abort. The timer runs on the origin, not on PE 0,
// because after one process aborts the launcher may take long to end the
// others, so PE 0 can still be running when the origin has correctly aborted.
CmiRegion daRegion;
void daFailLater(void *, double) {
  fail("the origin kept putting after the owner ended its attachment");
}
void daDone(void *) { sendOp(npes() - 1, OP_END, 0, nullptr, 0); }
void daPuts() {
  unsigned char *b = buf(16384);
  for (int i = 0; i < 16; i++) {
    int rc = CmiPut(att(0), 0, b, 16384, nullptr, nullptr, nullptr);
    if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
  }
}
void daOnCtl(Ctl *m) {
  if (m->op == OP_GO) {
    attOf(m);
    daPuts();
    ack0(OP_GO);
    sendOp(CmiMyPe(), OP_STEP, 0, nullptr, 0);
  } else if (m->op == OP_STEP) {
    daPuts();
    sendOp(CmiMyPe(), OP_STEP, 0, nullptr, 0);
  } else if (m->op == OP_END) {
    CcdCallFnAfter(daFailLater, nullptr, 3000.0);
  }
}
void daOnAck(Ctl *m) {
  if (m->tag == OP_GO)
    CmiRegionDestroy(daRegion, CMI_DESTROY_DETACH_ALL, daDone, nullptr);
}
void detachAllHooks() {
  g_onCtl = daOnCtl;
  g_onAck = daOnAck;
}
void detachAllRemote() {
  CmiRegionAlloc(16384, CMI_MEM_HOST, 0, 0, &daRegion);
  CmiTarget t = CmiTargetMake(daRegion, CMI_PIECE_ALL, nullptr);
  sendOp(npes() - 1, OP_GO, 0, &t, 0);
}
// stale_peer: the peer attaches and detaches, the owner destroys the counter
// once the detach's callback has told it (CmiRegionDestroy's rule) and gives
// its index to a new one, and the peer attaches to the old target again and
// signals at once, before the owner's detach request for that registration
// can arrive: the line has a live counter of another generation, which the
// peer's check reads through the shared area
void stalePeerDetached(void *) { ack0(OP_SETUP); }
void stalePeerOnCtl(Ctl *m) {
  CmiAttachment a = CmiAttachTarget(&m->t);
  if (m->op == OP_SETUP) {
    CmiDetachTarget(a, stalePeerDetached, nullptr);
  } else if (m->op == OP_GO) {
    if (CmiSignal(a) != CMI_REGION_OK) fail("CmiSignal");
    if (CmiNumNodes() > 1)
      fail("a signal through a stale target from another process returned");
  }
}
void stalePeerDone(void *) {
  CmiCounter c2 = CmiCounterCreate(5, CmiCounterActionFn(quiet, nullptr), 0);
  CmiTarget t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, c2);
  if (t2.counterIndex != t.counterIndex)
    fail("the new counter has index %u, not %u", t2.counterIndex,
         t.counterIndex);
  sendOp(remotePe(), OP_GO, 0, &t, 0);
}
void stalePeerAck(Ctl *) { CmiCounterDestroy(c, 0, stalePeerDone, nullptr); }
void stalePeerHooks() {
  g_onCtl = stalePeerOnCtl;
  g_onAck = stalePeerAck;
}
void stalePeer() {
  c = CmiCounterCreate(5, CmiCounterActionFn(quiet, nullptr), 0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  sendOp(remotePe(), OP_SETUP, 0, &t, 0);
}
} // namespace aborts

// ------------------------------------------------------------------ main
static void (*g_start)() = nullptr;

CmiStartFn mymain(int argc, char **argv) {
  (void)argc;
  // Bind this PE per +setcpuaffinity/+pemap (every PE takes part);
  // ConverseInit does not.
  CmiInitCPUAffinity(argv);
  // process-wide, before this PE polls for the first contribution
  CmiRegionSetQdHook(qdHook);
  CpvInitialize(int, ctlIdx);
  CpvAccess(ctlIdx) = CmiRegisterHandler(ctlHandler);
  CpvInitialize(int, movedIdx);
  CpvAccess(movedIdx) = CmiRegisterHandler(movedHandler);
  CpvInitialize(PeData *, pd);
  CpvAccess(pd) = new PeData();
  CmiNodeBarrier();
  if (CmiMyPe() != owner()) return 0;
  if (g_ipc && CmiIpcNumPeers() < CmiNumNodes()) {
    CmiPrintf("region_counter_mixed %s SKIP: +ipc, and only %d of the %d "
              "processes are on the owner's host\n",
              g_mode, CmiIpcNumPeers(), CmiNumNodes());
    CmiExit(0);
    return 0;
  }
  g_start();
  return 0;
}

// hooks runs in every process: the handlers a case's messages reach
struct Case {
  const char *name;
  void (*hooks)();
  void (*start)();
};

static const Case kCases[] = {
    {"mixed", mixed::hooks, mixed::start},
    {"threshold", mixed::thresholdHooks, mixed::start},
    {"signal", sig::hooks, sig::start},
    {"get", getm::hooks, getm::start},
    {"nocounter", nocount::hooks, nocount::start},
    {"reuse", reuse::hooks, reuse::start},
    {"zero", zero::hooks, zero::start},
    {"detach_stress", dstress::hooks, dstress::start},
    {"qd_remote", qdr::hooks, qdr::start},
    {"detach_done", ddone::hooks, ddone::start},
    {"withheld", withheld::hooks, withheld::start},
    {"contribute", contribm::hooks, contribm::start},
    {"contribute_destroy", contribDestroy::hooks, contribDestroy::start},
    {"landed", landedx::hooks, landedx::start},
    {"late_registration", latex::hooks, latex::start},
    {"late_move", latex::hooks, latex::start},
    {"move", movex::hooks, movex::start},
    {"inflight", inflightx::hooks, inflightx::start},
    {"reuse_inflight", reuseInflight::hooks, reuseInflight::start},
    {"count_remote", aborts::countHooks, aborts::countRemote},
    {"stale_remote", aborts::staleHooks, aborts::staleRemote},
    {"detach_all_remote", aborts::detachAllHooks, aborts::detachAllRemote},
    {"stale_peer", aborts::stalePeerHooks, aborts::stalePeer},
};
static void (*g_hooks)() = nullptr;

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strncmp(argv[i], "rounds=", 7) == 0) g_rounds = atoi(argv[i] + 7);
    if (strcmp(argv[i], "owner=last") == 0) g_ownerLast = true;
    if (strcmp(argv[i], "+ipc") == 0) g_ipc = true;
    if (strcmp(argv[i], "+region_test_registration_delay") == 0 && i + 1 < argc)
      g_regDelayMs = atoi(argv[i + 1]);
    if (strcmp(argv[i], "+region_test_take_delay") == 0 && i + 1 < argc)
      g_takeDelayMs = atoi(argv[i + 1]);
    if (strcmp(argv[i], "+region_test_notice_first") == 0)
      latex::g_noticeFirst = true;
    if (strcmp(argv[i], "mem=alloc") == 0) g_mem = MEM_ALLOC;
    if (strcmp(argv[i], "mem=both") == 0) g_mem = MEM_BOTH;
    for (const Case &c : kCases)
      if (g_start == nullptr && strcmp(argv[i], c.name) == 0) {
        g_mode = c.name;
        g_start = c.start;
        g_hooks = c.hooks;
      }
  }
  if (g_start == nullptr) {
    fprintf(stderr, "region_counter_mixed: name a case:");
    for (const Case &c : kCases) fprintf(stderr, " %s", c.name);
    fprintf(stderr, "\n");
    return 1;
  }
  g_onCtl = [](Ctl *) {};
  g_onAck = [](Ctl *) {};
  g_hooks();
  // a run that hangs or aborts still shows what it printed
  setvbuf(stdout, nullptr, _IONBF, 0);
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
