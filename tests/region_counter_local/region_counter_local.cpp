/***************************************************************
  Regions, counters and targets within one process (conv-region.h).

  Every case runs in one process: with +pe 1 the origins share the owner's
  PE, with more PEs they are other PEs of its process. The argument names
  the case; it prints "<case> PASS" or aborts.

    signal     counter-only targets: CmiSignal from every PE, N varying per
               round (1 to 7), re-armed in the action; destroy waits for the
               detach notices
    put        a user region with a piece per origin; two puts per origin
               per round at two offsets; every byte checked every round
    rounds     the same over CmiRegionAlloc memory, with the number of
               origins varying per round and the re-arm in a later handler
    auto       CMI_COUNTER_AUTO_REARM; each origin is paced by a credit
               counter of its own that the owner signals once it has read
               the round (design 4.9, pattern 3)
    local      source completion: an origin's local counter fires once per
               K puts
    get        CmiGet from the next PE's region at two offsets; the target's
               counter is not touched
    nocounter  puts through a target with no counter
    combos     one counter in targets of two regions; one piece in two
               targets with two counters; two buffers used by parity
    actions    a handler action (CmiCounterFiredMsg) and no action (the
               owner polls CmiCounterValue)
    teardown   index and slot reuse in FIFO order with new generations;
               destroy waits for every detach; CMI_DESTROY_DETACH_ALL; an
               attach to a destroyed region; a counter's destroy waits for
               the region it was paired with
    batch      CmiAttachTargets/CmiDetachTargets over 26 targets of every PE
    errors     the return codes of CmiPut, CmiGet and CmiSignal
    qd         the QD hook's created and processed counts
    early      a whole round arrives before the re-arm, which fires at once;
               an error-checking build aborts on the early contribution
    early_local  the same in every build, on a local counter, whose early
               completions are no error: two and three rounds before a
               re-arm fire once each
    queued     a counter destroyed while its message is queued, its index
               reused at once (queued_early: re-queued by an automatic
               re-arm, production builds)
    race       early contributions from the other PEs racing the owner's
               re-arm: race (automatic), race_explicit, race_handler;
               production builds
    race_data  data under the same race: the other PEs put 4 KiB each
               round into two buffers by parity (an origin puts round r once
               round r-2's action has run), racing the owner's re-arm
               (race_data: automatic, race_data_explicit); the action checks
               every byte of its round; production builds
    attach     the other PEs attach and detach the same targets in a loop
               while the owner destroys them (attach_all: with
               CMI_DESTROY_DETACH_ALL halfway)
    auto_handler  a handler action with CMI_COUNTER_AUTO_REARM
    destroy_order  documents a limit of the destroy (CmiRegionDestroy): the
               owner destroys a region as soon as an origin's application
               message arrives, while the origin is still attached. When
               that message is handled before the origin's registration,
               the destroy completes without waiting for the origin. The
               default scheduler looks at the urgent queue first, but a
               registration and a message pushed between its two looks are
               taken in the other order; +randomized_msgq makes it common.
               The case counts how often it happened, and passes either way
    destroy_wait  a region's destroy waits for an origin that detaches only
               after a while; with +region_destroy_report_s 0.2 the destroy
               says what it waits for first. The owner destroys on a plain
               acknowledgement of the attach, which may overtake the
               registration; such a destroy completes at once, and the case
               tries again with a new region
    done_order_old, done_order_new  the destroy_order case with the origin
               detached, under +region_test_registration_delay d
               (error-checking builds): each round an origin on another PE
               attaches a region with no counter, puts and detaches, then
               tells the owner, which destroys the region on that message.
               _old tells it right after CmiDetachTarget(a, NULL, NULL), and
               must see a destroy complete before d ms have passed since the
               attach (before the registration can have arrived) in at
               least one round; _new tells it from the detach's done
               callback, and must see none. With +region_test_notice_first
               the notice reaches the owner before the registration
               (balance -1). _new also runs without the delay
    detach_done_batch  one CmiDetachTargets with a done callback over
               attachments to regions and counters of PE 0 and PE 1 (a
               target with both, one with a region only, one with a counter
               only, and one named twice): done runs once, after both owners
               applied their notices (each owner's pending destroys have
               completed when the message done sends reaches it)
    detach_done_ended  a done callback on an attachment whose owner ended it
               (CMI_DESTROY_DETACH_ALL) runs without waiting; an attach to a
               destroyed region detached at once with a callback: the owner
               drops the notice and still answers it
    detach_done_shared  the PEs other than PE 0 share one registration;
               PE 1 detaches with a done callback, which must wait until the
               last PE has detached, and runs once
    contribute  owner-side contributions (CmiCounterContribute): of weight
               1 beside signals of other PEs, of weight 3 (a whole round), a
               partly filled round; into a counter with no action (QD counts
               nothing); early ones into a counter never named in a target
               (a local counter, unchecked in every build), and one of
               weight 5 into a round of 2; the QD hook's counts throughout
    landed     CmiCounterLanded and CmiRegionLandedUncounted: each round
               every PE puts through the counter, signals and puts without a
               counter, and the owner contributes; the counts are exact at
               every step, and puts without a counter within the process
               are not counted
    late_registration  (error-checking builds, under
               +region_test_registration_delay d) the origin's registrations
               reach the owner after the region's and counter's destroys
               completed, and new objects took their slot and index: they
               are answered with detach requests and not counted for the new
               objects; with +region_test_notice_first, the origin's notices
               arrive first, after the destroys, and are dropped and
               answered
    move       CmiCounterMove and CmiCounterCreateFrom: a counter paired
               with a region migrates to the last PE in a partly filled round
               (two of four puts landed; the region destroyed first), and
               the round completes there as round 2 with every byte, landed
               counts that start again at 0, and QD balanced; then a counter
               migrates from inside its action with an early contribution
    inflight   CmiAttachmentInFlight: every PE puts, gets and signals
               within the process, and the count is 0 after every call
    late_move  (error-checking builds) late_registration with the counter
               ended by CmiCounterMove instead of its destroy
    contribute_early  an early owner-side contribution to a counter named in
               a target: counted toward the next round in production builds,
               an abort in error-checking builds (below)
  These must abort (the CTest entry matches the library's message):
    rearm_early  a re-arm before the round's action started (every build)
    stale        a signal through a target whose counter was destroyed: the
                 generation check of every build
    stale_region  a put through a target with no counter whose region was
                 destroyed: the region's generation check of every build
    wrong_pe     a re-arm on a PE that does not own the counter
    table_limit  more counters than +counter_table allows
    round_skip   a second contribution through one attachment in one round
                 (error-checking builds, CMI_COUNTER_CHECK_ROUNDS)
    detached     a signal through an attachment whose owner destroyed the
                 counter with CMI_DESTROY_DETACH_ALL
    late_attach  an attach to a destroyed region is told to detach, and a
                 put through it is refused
    detach_all_put  another PE keeps putting while the owner destroys the
                 region with CMI_DESTROY_DETACH_ALL
    detached_handle  a put through a detached attachment after another
                 attach
    double_detach  the same attachment twice in one CmiDetachTargets
    bad_flags    a flag bit that means nothing yet (CmiCounterCreate)
    alloc_null   CmiRegionAlloc with no place to return the region
    contribute_wrong_pe, landed_wrong_pe, landed_uncounted_wrong_pe
                 CmiCounterContribute, CmiCounterLanded and
                 CmiRegionLandedUncounted on a PE that does not own the object
    contribute_destroying  a contribution to a counter whose destroy waits
    contribute_zero  a contribution of weight 0
    contribute_early  (error-checking builds) above
    action_pending_wrong_pe, move_wrong_pe, value_wrong_pe
                 CmiCounterActionPending, CmiCounterMove and CmiCounterValue
                 on a PE that does not own the counter
    move_pending   CmiCounterMove while the round's action is pending
    move_paired    CmiCounterMove while a region paired with the counter is
                   live
    move_destroying  CmiCounterMove of a counter whose destroy waits
    move_null      CmiCounterMove with no place for the state
    create_from_flags, create_from_action, create_from_state,
    create_from_auto, create_from_null  CmiCounterCreateFrom with other
                 flags, without the moved counter's action, with states
                 CmiCounterMove does not write (N 0; CMI_COUNTER_AUTO_REARM
                 with no round open), and with no state
    inflight_detached  CmiAttachmentInFlight of a detached attachment
    move_contribute_early  (error-checking builds) an early owner-side
                 contribution to a counter named in a target, after its migration:
                 still count-checked (production builds: counted, PASS)
  With +randomized_msgq, teardown does not check that a destroy waits for
  origins it may not have heard of yet: that relies on the default
  scheduler serving the urgent queue first.
 ****************************************************************/

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "converse.h"
#include "conv-region.h"

static const char *g_mode = "";
static bool g_randomized = false; // +randomized_msgq
static int g_regDelayMs = 0;      // +region_test_registration_delay
static bool g_noticeFirst = false; // +region_test_notice_first
static const int kRounds = 300;
static const int kPiece = 256;

enum Op {
  OP_ATTACH, OP_DETACH, OP_SIGNAL, OP_PUT, OP_ACK, OP_STEP, OP_SETUP, OP_GO,
  OP_END, OP_DETACH_DONE, OP_CHECK
};

struct Ctl {
  char core[CmiMsgHeaderSizeBytes];
  int op;
  int slot;   // which of the origin's attachments
  int round;
  int offset; // OP_PUT: offset within the piece
  int count;  // OP_PUT: bytes
  int ack;    // nonzero: answer PE 0 with OP_ACK
  int from;
  int tag;    // OP_ACK: what is acknowledged
  double time; // done_order: when the origin attached (CmiWallTimer)
  CmiTarget t, t2, t3;
  CmiCounterState cs;       // move: a counter's state
  unsigned char data[128];  // move: the pieces of a partly filled round
};

CpvDeclare(int, ctlIdx);
CpvDeclare(int, firedIdx);
CpvDeclare(int, autoFiredIdx);
CpvDeclare(int, movedIdx);

// Each PE's origin state.
struct PeData {
  std::vector<CmiAttachment> atts;
  std::vector<unsigned char> buf;
  CmiCounter local = nullptr; // auto: credit; local: source completion
  int round = 0;
  // get and batch: what this PE owns
  CmiRegion region = nullptr;
  CmiCounter counter = nullptr;
  unsigned char *mem = nullptr;
  std::vector<unsigned char> dst, dst2;
  int owned = 0, base = 0;
};
CpvDeclare(PeData *, pd);

static void fail(const char *fmt, ...) {
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiAbort("region_counter_local %s FAIL: %s\n", g_mode, s);
}

static void pass(const char *what) {
  CmiPrintf("region_counter_local %s PASS: %d PEs; %s\n", g_mode, CmiNumPes(),
            what);
  CmiExit(0);
}

static unsigned char pat(int round, int origin, size_t i) {
  return (unsigned char)(round * 131 + origin * 31 + i * 7 + 1);
}

static void fill(unsigned char *p, int round, int origin, size_t from,
                 size_t n) {
  for (size_t i = 0; i < n; i++) p[i] = pat(round, origin, from + i);
}

static void expect(const unsigned char *p, int round, int origin, size_t from,
                   size_t n, const char *what) {
  for (size_t i = 0; i < n; i++)
    if (p[i] != pat(round, origin, from + i))
      fail("%s: byte %zu is %d, expected %d (round %d, origin %d)", what,
           from + i, p[i], pat(round, origin, from + i), round, origin);
}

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

static void ack0(int tag, int round = 0, const CmiTarget *t = nullptr,
                 int slot = 0) {
  Ctl *m = newCtl(OP_ACK);
  m->tag = tag;
  m->round = round;
  m->slot = slot;
  if (t) m->t = *t;
  send(0, m);
}

static void sendOp(int pe, int op, int slot, const CmiTarget *t, int ack,
                   int round = 0, int offset = 0, int count = 0) {
  Ctl *m = newCtl(op);
  m->slot = slot;
  if (t) m->t = *t;
  m->ack = ack;
  m->round = round;
  m->offset = offset;
  m->count = count;
  send(pe, m);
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

static unsigned char *buf(size_t n) {
  auto &b = CpvAccess(pd)->buf;
  if (b.size() < n) b.resize(n);
  return b.data();
}

// CmiPut, CmiGet and CmiSignal return a code that must be checked
static void ok(int rc, const char *what) {
  if (rc != CMI_REGION_OK) fail("%s returned %d", what, rc);
}

static std::atomic<int> g_detached{0}; // CmiDetachTarget calls by OP_DETACH

// What each case does with the messages its origins and PE 0 receive.
static void (*g_onAck)(Ctl *) = nullptr; // on PE 0
static void (*g_onCtl)(Ctl *) = nullptr; // other ops, on any PE

static void ctlHandler(void *vmsg) {
  Ctl *m = (Ctl *)vmsg;
  switch (m->op) {
  case OP_ATTACH:
    attOf(m);
    break;
  case OP_DETACH: {
    CmiAttachment &a = att(m->slot);
    if (a != nullptr) {
      g_detached++; // before the detach, which may complete a destroy
      CmiDetachTarget(a, nullptr, nullptr);
      a = nullptr;
    }
    break;
  }
  case OP_SIGNAL: {
    int rc = CmiSignal(attOf(m));
    if (rc != CMI_REGION_OK) fail("CmiSignal returned %d", rc);
    break;
  }
  case OP_PUT: {
    unsigned char *b = buf(m->count);
    fill(b, m->round, m->slot, m->offset, m->count);
    int rc = CmiPut(attOf(m), m->offset, b, m->count, nullptr, nullptr,
                    nullptr);
    if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
    break;
  }
  case OP_ACK:
    g_onAck(m);
    break;
  default:
    g_onCtl(m);
    CmiFree(m);
    return;
  }
  if (m->ack && m->op != OP_ACK) ack0(m->op, m->round, nullptr, m->slot);
  CmiFree(m);
}

static int npes() { return CmiNumPes(); }

// ---------------------------------------------------------------- signal
namespace sig {
CmiCounter c;
CmiTarget t;
int round, actions, acks;
int N(int r) { return 1 + r % 7; }
void sendRound(int r) {
  for (int i = 0; i < N(r); i++) sendOp(i % npes(), OP_SIGNAL, 0, &t, 0);
}
void done(void *) {
  if (actions != kRounds) fail("%d actions for %d rounds", actions, kRounds);
  if (g_detached.load() != npes())
    fail("the destroy completed after %d of %d detaches", g_detached.load(),
         npes());
  pass("each round fired once; the destroy completed after every detach");
}
void onRound(void *, CmiCounter cc) {
  actions++;
  if (cc != c || CmiCounterValue(c) != 0 || actions != round)
    fail("action %d in round %d, value %d", actions, round,
         CmiCounterValue(c));
  if (round == kRounds) {
    // destroy first: it completes only once every PE has detached
    CmiCounterDestroy(c, 0, done, nullptr);
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 0);
    return;
  }
  round++;
  CmiCounterRearm(c, N(round));
  sendRound(round);
}
void onAck(Ctl *) {}
void start() {
  g_onAck = onAck;
  c = CmiCounterCreate(N(1), CmiCounterActionFn(onRound, nullptr), 0);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  round = 1;
  sendRound(1);
}
} // namespace sig

// ---------------------------------------------------------- put, rounds
namespace put {
bool variable;
std::vector<unsigned char> userMem;
unsigned char *base;
CmiRegion r;
CmiCounter c;
std::vector<CmiTarget> t;
int round, actions, acks;
int K(int rr) { return variable ? 1 + rr % npes() : npes(); }
void sendRound(int rr) {
  for (int o = 0; o < K(rr); o++)
    for (int h = 0; h < 2; h++)
      sendOp(o, OP_PUT, o, &t[o], 0, rr, h * kPiece / 2, kPiece / 2);
}
void rearmAndSend() {
  round++;
  CmiCounterRearm(c, 2 * K(round));
  sendRound(round);
}
int dones;
void allDone(void *) {
  if (++dones == 2)
    pass(variable ? "variable origins, re-armed in a later handler"
                  : "two puts per origin per round");
}
void onRound(void *, CmiCounter) {
  actions++;
  if (actions != round) fail("action %d in round %d", actions, round);
  for (int o = 0; o < K(round); o++)
    expect(base + o * kPiece, round, o, 0, kPiece, "piece");
  if (round == kRounds) {
    for (int o = 0; o < npes(); o++) sendOp(o, OP_DETACH, o, nullptr, 1);
  } else if (variable) {
    sendOp(0, OP_STEP, 0, nullptr, 0);
  } else {
    rearmAndSend();
  }
}
void onCtl(Ctl *m) {
  if (m->op == OP_STEP) rearmAndSend();
}
void onAck(Ctl *) {
  if (++acks < npes()) return;
  CmiRegionDestroy(r, 0, allDone, nullptr);
  CmiCounterDestroy(c, 0, allDone, nullptr);
}
void start(bool var) {
  variable = var;
  g_onAck = onAck;
  g_onCtl = onCtl;
  size_t bytes = (size_t)npes() * kPiece;
  if (variable) {
    base = (unsigned char *)CmiRegionAlloc(bytes, CMI_MEM_HOST, 0, 0, &r);
  } else {
    userMem.assign(bytes, 0);
    base = userMem.data();
    r = CmiRegionCreate(base, bytes, CMI_MEM_HOST, 0, 0);
  }
  for (int o = 0; o < npes(); o++)
    if (CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0) != o)
      fail("piece numbers");
  c = CmiCounterCreate(2 * K(1), CmiCounterActionFn(onRound, nullptr), 0);
  for (int o = 0; o < npes(); o++) t.push_back(CmiTargetMake(r, o, c));
  round = 1;
  sendRound(1);
}
} // namespace put

// ----------------------------------------------------------------- auto
namespace autom {
// PE 0
std::vector<unsigned char> mem;
CmiRegion r;
CmiCounter c;
std::vector<CmiTarget> t;
std::vector<CmiAttachment> credits;
int known, actions, acks;
bool pending;
// origins
void putNext() {
  PeData *p = CpvAccess(pd);
  p->round++;
  int o = CmiMyPe();
  unsigned char *b = buf(kPiece);
  fill(b, p->round, o, 0, kPiece);
  // no source completion: the buffer is reused only after the owner's
  // credit, which follows its read
  int rc = CmiPut(att(o), 0, b, kPiece, nullptr, nullptr, nullptr);
  if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
}
void onCredit(void *, CmiCounter) { putNext(); }
void creditDone(void *) { ack0(OP_END); }
void signalCredits() {
  for (CmiAttachment a : credits)
    if (CmiSignal(a) != CMI_REGION_OK) fail("CmiSignal");
}
void counterDone(void *) { pass("automatic re-arm, paced by credits"); }
void onRound(void *, CmiCounter cc) {
  actions++;
  if (CmiCounterValue(cc) != npes())
    fail("the counter was not re-armed before the action (value %d)",
         CmiCounterValue(cc));
  for (int o = 0; o < npes(); o++)
    expect(mem.data() + o * kPiece, actions, o, 0, kPiece, "piece");
  if (actions == kRounds) {
    for (CmiAttachment a : credits) CmiDetachTarget(a, nullptr, nullptr);
    credits.clear();
    for (int o = 0; o < npes(); o++) sendOp(o, OP_END, o, nullptr, 0);
    return;
  }
  if (known < npes()) pending = true;
  else signalCredits();
}
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  int o = CmiMyPe();
  if (m->op == OP_SETUP) {
    att(o) = CmiAttachTarget(&m->t);
    p->local = CmiCounterCreate(
        1, CmiCounterActionFn(onCredit, nullptr), CMI_COUNTER_AUTO_REARM);
    CmiTarget credit = CmiTargetMake(nullptr, CMI_PIECE_ALL, p->local);
    ack0(OP_SETUP, 0, &credit, o);
    putNext();
  } else if (m->op == OP_END) {
    CmiDetachTarget(att(o), nullptr, nullptr);
    att(o) = nullptr;
    CmiCounterDestroy(p->local, 0, creditDone, nullptr);
    p->local = nullptr;
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_SETUP) {
    credits[m->slot] = CmiAttachTarget(&m->t);
    if (++known == npes() && pending) {
      pending = false;
      signalCredits();
    }
  } else if (m->tag == OP_END && ++acks == npes()) {
    CmiRegionDestroy(r, 0, nullptr, nullptr);
    CmiCounterDestroy(c, 0, counterDone, nullptr);
  }
}
void start() {
  g_onAck = onAck;
  g_onCtl = onCtl;
  mem.assign((size_t)npes() * kPiece, 0);
  r = CmiRegionCreate(mem.data(), mem.size(), CMI_MEM_HOST, 0, 0);
  for (int o = 0; o < npes(); o++)
    CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0);
  c = CmiCounterCreate(npes(), CmiCounterActionFn(onRound, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  credits.assign(npes(), nullptr);
  for (int o = 0; o < npes(); o++) {
    CmiTarget tt = CmiTargetMake(r, o, c);
    sendOp(o, OP_SETUP, o, &tt, 0);
  }
}
} // namespace autom

// ---------------------------------------------------------------- local
namespace localm {
const int K = 4;
std::vector<unsigned char> mem;
CmiRegion r;
CmiCounter c;
std::vector<CmiTarget> t;
int round, localAcks, endAcks;
bool fired;
void sendRound(int rr) {
  for (int o = 0; o < npes(); o++) sendOp(o, OP_GO, o, &t[o], 0, rr);
}
void maybeNext() {
  if (!fired || localAcks < npes()) return;
  fired = false;
  localAcks = 0;
  if (round == kRounds) {
    for (int o = 0; o < npes(); o++) sendOp(o, OP_END, o, nullptr, 0);
    return;
  }
  round++;
  CmiCounterRearm(c, K * npes());
  sendRound(round);
}
void onRound(void *, CmiCounter) {
  for (int o = 0; o < npes(); o++)
    expect(mem.data() + o * kPiece, round, o, 0, kPiece, "piece");
  fired = true;
  maybeNext();
}
// on an origin, once per K puts
void onLocal(void *, CmiCounter) { ack0(OP_GO, CpvAccess(pd)->round); }
void counterDone(void *) { pass("one source completion per K puts"); }
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_GO) {
    if (p->local == nullptr)
      p->local = CmiCounterCreate(K, CmiCounterActionFn(onLocal, nullptr),
                                  CMI_COUNTER_AUTO_REARM);
    p->round = m->round;
    CmiAttachment a = attOf(m);
    unsigned char *b = buf(kPiece);
    fill(b, m->round, m->slot, 0, kPiece);
    for (int j = 0; j < K; j++) {
      int rc = CmiPut(a, j * (kPiece / K), b + j * (kPiece / K), kPiece / K,
                      nullptr, p->local, nullptr);
      if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
    }
  } else if (m->op == OP_END) {
    CmiDetachTarget(att(m->slot), nullptr, nullptr);
    att(m->slot) = nullptr;
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    p->local = nullptr;
    ack0(OP_END);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO) {
    if (m->round != round) fail("source completion for round %d in round %d",
                                m->round, round);
    localAcks++;
    maybeNext();
  } else if (m->tag == OP_END && ++endAcks == npes()) {
    CmiRegionDestroy(r, 0, nullptr, nullptr);
    CmiCounterDestroy(c, 0, counterDone, nullptr);
  }
}
void start() {
  g_onAck = onAck;
  g_onCtl = onCtl;
  mem.assign((size_t)npes() * kPiece, 0);
  r = CmiRegionCreate(mem.data(), mem.size(), CMI_MEM_HOST, 0, 0);
  for (int o = 0; o < npes(); o++)
    CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0);
  c = CmiCounterCreate(K * npes(), CmiCounterActionFn(onRound, nullptr), 0);
  for (int o = 0; o < npes(); o++) t.push_back(CmiTargetMake(r, o, c));
  round = 1;
  sendRound(1);
}
} // namespace localm

// ------------------------------------------------------------------ get
namespace getm {
const int kBytes = 128;
int got, ended;
void untouched(void *, CmiCounter) { fail("a get decremented the target's counter"); }
void onGot(void *, CmiCounter) {
  PeData *p = CpvAccess(pd);
  int owner = (CmiMyPe() + npes() - 1) % npes();
  expect(p->dst.data(), 0, owner, 0, kBytes, "whole region");
  expect(p->dst2.data(), 0, owner, 32, 16, "16 bytes at offset 32");
  ack0(OP_GO);
}
void ownerDone(void *) { ack0(OP_END); }
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_SETUP) {
    p->mem = (unsigned char *)CmiRegionAlloc(kBytes, CMI_MEM_HOST, 0, 0,
                                             &p->region);
    fill(p->mem, 0, CmiMyPe(), 0, kBytes);
    p->counter = CmiCounterCreate(1, CmiCounterActionFn(untouched, nullptr), 0);
    CmiTarget t = CmiTargetMake(p->region, CMI_PIECE_ALL, p->counter);
    sendOp((CmiMyPe() + 1) % npes(), OP_GO, 0, &t, 0);
  } else if (m->op == OP_GO) {
    CmiAttachment a = attOf(m);
    p->local = CmiCounterCreate(2, CmiCounterActionFn(onGot, nullptr), 0);
    p->dst.assign(kBytes, 0);
    p->dst2.assign(16, 0);
    if (CmiGet(p->dst.data(), kBytes, nullptr, a, 0, p->local, nullptr) !=
            CMI_REGION_OK ||
        CmiGet(p->dst2.data(), 16, nullptr, a, 32, p->local, nullptr) !=
            CMI_REGION_OK)
      fail("CmiGet");
  } else if (m->op == OP_END) {
    if (CmiCounterValue(p->counter) != 1)
      fail("the target's counter is %d, not 1", CmiCounterValue(p->counter));
    CmiDetachTarget(att(0), nullptr, nullptr);
    att(0) = nullptr;
    CmiCounterDestroy(p->local, 0, nullptr, nullptr);
    CmiRegionDestroy(p->region, 0, nullptr, nullptr);
    CmiCounterDestroy(p->counter, 0, ownerDone, nullptr);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO && ++got == npes()) {
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_END, 0, nullptr, 0);
  } else if (m->tag == OP_END && ++ended == npes()) {
    pass("gets from the next PE's region; the target's counter untouched");
  }
}
void start() {
  g_onAck = onAck;
  g_onCtl = onCtl;
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_SETUP, 0, nullptr, 0);
}
} // namespace getm

// ------------------------------------------------------------ nocounter
namespace nocount {
const int kR = 20;
std::vector<unsigned char> mem;
CmiRegion r;
std::vector<CmiTarget> t;
int round, acks;
void sendRound(int rr) {
  for (int o = 0; o < npes(); o++)
    sendOp(o, OP_PUT, o, &t[o], 1, rr, 0, kPiece);
}
void regionDone(void *) { pass("puts through targets with no counter"); }
void onAck(Ctl *m) {
  if (m->tag == OP_PUT) {
    if (++acks < npes()) return;
    acks = 0;
    for (int o = 0; o < npes(); o++)
      expect(mem.data() + o * kPiece, round, o, 0, kPiece, "piece");
    if (round < kR) {
      sendRound(++round);
    } else {
      for (int o = 0; o < npes(); o++) sendOp(o, OP_DETACH, o, nullptr, 1);
    }
  } else if (m->tag == OP_DETACH && ++acks == npes()) {
    CmiRegionDestroy(r, 0, regionDone, nullptr);
  }
}
void start() {
  g_onAck = onAck;
  mem.assign((size_t)npes() * kPiece, 0);
  r = CmiRegionCreate(mem.data(), mem.size(), CMI_MEM_HOST, 0, 0);
  for (int o = 0; o < npes(); o++) {
    CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0);
    t.push_back(CmiTargetMake(r, o, nullptr));
  }
  round = 1;
  sendRound(1);
}
} // namespace nocount

// --------------------------------------------------------------- combos
namespace combos {
const int kB = 64;
int origin;
unsigned char *A, *B, *C, *E[2];
CmiRegion rA, rB, rC, rE[2];
CmiCounter cAB, c1, c2, d[2];
CmiTarget tA, tB, t1, t2, tE[2];
bool fired1, fired2;
int parityRound, acks, dones;
const int kParityRounds = 8;
void allDone(void *) {
  if (++dones == 10) pass("shared counter, shared piece, two buffers by parity");
}
void teardown() {
  for (int s = 0; s < 6; s++) sendOp(origin, OP_DETACH, s, nullptr, 1);
}
void parityPut(int rr) {
  int k = rr % 2;
  sendOp(origin, OP_PUT, 4 + k, &tE[k], 0, rr, 0, kB);
}
void onE(void *arg, CmiCounter) {
  int k = (int)(intptr_t)arg;
  if (k != parityRound % 2) fail("parity counter %d fired in round %d", k, parityRound);
  expect(E[k], parityRound, 4 + k, 0, kB, "this round's buffer");
  if (parityRound > 1)
    expect(E[1 - k], parityRound - 1, 4 + (1 - k), 0, kB,
           "the other buffer, still last round's");
  CmiCounterRearm(d[k], 1);
  if (parityRound == kParityRounds) teardown();
  else parityPut(++parityRound);
}
void onC(void *arg, CmiCounter) {
  if (arg == (void *)1) {
    // the same piece again, through the second target
    fired1 = true;
    sendOp(origin, OP_PUT, 3, &t2, 0, 3, 0, 32);
    return;
  }
  if (!fired1) fail("the second target's counter fired first");
  fired2 = true;
  // the put through t2 wrote the piece last; the bytes outside it are
  // untouched
  expect(C + 16, 3, 3, 0, 32, "the shared piece");
  for (int i = 0; i < 16; i++)
    if (C[i] != 0 || C[48 + i] != 0) fail("a byte outside the piece changed");
  parityRound = 1;
  parityPut(1);
}
void onAB(void *, CmiCounter) {
  expect(A, 1, 0, 0, kB, "region A");
  expect(B, 1, 1, 0, kB, "region B");
  // the same piece through two targets with two counters
  sendOp(origin, OP_PUT, 2, &t1, 0, 2, 0, 32);
}
void onAck(Ctl *m) {
  if (m->tag == OP_DETACH && ++acks == 6) {
    CmiRegion rs[5] = {rA, rB, rC, rE[0], rE[1]};
    CmiCounter cs[5] = {cAB, c1, c2, d[0], d[1]};
    for (CmiRegion x : rs) CmiRegionDestroy(x, 0, allDone, nullptr);
    for (CmiCounter x : cs) CmiCounterDestroy(x, 0, allDone, nullptr);
  }
}
void start() {
  g_onAck = onAck;
  origin = npes() - 1;
  A = (unsigned char *)CmiRegionAlloc(kB, CMI_MEM_HOST, 0, 0, &rA);
  B = (unsigned char *)CmiRegionAlloc(kB, CMI_MEM_HOST, 0, 0, &rB);
  C = (unsigned char *)CmiRegionAlloc(kB, CMI_MEM_HOST, 0, 0, &rC);
  memset(C, 0, kB);
  for (int k = 0; k < 2; k++)
    E[k] = (unsigned char *)CmiRegionAlloc(kB, CMI_MEM_HOST, 0, 0, &rE[k]);
  cAB = CmiCounterCreate(4, CmiCounterActionFn(onAB, nullptr), 0);
  tA = CmiTargetMake(rA, CMI_PIECE_ALL, cAB);
  tB = CmiTargetMake(rB, CMI_PIECE_ALL, cAB);
  CmiRegionAddPiece(rC, 16, 32, nullptr, 0);
  c1 = CmiCounterCreate(1, CmiCounterActionFn(onC, (void *)1), 0);
  c2 = CmiCounterCreate(1, CmiCounterActionFn(onC, (void *)2), 0);
  t1 = CmiTargetMake(rC, 0, c1);
  t2 = CmiTargetMake(rC, 0, c2);
  for (int k = 0; k < 2; k++) {
    d[k] = CmiCounterCreate(1, CmiCounterActionFn(onE, (void *)(intptr_t)k), 0);
    tE[k] = CmiTargetMake(rE[k], CMI_PIECE_ALL, d[k]);
  }
  // one counter for two regions: two puts into each, at two offsets
  for (int h = 0; h < 2; h++) {
    sendOp(origin, OP_PUT, 0, &tA, 0, 1, h * kB / 2, kB / 2);
    sendOp(origin, OP_PUT, 1, &tB, 0, 1, h * kB / 2, kB / 2);
  }
}
} // namespace combos

// -------------------------------------------------------------- actions
namespace actions {
const int kR = 5;
int origin;
CmiCounter h, z;
CmiTarget th, tz;
int hRound, zRound, acks, dones;
void allDone(void *) {
  if (++dones == 2) pass("a handler action and no action");
}
void startNone() {
  z = CmiCounterCreate(2, CmiCounterActionNone(), 0);
  tz = CmiTargetMake(nullptr, CMI_PIECE_ALL, z);
  zRound = 1;
  sendOp(origin, OP_SIGNAL, 1, &tz, 0);
  sendOp(origin, OP_SIGNAL, 1, &tz, 0);
  sendOp(0, OP_STEP, 0, nullptr, 0);
}
void firedHandler(void *vmsg) {
  CmiCounterFiredMsg *m = (CmiCounterFiredMsg *)vmsg;
  if (m->counter != h || (int)m->round != hRound)
    fail("handler action: counter %p round %u, expected %p round %d",
         (void *)m->counter, m->round, (void *)h, hRound);
  CmiFree(m);
  if (hRound == kR) {
    startNone();
    return;
  }
  hRound++;
  CmiCounterRearm(h, 1);
  sendOp(origin, OP_SIGNAL, 0, &th, 0);
}
void onCtl(Ctl *m) {
  if (m->op != OP_STEP) return;
  int v = CmiCounterValue(z);
  if (v < 0) fail("value %d", v);
  if (v > 0) {
    sendOp(0, OP_STEP, 0, nullptr, 0); // poll again
    return;
  }
  if (zRound == kR) {
    sendOp(origin, OP_DETACH, 0, nullptr, 1);
    sendOp(origin, OP_DETACH, 1, nullptr, 1);
    return;
  }
  zRound++;
  CmiCounterRearm(z, 2);
  sendOp(origin, OP_SIGNAL, 1, &tz, 0);
  sendOp(origin, OP_SIGNAL, 1, &tz, 0);
  sendOp(0, OP_STEP, 0, nullptr, 0);
}
void onAck(Ctl *) {
  if (++acks < 2) return;
  CmiCounterDestroy(h, 0, allDone, nullptr);
  CmiCounterDestroy(z, 0, allDone, nullptr);
}
void start() {
  g_onAck = onAck;
  g_onCtl = onCtl;
  origin = npes() - 1;
  h = CmiCounterCreate(1, CmiCounterActionHandler(CpvAccess(firedIdx)), 0);
  th = CmiTargetMake(nullptr, CMI_PIECE_ALL, h);
  hRound = 1;
  sendOp(origin, OP_SIGNAL, 0, &th, 0);
}
} // namespace actions

// ------------------------------------------------------------- teardown
namespace tdown {
int step, acks, last;
bool r1Done, k1Done, r2Done, k2Done, k2cDone, r4Called;
CmiRegion R1, R2, R3, R4;
CmiCounter K1, K2, K2c, K4;
CmiTarget T1, T2, T2c, T3;
std::vector<unsigned char> mem1(64), mem2(64);
void never(void *, CmiCounter) { fail("a counter with no contributions fired"); }
void next();
void r1(void *) {
  if (g_detached.load() != npes())
    fail("the region's destroy completed after %d of %d detaches",
         g_detached.load(), npes());
  r1Done = true;
  next();
}
void k1(void *) {
  k1Done = true;
  next();
}
// Step 2's destroys complete although no origin calls CmiDetachTarget
// before step 3 (the detached case checks the origins' handles).
void r2(void *) {
  r2Done = true;
  next();
}
void k2(void *) {
  k2Done = true;
  next();
}
void k2c(void *) {
  k2cDone = true;
  next();
}
void r3(void *) {
  // a registration for a destroyed generation is answered with a detach
  // request (late_attach checks that); the origin then detaches its handle
  sendOp(last, OP_ATTACH, 2, &T3, 1);
}
void k4(void *) {
  if (!r4Called) fail("the counter's destroy completed before its region's");
  pass("FIFO reuse, destroy completion, detach requests, late attach");
}
void fifo() {
  CmiCounter a = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiCounter b = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiCounter c = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiTarget ta = CmiTargetMake(nullptr, 0, a), tb = CmiTargetMake(nullptr, 0, b);
  CmiCounterDestroy(b, 0, nullptr, nullptr);
  CmiCounterDestroy(a, 0, nullptr, nullptr);
  CmiCounter x = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiCounter y = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiTarget tx = CmiTargetMake(nullptr, 0, x), ty = CmiTargetMake(nullptr, 0, y);
  if (tx.counterIndex != tb.counterIndex || tx.counterGen != tb.counterGen + 1 ||
      ty.counterIndex != ta.counterIndex || ty.counterGen != ta.counterGen + 1)
    fail("counter reuse: (%u,%u) (%u,%u) after freeing (%u,%u) then (%u,%u)",
         tx.counterIndex, tx.counterGen, ty.counterIndex, ty.counterGen,
         tb.counterIndex, tb.counterGen, ta.counterIndex, ta.counterGen);
  CmiCounterDestroy(x, 0, nullptr, nullptr);
  CmiCounterDestroy(y, 0, nullptr, nullptr);
  CmiCounterDestroy(c, 0, nullptr, nullptr);
  CmiRegion p = CmiRegionCreate(mem1.data(), 64, CMI_MEM_HOST, 0, 0);
  CmiRegion q = CmiRegionCreate(mem2.data(), 64, CMI_MEM_HOST, 0, 0);
  CmiTarget tp = CmiTargetMake(p, CMI_PIECE_ALL, nullptr);
  CmiTarget tq = CmiTargetMake(q, CMI_PIECE_ALL, nullptr);
  CmiRegionDestroy(q, 0, nullptr, nullptr);
  CmiRegionDestroy(p, 0, nullptr, nullptr);
  CmiRegion s = CmiRegionCreate(mem1.data(), 64, CMI_MEM_HOST, 0, 0);
  CmiRegion u = CmiRegionCreate(mem2.data(), 64, CMI_MEM_HOST, 0, 0);
  CmiTarget ts = CmiTargetMake(s, CMI_PIECE_ALL, nullptr);
  CmiTarget tu = CmiTargetMake(u, CMI_PIECE_ALL, nullptr);
  if (ts.regionSlot != tq.regionSlot || ts.regionGen != tq.regionGen + 1 ||
      tu.regionSlot != tp.regionSlot || tu.regionGen != tp.regionGen + 1)
    fail("region slot reuse");
  CmiRegionDestroy(s, 0, nullptr, nullptr);
  CmiRegionDestroy(u, 0, nullptr, nullptr);
}
void next() {
  if (step == 1 && r1Done && k1Done && acks == npes()) {
    // CMI_DESTROY_DETACH_ALL: the owner ends every registration itself, of
    // a region and of a counter-only target
    step = 2;
    acks = 0;
    CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &R2);
    K2 = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
    T2 = CmiTargetMake(R2, CMI_PIECE_ALL, K2);
    K2c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
    T2c = CmiTargetMake(nullptr, CMI_PIECE_ALL, K2c);
    for (int pe = 0; pe < npes(); pe++) {
      sendOp(pe, OP_ATTACH, 1, &T2, 1);
      sendOp(pe, OP_ATTACH, 3, &T2c, 1);
    }
  } else if (step == 2 && r2Done && k2Done && k2cDone) {
    step = 3;
    acks = 0;
    for (int pe = 0; pe < npes(); pe++) {
      sendOp(pe, OP_DETACH, 1, nullptr, 1);
      sendOp(pe, OP_DETACH, 3, nullptr, 1);
    }
  }
}
// The last attach ack has arrived, and the registration was queued before
// it: one more pass of the default scheduler, which serves the urgent queue
// first, has handled it before this runs (not so with +randomized_msgq).
// Step 5 runs here after the counter's destroy was called, and only then
// destroys the region the counter's destroy waits for.
void onCtl(Ctl *m) {
  if (m->op != OP_STEP) return;
  if (step == 1) {
    CmiRegionDestroy(R1, 0, r1, nullptr);
    CmiCounterDestroy(K1, 0, k1, nullptr);
    if (!g_randomized && (r1Done || k1Done))
      fail("a destroy completed while origins were attached");
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 1);
  } else if (step == 2) {
    CmiRegionDestroy(R2, CMI_DESTROY_DETACH_ALL, r2, nullptr);
    CmiCounterDestroy(K2, 0, k2, nullptr);
    CmiCounterDestroy(K2c, CMI_DESTROY_DETACH_ALL, k2c, nullptr);
  } else if (step == 5) {
    r4Called = true;
    CmiRegionDestroy(R4, 0, nullptr, nullptr);
  }
}
void onAck(Ctl *m) {
  if (step == 1) {
    if (m->tag == OP_ATTACH && ++acks == npes()) {
      acks = 0;
      sendOp(0, OP_STEP, 0, nullptr, 0);
    } else if (m->tag == OP_DETACH) {
      acks++;
      next();
    }
  } else if (step == 2 && m->tag == OP_ATTACH && ++acks == 2 * npes()) {
    sendOp(0, OP_STEP, 0, nullptr, 0);
  } else if (step == 3 && m->tag == OP_DETACH && ++acks == 2 * npes()) {
    step = 4;
    CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &R3);
    T3 = CmiTargetMake(R3, CMI_PIECE_ALL, nullptr);
    CmiRegionDestroy(R3, 0, r3, nullptr);
  } else if (step == 4 && m->tag == OP_ATTACH) {
    sendOp(last, OP_DETACH, 2, nullptr, 1);
  } else if (step == 4 && m->tag == OP_DETACH) {
    step = 5;
    CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &R4);
    K4 = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
    CmiTargetMake(R4, CMI_PIECE_ALL, K4);
    CmiCounterDestroy(K4, 0, k4, nullptr);
    sendOp(0, OP_STEP, 0, nullptr, 0);
  }
}
void start() {
  g_onAck = onAck;
  g_onCtl = onCtl;
  last = npes() - 1;
  fifo();
  step = 1;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &R1);
  K1 = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  T1 = CmiTargetMake(R1, CMI_PIECE_ALL, K1);
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_ATTACH, 0, &T1, 1);
}
} // namespace tdown

// ---------------------------------------------------------------- batch
namespace batch {
const int kTotal = 26, kB = 16;
std::vector<CmiTarget> T(kTotal);
std::vector<CmiAttachment> A(kTotal);
int known, full, ended;
int ownedBy(int pe) { return kTotal / npes() + (pe < kTotal % npes() ? 1 : 0); }
int baseOf(int pe) {
  int b = 0;
  for (int q = 0; q < pe; q++) b += ownedBy(q);
  return b;
}
void onFull(void *, CmiCounter) {
  PeData *p = CpvAccess(pd);
  for (int j = 0; j < p->owned; j++)
    expect(p->mem + j * kB, 1, p->base + j, 0, kB, "batch piece");
  ack0(OP_GO);
}
void ownerDone(void *) { ack0(OP_END); }
void onCtl(Ctl *m) {
  PeData *p = CpvAccess(pd);
  if (m->op == OP_SETUP) {
    p->owned = ownedBy(CmiMyPe());
    p->base = baseOf(CmiMyPe());
    p->mem = (unsigned char *)CmiRegionAlloc((size_t)p->owned * kB, CMI_MEM_HOST,
                                             0, 0, &p->region);
    p->counter = CmiCounterCreate(p->owned, CmiCounterActionFn(onFull, nullptr), 0);
    for (int j = 0; j < p->owned; j++) {
      CmiRegionAddPiece(p->region, (size_t)j * kB, kB, nullptr, 0);
      CmiTarget t = CmiTargetMake(p->region, j, p->counter);
      ack0(OP_SETUP, 0, &t, p->base + j);
    }
  } else if (m->op == OP_END) {
    CmiRegionDestroy(p->region, 0, nullptr, nullptr);
    CmiCounterDestroy(p->counter, 0, ownerDone, nullptr);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_SETUP) {
    T[m->slot] = m->t;
    if (++known < kTotal) return;
    CmiAttachTargets(T.data(), kTotal, A.data());
    unsigned char b[kB];
    for (int i = 0; i < kTotal; i++) {
      fill(b, 1, i, 0, kB);
      if (CmiPut(A[i], 0, b, kB, nullptr, nullptr, nullptr) != CMI_REGION_OK)
        fail("CmiPut");
    }
  } else if (m->tag == OP_GO && ++full == npes()) {
    CmiDetachTargets(A.data(), kTotal, nullptr, nullptr);
    for (int i = 0; i < kTotal; i++)
      if (A[i] != nullptr) fail("CmiDetachTargets left a handle");
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_END, 0, nullptr, 0);
  } else if (m->tag == OP_END && ++ended == npes()) {
    pass("26 targets attached and detached in batches");
  }
}
void start() {
  g_onAck = onAck;
  g_onCtl = onCtl;
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_SETUP, 0, nullptr, 0);
}
} // namespace batch

// --------------------------------------------------------------- errors
namespace errors {
unsigned char mem[64];
void never(void *, CmiCounter) { fail("the counter fired"); }
void done(void *) { pass("ECAPACITY, ENOREGION, ENOCOUNTER, EUNSUPPORTED"); }
void check(int got, int want, const char *what) {
  if (got != want) fail("%s returned %d, expected %d", what, got, want);
}
void start() {
  CmiRegion r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiRegionAddPiece(r, 0, 32, nullptr, 0);
  CmiCounter c = CmiCounterCreate(100, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget tp = CmiTargetMake(r, 0, c), tc = CmiTargetMake(nullptr, 0, c),
            tn = CmiTargetMake(r, 0, nullptr);
  CmiAttachment ap = CmiAttachTarget(&tp), ac = CmiAttachTarget(&tc),
                an = CmiAttachTarget(&tn);
  unsigned char b[64] = {0};
  const CmiLayout *layout = (const CmiLayout *)b;
  check(CmiPut(ap, 0, b, 33, nullptr, nullptr, nullptr), CMI_REGION_ECAPACITY, "a 33-byte put into 32");
  check(CmiPut(ap, 32, b, 1, nullptr, nullptr, nullptr), CMI_REGION_ECAPACITY, "a put past the end");
  check(CmiPut(ap, 33, b, 0, nullptr, nullptr, nullptr), CMI_REGION_ECAPACITY, "an offset past the end");
  check(CmiPut(ap, 16, b, 16, nullptr, nullptr, nullptr), CMI_REGION_OK, "a put of the last 16 bytes");
  check(CmiPut(ap, 0, b, 8, layout, nullptr, nullptr), CMI_REGION_EUNSUPPORTED, "a put with a layout");
  check(CmiPut(ac, 0, b, 8, nullptr, nullptr, nullptr), CMI_REGION_ENOREGION, "a put through a counter-only target");
  check(CmiGet(b, 8, nullptr, ac, 0, nullptr, nullptr), CMI_REGION_ENOREGION, "a get through a counter-only target");
  check(CmiGet(b, 33, nullptr, ap, 0, nullptr, nullptr), CMI_REGION_ECAPACITY, "a 33-byte get from 32");
  check(CmiGet(b, 8, layout, ap, 0, nullptr, nullptr), CMI_REGION_EUNSUPPORTED, "a get with a layout");
  check(CmiSignal(an), CMI_REGION_ENOCOUNTER, "a signal through a target with no counter");
  check(CmiSignal(ac), CMI_REGION_OK, "a signal");
  if (CmiCounterValue(c) != 98) fail("value %d, expected 98", CmiCounterValue(c));
  CmiDetachTarget(ap, nullptr, nullptr);
  CmiDetachTarget(ac, nullptr, nullptr);
  CmiDetachTarget(an, nullptr, nullptr);
  CmiRegionDestroy(r, 0, nullptr, nullptr);
  CmiCounterDestroy(c, 0, done, nullptr);
}
} // namespace errors

// ------------------------------------------------------------------- qd
namespace qd {
std::atomic<long> created{0}, processed{0};
void hook(int c, int p) {
  created += c;
  processed += p;
}
CmiCounter q, q2, L;
CmiRegion reg;
CmiTarget tq, tq2;
CmiAttachment a2;
int round, step, acks, dones;
bool q2Fired, lFired;
unsigned char mem[64];
void balanced(const char *when) {
  if (created.load() != processed.load())
    fail("%s: created %ld, processed %ld", when, created.load(), processed.load());
}
void sendRound(int n, int ack) {
  for (int i = 0; i < n; i++) sendOp(i % npes(), OP_SIGNAL, 0, &tq, ack);
}
void allDone(void *) {
  if (++dones < 4) return;
  balanced("after the destroys");
  pass("created and processed balance; a partly filled round holds them apart");
}
void qDone(void *arg) {
  balanced("after destroying a counter in a partly filled round");
  allDone(arg);
}
void localsFired() {
  if (!(q2Fired && lFired)) return;
  balanced("after a put with a local counter");
  // a partly filled round: two of three
  step = 3;
  CmiCounterRearm(q, 3);
  sendRound(2, 1);
}
void onQ2(void *, CmiCounter) { q2Fired = true; localsFired(); }
void onL(void *, CmiCounter) { lFired = true; localsFired(); }
void onQ(void *, CmiCounter) {
  round++;
  if (round < 2) {
    CmiCounterRearm(q, 3);
    sendRound(3, 0);
    return;
  }
  balanced("after two full rounds");
  if (created.load() != 6) fail("created %ld after two rounds of 3", created.load());
  // a put that names a local counter with an action counts twice
  reg = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  q2 = CmiCounterCreate(1, CmiCounterActionFn(onQ2, nullptr), 0);
  L = CmiCounterCreate(1, CmiCounterActionFn(onL, nullptr), 0);
  tq2 = CmiTargetMake(reg, CMI_PIECE_ALL, q2);
  a2 = CmiAttachTarget(&tq2);
  unsigned char b[64] = {0};
  if (CmiPut(a2, 0, b, 64, nullptr, L, nullptr) != CMI_REGION_OK) fail("CmiPut");
}
void onAck(Ctl *m) {
  if (step == 3 && m->tag == OP_SIGNAL && ++acks == 2) {
    if (created.load() - processed.load() != 2)
      fail("a partly filled round of 2: created %ld, processed %ld",
           created.load(), processed.load());
    step = 4;
    acks = 0;
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 1);
  } else if (step == 4 && m->tag == OP_DETACH && ++acks == npes()) {
    CmiDetachTarget(a2, nullptr, nullptr);
    CmiCounterDestroy(q, 0, qDone, nullptr);
    CmiRegionDestroy(reg, 0, allDone, nullptr);
    CmiCounterDestroy(q2, 0, allDone, nullptr);
    CmiCounterDestroy(L, 0, allDone, nullptr);
  }
}
void start() {
  g_onAck = onAck;
  CmiRegionSetQdHook(hook);
  q = CmiCounterCreate(3, CmiCounterActionFn(onQ, nullptr), 0);
  tq = CmiTargetMake(nullptr, CMI_PIECE_ALL, q);
  sendRound(3, 0);
}
} // namespace qd

// ---------------------------------------------------------------- early
namespace early {
unsigned char mem[64];
CmiRegion reg;
CmiCounter c;
CmiAttachment a;
int round;
void put(int r) {
  unsigned char b[64];
  fill(b, r, 0, 0, sizeof(b));
  if (CmiPut(a, 0, b, sizeof(b), nullptr, nullptr, nullptr) != CMI_REGION_OK)
    fail("CmiPut");
}
void onRound(void *, CmiCounter) {
  round++;
  expect(mem, round, 0, 0, sizeof(mem), "the round's data");
  if (round == 4) {
    CmiDetachTarget(a, nullptr, nullptr);
    CmiRegionDestroy(reg, 0, nullptr, nullptr);
    CmiCounterDestroy(c, 0, nullptr, nullptr);
    pass("each early round fired at its re-arm");
    return;
  }
  // the next round's contribution before the re-arm (design 4.2)
  put(round + 1);
  if (CmiCounterValue(c) != -1) fail("value %d before the re-arm", CmiCounterValue(c));
  CmiCounterRearm(c, 1);
  if (CmiCounterValue(c) != 0) fail("value %d after the re-arm", CmiCounterValue(c));
}
void start() {
  reg = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  c = CmiCounterCreate(1, CmiCounterActionFn(onRound, nullptr), 0);
  CmiTarget t = CmiTargetMake(reg, CMI_PIECE_ALL, c);
  a = CmiAttachTarget(&t);
  put(1);
}
} // namespace early


// ---------------------------------------------------------- early_local
// A local counter's early completions are no error, so its re-arm fires at
// once in every build: two puts before the re-arm, then three.
namespace earlyLocal {
unsigned char mem[64];
CmiRegion reg;
CmiAttachment a;
CmiCounter L;
int actions, expectActions;
void puts(int n) {
  unsigned char b[64] = {0};
  for (int i = 0; i < n; i++)
    if (CmiPut(a, 0, b, sizeof(b), nullptr, L, nullptr) != CMI_REGION_OK)
      fail("CmiPut");
}
void onLocal(void *, CmiCounter) {
  actions++;
  if (actions == 2) {
    // a re-arm below zero: two more rounds are complete already
    puts(3);
    if (CmiCounterValue(L) != -3) fail("value %d, not -3", CmiCounterValue(L));
  }
  if (actions == 5) {
    if (CmiCounterValue(L) != 0) fail("value %d after five rounds", CmiCounterValue(L));
    CmiDetachTarget(a, nullptr, nullptr);
    CmiCounterDestroy(L, 0, nullptr, nullptr);
    CmiRegionDestroy(reg, 0, nullptr, nullptr);
    pass("early local completions: each round fired once, at its re-arm");
    return;
  }
  CmiCounterRearm(L, 1);
}
void start() {
  reg = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiTarget t = CmiTargetMake(reg, CMI_PIECE_ALL, nullptr);
  a = CmiAttachTarget(&t);
  L = CmiCounterCreate(1, CmiCounterActionFn(onLocal, nullptr), 0);
  puts(2); // the second completes the next round before the re-arm
  if (CmiCounterValue(L) != -1) fail("value %d, not -1", CmiCounterValue(L));
}
} // namespace earlyLocal

// --------------------------------------------------------------- queued
// A counter destroyed while its message is queued, and its index reused at
// once: the message runs neither the old action nor the new one. With
// queued_early (production builds), an automatic counter whose next round
// arrives before its handler is destroyed in its action, with its message
// queued again.
namespace queued {
bool earlyRound;
int oldRuns, newRuns, autoRuns;
CmiCounter c2, ca;
CmiAttachment aa;
void oldAction(void *, CmiCounter) { oldRuns++; }
void finish(void *) {
  if (oldRuns != 0 || newRuns != 1 || autoRuns != 1)
    fail("old action %d times, new %d, automatic %d", oldRuns, newRuns, autoRuns);
  pass("a queued message of a destroyed counter runs no action");
}
void autoAction(void *, CmiCounter c) {
  autoRuns++;
  CmiDetachTarget(aa, nullptr, nullptr);
  CmiCounterDestroy(c, 0, finish, nullptr);
}
void newAction(void *, CmiCounter c) {
  newRuns++;
  ca = CmiCounterCreate(1, CmiCounterActionFn(autoAction, nullptr),
                        CMI_COUNTER_AUTO_REARM);
  CmiTarget t = CmiTargetMake(nullptr, 0, ca);
  aa = CmiAttachTarget(&t);
  ok(CmiSignal(aa), "CmiSignal");                // round 1 fires
  if (earlyRound) ok(CmiSignal(aa), "CmiSignal"); // round 2, before the handler
  CmiCounterDestroy(c, 0, nullptr, nullptr);
}
void start() {
  CmiCounter c = CmiCounterCreate(1, CmiCounterActionFn(oldAction, nullptr), 0);
  CmiTarget t = CmiTargetMake(nullptr, 0, c);
  CmiAttachment a = CmiAttachTarget(&t);
  ok(CmiSignal(a), "CmiSignal"); // fires: the message is queued
  CmiDetachTarget(a, nullptr, nullptr);
  CmiCounterDestroy(c, 0, nullptr, nullptr);
  c2 = CmiCounterCreate(1, CmiCounterActionFn(newAction, nullptr), 0);
  CmiTarget t2 = CmiTargetMake(nullptr, 0, c2);
  CmiAttachment a2 = CmiAttachTarget(&t2);
  ok(CmiSignal(a2), "CmiSignal");
  CmiDetachTarget(a2, nullptr, nullptr);
}
void startEarly() {
  earlyRound = true;
  start();
}
} // namespace queued

// ---------------------------------------------------- queued_destroying
// A round fires, and its counter's destroy is called before the counter's
// message is handled. The rules do not allow this order (CmiRegionDestroy's
// rule (1) and CmiCounterDestroy wait for the round's action to start); the
// case checks what the runtime guarantees anyway. The counter's destroy
// cannot complete, since region b, which the counter is paired with, is
// still live. The message must run no action: the action reads
// region a, whose destroy is called first and completes before the message
// (the detach notice is urgent), so an action that ran would read freed
// memory. The step that destroys b is pushed onto the queue the counter's
// message is on, behind it.
namespace queuedDestroying {
CmiRegion ra, rb;
bool ran, aDone;
void action(void *arg, CmiCounter) {
  ran = true;
  volatile unsigned char first = *(unsigned char *)arg; // the round's data
  (void)first;
}
void counterDone(void *) {
  if (ran) fail("the action ran after CmiCounterDestroy was called");
  if (!aDone) fail("the counter's destroy completed before region a's");
  pass("a fired round's action does not run once its counter's destroy is "
       "called");
}
void regionADone(void *) { aDone = true; }
void onCtl(Ctl *m) {
  if (m->op != OP_STEP) return;
  if (ran) fail("the action ran after CmiCounterDestroy was called");
  CmiRegionDestroy(rb, 0, nullptr, nullptr); // lets the counter complete
}
void start() {
  g_onCtl = onCtl;
  void *ma = CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &ra);
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &rb);
  CmiCounter c = CmiCounterCreate(1, CmiCounterActionFn(action, ma), 0);
  CmiTarget ta = CmiTargetMake(ra, CMI_PIECE_ALL, c);
  CmiTarget tb = CmiTargetMake(rb, CMI_PIECE_ALL, c); // pairs b with c
  (void)tb;
  CmiAttachment a = CmiAttachTarget(&ta);
  unsigned char *src = buf(8);
  fill(src, 1, 0, 0, 8);
  ok(CmiPut(a, 0, src, 8, nullptr, nullptr, nullptr), "CmiPut"); // fires
  CmiDetachTarget(a, nullptr, nullptr);
  CmiRegionDestroy(ra, 0, regionADone, nullptr);
  CmiCounterDestroy(c, 0, counterDone, nullptr); // waits for b
  CmiPushPE(CmiMyRank(), newCtl(OP_STEP));
}
} // namespace queuedDestroying

// ----------------------------------------------------------------- race
// Early contributions from PEs 1..P-1 racing the owner's re-arm (automatic
// or explicit) on PE 0; production builds. Each round fires exactly once;
// origins run at most one round ahead of the action.
namespace race {
const int kR = 20000;
bool autoMode = true, handlerMode = false;
std::atomic<long> total{0}, handled{0};
CmiCounter c;
int N;
void onRound(void *, CmiCounter cc) {
  long h = handled.load() + 1;
  int v = CmiCounterValue(cc);
  if (autoMode && v > N) fail("value %d above N after the automatic re-arm", v);
  if (v < -N) fail("round %ld: value %d below -N", h, v);
  if (!autoMode && h < kR) CmiCounterRearm(cc, N);
  handled.store(h, std::memory_order_release); // after the re-arm
  if (h == kR) pass("every round fired once");
  if (h > kR) fail("an extra round %ld", h);
}
void firedHandler(void *vm) {
  CmiCounterFiredMsg *m = (CmiCounterFiredMsg *)vm;
  long expect = handled.load() + 1;
  if ((long)m->round != expect) fail("round %u, expected %ld", m->round, expect);
  CmiCounter cc = m->counter;
  CmiFree(m);
  onRound(nullptr, cc);
}
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a = CmiAttachTarget(&m->t);
  for (long r = 1; r <= kR; r++) {
    while (total.load(std::memory_order_acquire) < (r - 1) * N ||
           handled.load(std::memory_order_acquire) < r - 2)
      std::this_thread::yield();
    if (CmiSignal(a) != CMI_REGION_OK) fail("CmiSignal");
    total.fetch_add(1, std::memory_order_acq_rel);
  }
  // the attachment stays: the program exits from PE 0
}
void start() {
  g_onCtl = onCtl;
  N = npes() - 1;
  if (N < 1) fail("needs two PEs or more");
  CmiCounterAction act = handlerMode ? CmiCounterActionHandler(CpvAccess(autoFiredIdx))
                                     : CmiCounterActionFn(onRound, nullptr);
  c = CmiCounterCreate(N, act, autoMode ? CMI_COUNTER_AUTO_REARM : 0);
  CmiTarget t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  for (int pe = 1; pe < npes(); pe++) sendOp(pe, OP_GO, 0, &t, 0);
}
void startExplicit() {
  autoMode = false;
  start();
}
void startHandler() {
  handlerMode = true;
  start();
}
} // namespace race

// ------------------------------------------------------------ race_data
// Puts of data from PEs 1..P-1 racing the owner's re-arm on PE 0, with two
// buffers by parity (design 4.9, pattern 2): round r lands in buffer r % 2,
// and an origin puts round r only once every contribution of the rounds
// before has been made and round r-2's action has run, so its buffer is
// free. Early contributions are part of the race, so production builds.
namespace raceData {
const int kR = 5000, kBytes = 4096;
bool autoMode = true;
std::atomic<long> total{0}, handled{0};
CmiRegion reg;
CmiCounter c;
unsigned char *mem;
int N;
unsigned char *piece(int parity, int origin) {
  return mem + ((size_t)parity * N + (origin - 1)) * kBytes;
}
void onRound(void *, CmiCounter cc) {
  long h = handled.load() + 1;
  for (int o = 1; o <= N; o++)
    expect(piece((int)(h % 2), o), (int)h, o, 0, kBytes,
           "a put racing the re-arm");
  if (!autoMode && h < kR) CmiCounterRearm(cc, N); // after the last read
  handled.store(h, std::memory_order_release);
  if (h == kR) pass("every byte of every round, with puts racing the re-arm");
}
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a[2] = {CmiAttachTarget(&m->t), CmiAttachTarget(&m->t2)};
  int o = CmiMyPe();
  unsigned char *b = buf(kBytes); // free again when CmiPut returns
  for (long r = 1; r <= kR; r++) {
    while (total.load(std::memory_order_acquire) < (r - 1) * N ||
           handled.load(std::memory_order_acquire) < r - 2)
      std::this_thread::yield();
    fill(b, (int)r, o, 0, kBytes);
    ok(CmiPut(a[r % 2], 0, b, kBytes, nullptr, nullptr, nullptr), "CmiPut");
    total.fetch_add(1, std::memory_order_acq_rel);
  }
  // the attachments stay: the program exits from PE 0
}
void start() {
  g_onCtl = onCtl;
  N = npes() - 1;
  if (N < 1) fail("needs two PEs or more");
  mem = (unsigned char *)CmiRegionAlloc((size_t)2 * N * kBytes, CMI_MEM_HOST,
                                        0, 0, &reg);
  c = CmiCounterCreate(N, CmiCounterActionFn(onRound, nullptr),
                       autoMode ? CMI_COUNTER_AUTO_REARM : 0);
  for (int par = 0; par < 2; par++)
    for (int o = 1; o <= N; o++)
      CmiRegionAddPiece(reg, ((size_t)par * N + (o - 1)) * kBytes, kBytes,
                        nullptr, 0);
  for (int o = 1; o <= N; o++) {
    Ctl *m = newCtl(OP_GO);
    m->t = CmiTargetMake(reg, o - 1, c);     // parity 0
    m->t2 = CmiTargetMake(reg, N + o - 1, c); // parity 1
    send(o, m);
  }
}
void startExplicit() {
  autoMode = false;
  start();
}
} // namespace raceData

// --------------------------------------------------------------- attach
// PEs 1..P-1 attach and detach the same targets, one by one and in
// batches, while the owner destroys them: once they finish (attach), or
// halfway with CMI_DESTROY_DETACH_ALL (attach_all). Each destroy's done
// runs once.
namespace attachm {
const int kK = 3000;
bool detachAll = false;
std::atomic<long> iters{0};
std::atomic<int> finished{0};
int dones, polls;
bool destroyed;
CmiRegion R;
CmiCounter C;
void done(void *) { dones++; }
void poll() { sendOp(0, OP_STEP, 0, nullptr, 0); }
void onCtl(Ctl *m) {
  if (m->op == OP_STEP) {
    int origins = npes() - 1;
    long total = (long)kK * origins;
    if (!destroyed && ((detachAll && iters.load() >= total / 2) ||
                       finished.load() == origins)) {
      destroyed = true;
      int f = detachAll ? CMI_DESTROY_DETACH_ALL : 0;
      CmiRegionDestroy(R, f, done, nullptr);
      CmiCounterDestroy(C, f, done, nullptr);
    }
    if (finished.load() == origins && dones == 2 && ++polls > 1000)
      pass("concurrent attaches and detaches; each destroy completed once");
    else if (dones > 2)
      fail("%d destroy callbacks for two destroys", dones);
    else
      poll();
  } else if (m->op == OP_GO) {
    CmiTarget ts[3] = {m->t, m->t2, m->t};
    for (int i = 0; i < kK; i++) {
      CmiAttachment a = CmiAttachTarget(&m->t);
      CmiAttachment b = CmiAttachTarget(&m->t2);
      CmiAttachment v[3];
      CmiAttachTargets(ts, 3, v);
      if (i & 1) {
        CmiDetachTarget(a, nullptr, nullptr);
        CmiDetachTargets(v, 3, nullptr, nullptr);
      } else {
        CmiDetachTargets(v, 3, nullptr, nullptr);
        CmiDetachTarget(a, nullptr, nullptr);
      }
      CmiDetachTarget(b, nullptr, nullptr);
      iters.fetch_add(1);
      if ((i & 63) == 0) std::this_thread::yield();
    }
    finished.fetch_add(1);
  }
}
void start() {
  g_onCtl = onCtl;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &R);
  C = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiTarget t = CmiTargetMake(R, CMI_PIECE_ALL, nullptr);
  CmiTarget tc = CmiTargetMake(nullptr, CMI_PIECE_ALL, C);
  for (int pe = 1; pe < npes(); pe++) {
    Ctl *m = newCtl(OP_GO);
    m->t = t;
    m->t2 = tc;
    send(pe, m);
  }
  poll();
}
void startAll() {
  detachAll = true;
  start();
}
} // namespace attachm

// --------------------------------------------------------- auto_handler
// A handler action with CMI_COUNTER_AUTO_REARM: the counter is re-armed
// before the handler gets its message.
namespace autoHandler {
const int kR = 200;
CmiCounter c;
CmiTarget t;
int round = 1;
void fired(void *vm) {
  CmiCounterFiredMsg *m = (CmiCounterFiredMsg *)vm;
  if (m->counter != c || (int)m->round != round)
    fail("round %u, expected %d", m->round, round);
  if (CmiCounterValue(c) != 1)
    fail("value %d: not re-armed before the handler", CmiCounterValue(c));
  CmiFree(m);
  if (round == kR) {
    CmiCounterDestroy(c, 0, nullptr, nullptr);
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 0);
    pass("a handler action re-armed automatically");
    return;
  }
  round++;
  sendOp(round % npes(), OP_SIGNAL, 0, &t, 0);
}
void start() {
  c = CmiCounterCreate(1, CmiCounterActionHandler(CpvAccess(autoFiredIdx)),
                       CMI_COUNTER_AUTO_REARM);
  t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  sendOp(round % npes(), OP_SIGNAL, 0, &t, 0);
}
} // namespace autoHandler

// ---------------------------------------------------------- destroy_order
namespace destroyOrder {
const int kIters = 50;
CmiRegion r;
int origin, iter, early;
bool detachSent, doneRan, acked;
void start();
void maybeNext() {
  if (!doneRan || !acked) return;
  if (++iter < kIters) {
    start();
    return;
  }
  char what[160];
  snprintf(what, sizeof(what),
           "in %d of %d rounds the destroy completed before the origin's "
           "registration arrived", early, kIters);
  pass(what);
}
void done(void *) {
  if (!detachSent) early++; // completed while the origin was attached
  doneRan = true;
  maybeNext();
}
void sendDetach(void *, double) {
  detachSent = true;
  sendOp(origin, OP_DETACH, 0, nullptr, 1);
}
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a = attOf(m);
  unsigned char *b = buf(8);
  memset(b, 1, 8);
  int rc = CmiPut(a, 0, b, 8, nullptr, nullptr, nullptr);
  if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
  ack0(OP_GO); // "done", a message of the application
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO) {
    CmiRegionDestroy(r, 0, done, nullptr);
    CcdCallFnAfter(sendDetach, nullptr, 5.0);
  } else if (m->tag == OP_DETACH) {
    acked = true;
    maybeNext();
  }
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  origin = npes() - 1;
  detachSent = doneRan = acked = false;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  sendOp(origin, OP_GO, 0, &t, 0);
}
} // namespace destroyOrder

// ----------------------------------------------------------- destroy_wait
namespace destroyWait {
// The owner destroys on the origin's acknowledgement of its attach, which
// can overtake the origin's registration (CmiRegionDestroy's rule): the
// destroy then completes at once, as the rule allows, and the case tries
// again with a new region and a new attachment, up to kTries times. A
// destroy whose done runs before the origin was told to detach is such a
// try; one that found the registration waits for the detach.
const int kTries = 50;
CmiRegion r;
int origin, slot, earlyTries;
bool detachSent; // this try's OP_DETACH
void attach();
void done(void *) {
  if (detachSent) {
    char what[160];
    snprintf(what, sizeof(what),
             "the destroy completed once the origin detached (%d earlier "
             "tries completed before its registration arrived)", earlyTries);
    pass(what);
  }
  earlyTries++;
  if (++slot == kTries)
    fail("in all %d tries the destroy completed before the origin's "
         "registration arrived", kTries);
  attach();
}
void detachLater(void *arg, double) {
  int s = (int)(intptr_t)arg;
  if (s == slot) detachSent = true;
  sendOp(origin, OP_DETACH, s, nullptr, 0);
}
void onAck(Ctl *m) {
  if (m->tag != OP_ATTACH || m->slot != slot) return;
  int s = slot; // done may run inside the destroy and start the next try
  CmiRegionDestroy(r, 0, done, nullptr);
  CcdCallFnAfter(detachLater, (void *)(intptr_t)s, 600.0);
}
void attach() {
  detachSent = false;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  sendOp(origin, OP_ATTACH, slot, &t, 1);
}
void start() {
  g_onAck = onAck;
  origin = npes() - 1;
  attach();
}
} // namespace destroyWait

// ------------------------------------------- done_order_old, done_order_new
namespace doneOrder {
const int kIters = 20;
bool useCallback;
CmiRegion r;
int iter, early;
double originAttachedAt; // on the origin
void tellOwner() {
  Ctl *m = newCtl(OP_ACK);
  m->tag = OP_GO;
  m->time = originAttachedAt;
  send(0, m);
}
void detached(void *) { tellOwner(); }
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  originAttachedAt = CmiWallTimer(); // before the registration is queued
  CmiAttachment a = CmiAttachTarget(&m->t);
  unsigned char *b = buf(8);
  memset(b, 1, 8);
  ok(CmiPut(a, 0, b, 8, nullptr, nullptr, nullptr), "CmiPut");
  if (useCallback) {
    CmiDetachTarget(a, detached, nullptr);
  } else {
    CmiDetachTarget(a, nullptr, nullptr);
    tellOwner();
  }
}
void start();
double attachedAt; // on the owner: the origin's attach time
void destroyed(void *) {
  // the registration was queued after attachedAt, and waits g_regDelayMs
  // before it is sent, so a destroy that completes earlier did not wait
  // for it
  if (CmiWallTimer() < attachedAt + g_regDelayMs * 1e-3) early++;
  if (++iter < kIters) {
    start();
    return;
  }
  if (useCallback && early != 0)
    fail("in %d of %d rounds the destroy completed before the origin's "
         "registration was sent, although the origin said done from its "
         "detach callback", early, kIters);
  if (!useCallback && early == 0)
    fail("no destroy completed before the registration was sent: this case "
         "cannot show the order it is meant to show");
  char what[200];
  snprintf(what, sizeof(what),
           "in %d of %d rounds the destroy completed before the origin's "
           "registration was sent (%s; registrations held %d ms%s)", early,
           kIters, useCallback ? "done sent from the detach callback"
                               : "done sent right after the detach",
           g_regDelayMs, g_noticeFirst ? ", notices first" : "");
  pass(what);
}
void onAck(Ctl *m) {
  if (m->tag != OP_GO) return;
  attachedAt = m->time;
  CmiRegionDestroy(r, 0, destroyed, nullptr);
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  if (npes() < 2) fail("needs two PEs or more");
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  sendOp(npes() - 1, OP_GO, 0, &t, 0);
}
void startOld() {
  if (g_regDelayMs <= 0)
    fail("needs +region_test_registration_delay (error-checking builds)");
  useCallback = false;
  start();
}
void startNew() {
  useCallback = true;
  start();
}
} // namespace doneOrder

// ------------------------------------------------------ detach_done_batch
// PE 0 owns region rA and counter cA (target tA has both); PE 1 owns region
// rB (target tB, no counter) and counter cB (target tC, counter only). The
// origin, the last PE, attaches tA, tB, tC and tA again (one registration),
// contributes through each, and later detaches all four in one
// CmiDetachTargets with a done callback. Each owner destroys its objects
// before that, once their registrations have arrived, so the destroys
// complete as the notices are applied, and queue their done messages
// before the replies go out.
namespace doneBatch {
CmiRegion rA, rB;
CmiCounter cA, cB;
CmiTarget tA;
CmiAttachment atts[4]; // on the origin
// on owner PE 0 and 1: its region's and its counter's destroy completed
bool destroyed[2][2];
std::atomic<int> callbacks{0};
int ends, checks;
int origin() { return npes() - 1; }
void ownerDone(void *which) { destroyed[CmiMyPe()][(intptr_t)which] = true; }
void detached(void *) {
  if (++callbacks != 1)
    fail("the batch's done callback ran %d times", callbacks.load());
  sendOp(0, OP_CHECK, 0, nullptr, 0);
  sendOp(1, OP_CHECK, 0, nullptr, 0);
}
void finish(void *, double) {
  if (callbacks.load() != 1)
    fail("the batch's done callback ran %d times", callbacks.load());
  pass("one done callback for a batch over two owner PEs, after both "
       "applied their notices");
}
void onCtl(Ctl *m) {
  if (m->op == OP_SETUP) { // PE 1
    CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &rB);
    cB = CmiCounterCreate(1, CmiCounterActionNone(), 0);
    Ctl *a = newCtl(OP_ACK);
    a->tag = OP_SETUP;
    a->t = CmiTargetMake(rB, CMI_PIECE_ALL, nullptr);
    a->t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, cB);
    send(0, a);
  } else if (m->op == OP_GO) { // the origin
    CmiTarget ts[4] = {m->t, m->t2, m->t3, m->t};
    CmiAttachTargets(ts, 4, atts);
    unsigned char *b = buf(8);
    memset(b, 2, 8);
    ok(CmiPut(atts[0], 0, b, 8, nullptr, nullptr, nullptr), "CmiPut"); // cA
    ok(CmiPut(atts[1], 0, b, 8, nullptr, nullptr, nullptr), "CmiPut");
    ok(CmiSignal(atts[2]), "CmiSignal"); // cB
    ack0(OP_GO);
  } else if (m->op == OP_STEP && m->round == 0) {
    // on PE 1: its registrations were handed on by PE 0 before this message
    // was sent; one more pass serves them first (default scheduler)
    sendOp(CmiMyPe(), OP_STEP, 0, nullptr, 0, 1);
  } else if (m->op == OP_STEP && m->round == 1) {
    if (CmiMyPe() == 0) {
      CmiRegionDestroy(rA, 0, ownerDone, (void *)0);
      CmiCounterDestroy(cA, 0, ownerDone, (void *)1);
      sendOp(1, OP_STEP, 0, nullptr, 0, 0);
    } else {
      CmiRegionDestroy(rB, 0, ownerDone, (void *)0);
      CmiCounterDestroy(cB, 0, ownerDone, (void *)1);
    }
    sendOp(CmiMyPe(), OP_STEP, 0, nullptr, 0, 2);
  } else if (m->op == OP_STEP && m->round == 2) {
    // a destroy that completed at once would have queued its done first
    if (destroyed[CmiMyPe()][0] || destroyed[CmiMyPe()][1])
      fail("a destroy on PE %d completed while the origin was attached",
           CmiMyPe());
    ack0(OP_END);
  } else if (m->op == OP_DETACH_DONE) { // the origin
    CmiDetachTargets(atts, 4, detached, nullptr);
    for (CmiAttachment a : atts)
      if (a != nullptr) fail("CmiDetachTargets left a handle");
  } else if (m->op == OP_CHECK) { // each owner
    if (!destroyed[CmiMyPe()][0] || !destroyed[CmiMyPe()][1])
      fail("the origin's done callback ran before PE %d applied its notices "
           "(region destroyed %d, counter destroyed %d)", CmiMyPe(),
           (int)destroyed[CmiMyPe()][0], (int)destroyed[CmiMyPe()][1]);
    ack0(OP_CHECK);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_SETUP) {
    Ctl *g = newCtl(OP_GO);
    g->t = tA;
    g->t2 = m->t;
    g->t3 = m->t2;
    send(origin(), g);
  } else if (m->tag == OP_GO) {
    // the registrations were queued before this acknowledgement: one more
    // pass of PE 0 serves them, and hands PE 1's on
    sendOp(0, OP_STEP, 0, nullptr, 0, 1);
  } else if (m->tag == OP_END && ++ends == 2) {
    sendOp(origin(), OP_DETACH_DONE, 0, nullptr, 0);
  } else if (m->tag == OP_CHECK && ++checks == 2) {
    CcdCallFnAfter(finish, nullptr, 50.0); // and no second callback
  }
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  if (npes() < 3) fail("needs three PEs or more");
  if (g_randomized) fail("relies on the default scheduler's queue order");
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &rA);
  cA = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  tA = CmiTargetMake(rA, CMI_PIECE_ALL, cA);
  sendOp(1, OP_SETUP, 0, nullptr, 0);
}
} // namespace doneBatch

// ------------------------------------------------------ detach_done_ended
namespace doneEnded {
CmiRegion r1, r2;
int origin;
// on the origin
void ended(void *step) { ack0(OP_DETACH_DONE, (int)(intptr_t)step); }
void destroyed1(void *) {
  // the origin's notice has been applied, so the detach request ran there
  sendOp(origin, OP_DETACH_DONE, 0, nullptr, 0, 1);
}
void onCtl(Ctl *m) {
  if (m->op == OP_STEP) { // PE 0, one pass after the attach ack
    CmiRegionDestroy(r1, CMI_DESTROY_DETACH_ALL, destroyed1, nullptr);
  } else if (m->op == OP_DETACH_DONE) {
    CmiDetachTarget(att(0), ended, (void *)1);
    att(0) = nullptr;
  } else if (m->op == OP_GO) {
    // r2 is destroyed already; the detach request cannot have run yet, so
    // the notice is built here, and the owner drops it
    CmiAttachment a = CmiAttachTarget(&m->t);
    CmiDetachTarget(a, ended, (void *)2);
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_ATTACH) {
    sendOp(0, OP_STEP, 0, nullptr, 0);
  } else if (m->tag == OP_DETACH_DONE && m->round == 1) {
    CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r2);
    CmiTarget t2 = CmiTargetMake(r2, CMI_PIECE_ALL, nullptr);
    CmiRegionDestroy(r2, 0, nullptr, nullptr); // no one attached: at once
    sendOp(origin, OP_GO, 0, &t2, 0);
  } else if (m->tag == OP_DETACH_DONE && m->round == 2) {
    pass("done callbacks on attachments the owner ended, and on a notice "
         "the owner dropped");
  }
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  origin = npes() - 1;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r1);
  CmiTarget t1 = CmiTargetMake(r1, CMI_PIECE_ALL, nullptr);
  sendOp(origin, OP_ATTACH, 0, &t1, 1);
}
} // namespace doneEnded

// ----------------------------------------------------- detach_done_shared
namespace doneShared {
CmiRegion r;
std::atomic<int> callbacks{0};
std::atomic<bool> lastDetached{false};
int acks, next;
void sharedDone(void *) { // on PE 1
  if (!lastDetached.load())
    fail("the done callback ran before the last PE of the process detached");
  callbacks++;
  ack0(OP_CHECK);
}
void destroyed(void *) {
  pass("a done callback waited for the last PE of the process to detach, "
       "and ran once");
}
void finish(void *, double) {
  if (callbacks.load() != 1)
    fail("the done callback ran %d times", callbacks.load());
  CmiRegionDestroy(r, 0, destroyed, nullptr); // every PE has detached
}
void step(void *, double) {
  if (callbacks.load() != 0)
    fail("the done callback ran while PE %d was still attached", next);
  if (next < npes() - 1) {
    sendOp(next++, OP_DETACH, 0, nullptr, 1);
  } else {
    sendOp(next, OP_END, 0, nullptr, 0);
  }
}
void onCtl(Ctl *m) {
  if (m->op == OP_DETACH_DONE) {
    CmiDetachTarget(att(0), sharedDone, nullptr);
    att(0) = nullptr;
    ack0(OP_DETACH_DONE);
  } else if (m->op == OP_END) { // the last PE
    lastDetached = true;
    CmiDetachTarget(att(0), nullptr, nullptr);
    att(0) = nullptr;
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_ATTACH && ++acks == npes() - 1) {
    sendOp(1, OP_DETACH_DONE, 0, nullptr, 0);
  } else if (m->tag == OP_DETACH_DONE || m->tag == OP_DETACH) {
    CcdCallFnAfter(step, nullptr, 20.0);
  } else if (m->tag == OP_CHECK) {
    CcdCallFnAfter(finish, nullptr, 50.0);
  }
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  if (npes() < 3) fail("needs three PEs or more");
  next = 2;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  for (int pe = 1; pe < npes(); pe++) sendOp(pe, OP_ATTACH, 0, &t, 1);
}
} // namespace doneShared

// ----------------------------------------------------------- contribute
// Contributions the owner makes itself (CmiCounterContribute), with the QD
// hook's counts. A (N = 3, named in a counter-only target): round 1 one
// contribution of the owner's and two signals from other PEs; round 2 one
// contribution of weight 3; round 3 a partly filled round (one of three),
// then one of the owner's and a signal. B (no action): contributions count
// nothing for QD. E (an action, never named in a target, so taken for a
// local counter): early contributions, unchecked in every build, and one of
// weight 5 into a round of 2, which carries 3 into the next rounds.
namespace contrib {
std::atomic<long> created{0}, processed{0};
void hook(int c, int p) {
  created += c;
  processed += p;
}
CmiCounter A, B, E;
CmiTarget tA;
int aRound, eRound, acks, dones;
long pending() { return created.load() - processed.load(); }
void balanced(const char *when) {
  if (pending() != 0)
    fail("%s: created %ld, processed %ld", when, created.load(),
         processed.load());
}
void value(CmiCounter c, int32_t want, const char *when) {
  if (CmiCounterValue(c) != want)
    fail("%s: the value is %d, expected %d", when, (int)CmiCounterValue(c),
         (int)want);
}
void allDone(void *) {
  if (++dones < 3) return;
  balanced("after the destroys");
  pass("owner-side contributions of weight 1 to 5, early ones, and QD");
}
void teardown() {
  acks = 0;
  for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_DETACH, 0, nullptr, 1);
}
void onE(void *, CmiCounter) {
  eRound++;
  // contributions made and not yet consumed by a started round: weight 5
  // into a round of 2 leaves 3 for rounds 4 and 5
  static const long kPending[] = {0, 0, 0, 3, 1, 0};
  if (eRound <= 5 && pending() != kPending[eRound])
    fail("E's round %d: created %ld, processed %ld; expected %ld apart",
         eRound, created.load(), processed.load(), kPending[eRound]);
  switch (eRound) {
  case 1:
    // two early contributions, before the re-arm: counted toward round 2
    CmiCounterContribute(E, 1);
    CmiCounterContribute(E, 1);
    value(E, -2, "two early contributions");
    if (pending() != 2) fail("two early contributions: pending %ld", pending());
    CmiCounterRearm(E, 2); // round 2 is complete at once
    value(E, 0, "the re-arm after two early contributions");
    break;
  case 2:
    CmiCounterRearm(E, 2);
    CmiCounterContribute(E, 5); // round 3, and 3 toward rounds 4 and 5
    value(E, -3, "a contribution of weight 5 into a round of 2");
    break;
  case 3:
    CmiCounterRearm(E, 2); // round 4 complete at once
    value(E, -1, "round 4's re-arm");
    break;
  case 4:
    CmiCounterRearm(E, 2);
    value(E, 1, "round 5's re-arm");
    CmiCounterContribute(E, 1);
    break;
  case 5:
    teardown();
    break;
  default:
    fail("E ran round %d", eRound);
  }
}
void startBE() {
  // B: no action; owner-side contributions count nothing for QD
  B = CmiCounterCreate(2, CmiCounterActionNone(), 0);
  long c0 = created.load(), p0 = processed.load();
  CmiCounterContribute(B, 1);
  value(B, 1, "B after one contribution");
  CmiCounterContribute(B, 1);
  value(B, 0, "B after two");
  if (created.load() != c0 || processed.load() != p0)
    fail("contributions into a counter with no action changed QD's counts");
  CmiCounterRearm(B, 2);
  E = CmiCounterCreate(2, CmiCounterActionFn(onE, nullptr), 0);
  CmiCounterContribute(E, 2);
}
void onA(void *, CmiCounter) {
  aRound++;
  balanced("in A's action"); // its round's N was processed as it started
  if (aRound == 1) {
    CmiCounterRearm(A, 3);
    CmiCounterContribute(A, 3); // a whole round at once
    value(A, 0, "a contribution of weight 3");
  } else if (aRound == 2) {
    CmiCounterRearm(A, 3);
    CmiCounterContribute(A, 1);
    if (pending() != 1)
      fail("a partly filled round, one of three: pending %ld", pending());
    sendOp(npes() - 1, OP_SIGNAL, 0, &tA, 0);
    CmiCounterContribute(A, 1);
  } else if (aRound == 3) {
    startBE();
  } else {
    fail("A ran round %d", aRound);
  }
}
void onAck(Ctl *m) {
  if (m->tag != OP_DETACH || ++acks < npes()) return;
  CmiCounterDestroy(A, 0, allDone, nullptr);
  CmiCounterDestroy(B, 0, allDone, nullptr);
  CmiCounterDestroy(E, 0, allDone, nullptr);
}
void start() {
  g_onAck = onAck;
  CmiRegionSetQdHook(hook);
  A = CmiCounterCreate(3, CmiCounterActionFn(onA, nullptr), 0);
  tA = CmiTargetMake(nullptr, CMI_PIECE_ALL, A);
  CmiCounterContribute(A, 1);
  value(A, 2, "A after the owner's contribution");
  for (int i = 1; i <= 2; i++) sendOp(i % npes(), OP_SIGNAL, 0, &tA, 0);
}
} // namespace contrib

// --------------------------------------------------------------- landed
// CmiCounterLanded and CmiRegionLandedUncounted within one process. PE 0's
// region has a piece per PE for puts through the counter and one per PE
// for puts without a counter; its counter (N = 2 * PEs + 1) takes each
// round a put and a signal from every PE and a contribution of the
// owner's. In the action every contribution of the rounds so far has
// landed, and none of the next; a put without a counter within the process
// is never counted.
namespace landedm {
const int kRoundsL = 20, kBytes = 64;
CmiRegion R;
CmiCounter C;
std::vector<unsigned char> mem;
std::vector<CmiTarget> tPiece, tFree;
CmiTarget tS;
int round, acks, dones;
bool fired;
int N() { return 2 * npes() + 1; }
unsigned char *freePiece(int pe) {
  return mem.data() + (size_t)(npes() + pe) * kBytes;
}
void allDone(void *) {
  if (++dones < 2) return;
  pass("the landed counts follow every contribution, and puts without a "
       "counter within the process are not counted");
}
void sendRound() {
  round++;
  fired = false;
  acks = 0;
  int64_t before = (int64_t)(round - 1) * N();
  if (CmiCounterLanded(C) != before)
    fail("round %d: %lld landed before it started, expected %lld", round,
         (long long)CmiCounterLanded(C), (long long)before);
  CmiCounterContribute(C, 1);
  if (CmiCounterLanded(C) != before + 1)
    fail("round %d: %lld landed after the owner's contribution, expected "
         "%lld", round, (long long)CmiCounterLanded(C), (long long)before + 1);
  for (int pe = 0; pe < npes(); pe++) {
    Ctl *m = newCtl(OP_GO);
    m->round = round;
    m->t = tPiece[pe];
    m->t2 = tS;
    m->t3 = tFree[pe];
    send(pe, m);
  }
}
void maybeNext() {
  if (!fired || acks < npes()) return;
  for (int pe = 0; pe < npes(); pe++) {
    expect(mem.data() + (size_t)pe * kBytes, round, pe, 0, kBytes,
           "a put through the counter");
    expect(freePiece(pe), round, npes() + pe, 0, kBytes,
           "a put without a counter");
  }
  if (CmiRegionLandedUncounted(R) != 0)
    fail("%llu puts without a counter counted within the process",
         (unsigned long long)CmiRegionLandedUncounted(R));
  if (round < kRoundsL) {
    CmiCounterRearm(C, N());
    sendRound();
    return;
  }
  acks = 0;
  for (int pe = 0; pe < npes(); pe++)
    for (int slot = 0; slot < 3; slot++)
      sendOp(pe, OP_DETACH, slot, nullptr, 1);
}
void onRound(void *, CmiCounter) {
  int64_t want = (int64_t)round * N();
  if (CmiCounterLanded(C) != want)
    fail("round %d's action: %lld landed, expected %lld", round,
         (long long)CmiCounterLanded(C), (long long)want);
  fired = true;
  maybeNext();
}
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  unsigned char *b = buf(2 * kBytes);
  fill(b, m->round, CmiMyPe(), 0, kBytes);
  fill(b + kBytes, m->round, npes() + CmiMyPe(), 0, kBytes);
  if (att(2) == nullptr) { // att() may grow the vector: no references kept
    att(0) = CmiAttachTarget(&m->t);
    att(1) = CmiAttachTarget(&m->t2);
    att(2) = CmiAttachTarget(&m->t3);
  }
  ok(CmiPut(att(0), 0, b, kBytes, nullptr, nullptr, nullptr), "CmiPut");
  ok(CmiSignal(att(1)), "CmiSignal");
  ok(CmiPut(att(2), 0, b + kBytes, kBytes, nullptr, nullptr, nullptr),
     "CmiPut");
  ack0(OP_GO, m->round);
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO) {
    if (m->round != round) fail("an acknowledgement of round %d", m->round);
    acks++;
    maybeNext();
  } else if (m->tag == OP_DETACH && ++acks == 3 * npes()) {
    CmiRegionDestroy(R, 0, allDone, nullptr);
    CmiCounterDestroy(C, 0, allDone, nullptr);
  }
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  mem.assign((size_t)2 * npes() * kBytes, 0);
  R = CmiRegionCreate(mem.data(), mem.size(), CMI_MEM_HOST, 0, 0);
  C = CmiCounterCreate(N(), CmiCounterActionFn(onRound, nullptr), 0);
  for (int pe = 0; pe < npes(); pe++) {
    int p = CmiRegionAddPiece(R, (size_t)pe * kBytes, kBytes, nullptr, 0);
    tPiece.push_back(CmiTargetMake(R, p, C));
  }
  for (int pe = 0; pe < npes(); pe++) {
    int p = CmiRegionAddPiece(R, (size_t)(npes() + pe) * kBytes, kBytes,
                              nullptr, 0);
    tFree.push_back(CmiTargetMake(R, p, nullptr));
  }
  tS = CmiTargetMake(nullptr, CMI_PIECE_ALL, C);
  sendRound();
}
} // namespace landedm

// ---------------------------------------------------- late_registration
// A registration and a notice that reach the owner after their object's
// destroy completed are dropped (design 10.1), under
// +region_test_registration_delay d (error-checking builds). The origin, the
// last PE, attaches to a region with a counter (one registration for the
// region) and to the counter alone (one for the counter), puts and
// signals; the round's action destroys both, which complete at once, since
// no registration has arrived. The owner then creates a region and a
// counter that take the same slot and index with the next generations.
//   Without +region_test_notice_first, the origin stays attached: its late
//   registrations must each be answered with a detach request, and must not
//   count for the new objects, whose destroys, called 3 d later, must
//   complete at once.
//   With it, the origin detaches with a done callback right after the
//   destroys: its notices arrive before its registrations, must be dropped
//   and answered, and the new objects' destroys, called from the callback's
//   message, must complete before the registrations can arrive.
namespace lateReg {
// late_move: the round's action destroys the region and migrates the
// counter
// (CmiCounterMove) instead of destroying it
bool moveMode = false;
alignas(64) unsigned char mem[64], mem2[64];
CmiRegion r, r2;
CmiCounter c, c2;
CmiTarget tr, tc;
double t0;
int dones, dones2;
bool finished;
double delayS() { return g_regDelayMs * 1e-3; }
void origin(int op) { sendOp(npes() - 1, op, 0, nullptr, 0); }
void start();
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
  if (g_noticeFirst) {
    // before the registrations (held d) could have arrived
    if (CmiWallTimer() - t0 >= delayS())
      fail("the new objects' destroys completed %.1f ms after the attach, "
           "not before the registrations (held %d ms)",
           (CmiWallTimer() - t0) * 1e3, g_regDelayMs);
    // the registrations arrive, and are dropped, before the case ends
    CcdCallFnAfter(finish, nullptr, 2.0 * g_regDelayMs);
  } else {
    origin(OP_END);
  }
}
void destroyNew(void *, double) {
  CmiRegionDestroy(r2, 0, newDone, nullptr);
  CmiCounterDestroy(c2, 0, newDone, nullptr);
  CcdCallFnAfter(lateFail, nullptr, g_noticeFirst ? 0.5 * g_regDelayMs : 1000.0);
}
void oldDone(void *) {
  if (++dones < 2) return;
  if (CmiWallTimer() - t0 >= delayS())
    fail("the destroys completed %.1f ms after the attach, so the "
         "registrations (held %d ms) were not late",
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
  if (g_noticeFirst) origin(OP_DETACH_DONE);
  else CcdCallFnAfter(destroyNew, nullptr, 3.0 * g_regDelayMs);
}
void onRound(void *, CmiCounter) {
  // every contribution of the round has landed: rule (1) of
  // CmiRegionDestroy, whatever the registrations
  CmiRegionDestroy(r, 0, oldDone, nullptr);
  if (!moveMode) {
    CmiCounterDestroy(c, 0, oldDone, nullptr);
    return;
  }
  CmiCounterState st;
  CmiCounterMove(c, &st); // ended at once; the state is not used here
  oldDone(nullptr);
}
void originDetached(void *) { ack0(OP_DETACH_DONE); }
void onCtl(Ctl *m) {
  if (m->op == OP_GO) {
    att(0) = CmiAttachTarget(&m->t);
    att(1) = CmiAttachTarget(&m->t2);
    unsigned char *b = buf(8);
    memset(b, 7, 8);
    ok(CmiPut(att(0), 0, b, 8, nullptr, nullptr, nullptr), "CmiPut");
    ok(CmiSignal(att(1)), "CmiSignal");
  } else if (m->op == OP_DETACH_DONE || m->op == OP_END) {
    CmiAttachment v[2] = {att(0), att(1)};
    CmiDetachTargets(v, 2, originDetached, nullptr);
    att(0) = att(1) = nullptr;
  }
}
void onAck(Ctl *m) {
  if (m->tag != OP_DETACH_DONE) return;
  if (g_noticeFirst) destroyNew(nullptr, 0);
  else finish(nullptr, 0);
}
void startMove() {
  moveMode = true;
  start();
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  if (g_regDelayMs <= 0) fail("needs +region_test_registration_delay");
  r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  c = CmiCounterCreate(2, CmiCounterActionFn(onRound, nullptr), 0);
  tr = CmiTargetMake(r, CMI_PIECE_ALL, c);
  tc = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  t0 = CmiWallTimer();
  Ctl *m = newCtl(OP_GO);
  m->t = tr;
  m->t2 = tc;
  send(npes() - 1, m);
}
} // namespace lateReg

// ----------------------------------------------------------------- move
// CmiCounterMove and CmiCounterCreateFrom, with the QD hook. PE 0's counter
// C (a handler action, N = 4) is paired with a region of a piece per
// origin. Round 1 takes four puts. In round 2 two have landed when the
// owner destroys the region and migrates the counter; the state, and the two
// pieces, go to the last PE (PE 0 itself with one PE). There the counter
// continues with a new region holding the two pieces and new targets for
// the two origins that have not put: the round fires there as round 2,
// with every byte in place; CmiCounterLanded counts only the two puts made
// after the migration, and QD balances once the action has started, the
// round's N processed on the new PE although two of its contributions
// were created before the migration. The old region's destroy completes once
// its origins detach, the migrated counter's count no longer part of it.
// Then a counter E never named in a target (a function action, N = 2)
// migrates from inside its action, after an early contribution: the new
// counter starts at -1, and its re-arm and one contribution complete
// round 2.
namespace movem {
std::atomic<long> created{0}, processed{0};
void hook(int c, int p) {
  created += c;
  processed += p;
}
long pending() { return created.load() - processed.load(); }
const int kN = 4, kBytes = 32;
alignas(64) unsigned char mem[kN * kBytes];
unsigned char *mem2 = nullptr; // on the new PE
CmiRegion R, R2;
CmiCounter C, C2, E, E2;
CmiTarget tOld[kN];
int acks, newDones, eRuns, e2Runs;
bool oldRegionDone, newSideDone;
int newPe() { return npes() - 1; }
int originPe(int o) { return o % npes(); }
void expectPending(long want, const char *when) {
  if (pending() != want)
    fail("%s: created %ld, processed %ld; expected %ld apart", when,
         created.load(), processed.load(), want);
}
void sendPut(int o, const CmiTarget &t, int slot, int round) {
  Ctl *m = newCtl(OP_GO);
  m->t = t;
  m->slot = slot;
  m->offset = o;
  m->round = round;
  send(originPe(o), m);
}
void maybePass() {
  if (!oldRegionDone || !newSideDone) return;
  expectPending(0, "after the destroys");
  pass("a counter migrated with a partly filled round, and one with an early "
       "contribution; round numbers, landed counts and QD continue");
}
void oldRegionDestroyed(void *) {
  oldRegionDone = true;
  maybePass();
}
// on the new PE
void newDestroyed(void *) {
  if (++newDones == 3) ack0(OP_END);
}
void onE2(void *, CmiCounter) {
  if (++e2Runs != 1) fail("E ran %d times after the migration", e2Runs);
  if (CmiCounterLanded(E2) != 1)
    fail("E's landed count is %lld after the migration, expected 1 (the early "
         "contribution landed before it)", (long long)CmiCounterLanded(E2));
  expectPending(0, "in E's round 2, after the migration");
  ack0(OP_CHECK);
}
void onCtl(Ctl *m) {
  if (m->op == OP_GO) { // an origin: one put through its piece
    if (att(m->slot) == nullptr) att(m->slot) = CmiAttachTarget(&m->t);
    unsigned char *b = buf(kBytes);
    fill(b, m->round, m->offset, 0, kBytes);
    ok(CmiPut(att(m->slot), 0, b, kBytes, nullptr, nullptr, nullptr),
       "CmiPut");
    ack0(OP_GO, m->round, nullptr, m->slot);
  } else if (m->op == OP_SETUP) { // the new PE: C continues here
    C2 = CmiCounterCreateFrom(&m->cs, CmiCounterActionHandler(CpvAccess(movedIdx)), 0);
    if (CmiCounterValue(C2) != 2 || CmiCounterLanded(C2) != 0 ||
        CmiCounterActionPending(C2) != 0)
      fail("after the migration: value %d, landed %lld, action pending %d; "
           "expected 2, 0, 0", CmiCounterValue(C2),
           (long long)CmiCounterLanded(C2), CmiCounterActionPending(C2));
    mem2 = (unsigned char *)calloc(kN, kBytes);
    memcpy(mem2, m->data, 2 * kBytes); // the pieces that landed before
    R2 = CmiRegionCreate(mem2, (size_t)kN * kBytes, CMI_MEM_HOST, 0, 0);
    for (int o = 0; o < kN; o++)
      CmiRegionAddPiece(R2, (size_t)o * kBytes, kBytes, nullptr, 0);
    for (int o = 2; o < kN; o++)
      sendPut(o, CmiTargetMake(R2, o, C2), kN + o, 2);
  } else if (m->op == OP_STEP) { // the new PE: E continues here
    E2 = CmiCounterCreateFrom(&m->cs, CmiCounterActionFn(onE2, nullptr), 0);
    if (CmiCounterValue(E2) != -1 || CmiCounterLanded(E2) != 0)
      fail("E after the migration: value %d, landed %lld; expected -1, 0",
           CmiCounterValue(E2), (long long)CmiCounterLanded(E2));
    CmiCounterRearm(E2, 2); // the early contribution counts toward round 2
    if (CmiCounterValue(E2) != 1)
      fail("E's re-arm after the migration left %d", CmiCounterValue(E2));
    CmiCounterContribute(E2, 1);
  } else if (m->op == OP_END) { // the new PE: tear down
    CmiRegionDestroy(R2, 0, newDestroyed, nullptr);
    CmiCounterDestroy(C2, 0, newDestroyed, nullptr);
    CmiCounterDestroy(E2, 0, newDestroyed, nullptr);
  }
}
void onE(void *, CmiCounter) {
  if (++eRuns != 1) fail("E ran %d times before the migration", eRuns);
  CmiCounterContribute(E, 1); // early: toward round 2
  expectPending(1, "E's early contribution");
  if (CmiCounterActionPending(E) != 0)
    fail("E's action is running, but CmiCounterActionPending is 1");
  Ctl *m = newCtl(OP_STEP);
  CmiCounterMove(E, &m->cs); // from inside the action
  if (m->cs.word != -1 || m->cs.curN != 2 || m->cs.roundsArmed != 1 ||
      m->cs.roundsStarted != 1)
    fail("E's state: word %d, N %d, rounds armed %u, started %u",
         (int)m->cs.word, (int)m->cs.curN, m->cs.roundsArmed,
         m->cs.roundsStarted);
  expectPending(1, "E's migration");
  send(newPe(), m);
}
// which counter's action comes next: C's round 1 on PE 0, then the migrated
// counter's on the new PE (a counter record can take the address of one
// ended before it, so the pointers do not tell)
std::atomic<int> stage{1};
void moved(CmiCounterFiredMsg *f) {
  if (stage.load() == 1 && f->counter == C) { // round 1, on PE 0
    if (f->round != 1) fail("C's first action has round %u", f->round);
    for (int o = 0; o < kN; o++)
      expect(mem + o * kBytes, 1, o, 0, kBytes, "round 1");
    CmiCounterRearm(C, kN);
    acks = 0;
    stage = 2;
    for (int o = 0; o < 2; o++) sendPut(o, tOld[o], o, 2);
  } else if (stage.load() == 2 && f->counter == C2) { // round 2, new PE
    if (f->round != 2) fail("the migrated counter's action has round %u", f->round);
    if (CmiCounterLanded(C2) != 2)
      fail("the migrated counter's landed count is %lld, expected 2",
           (long long)CmiCounterLanded(C2));
    for (int o = 0; o < kN; o++)
      expect(mem2 + o * kBytes, 2, o, 0, kBytes, "round 2, after the migration");
    expectPending(0, "the migrated counter's action");
    stage = 3;
    ack0(OP_STEP); // E next
  } else {
    fail("an action of an unknown counter");
  }
}
void onAck(Ctl *m) {
  if (m->tag == OP_GO && m->round == 2 && m->slot < 2 && ++acks == 2) {
    // two of round 2's four puts have landed (within the process, when
    // CmiPut returns)
    if (CmiCounterLanded(C) != kN + 2 || CmiCounterValue(C) != 2)
      fail("before the migration: landed %lld, value %d; expected %d, 2",
           (long long)CmiCounterLanded(C), CmiCounterValue(C), kN + 2);
    if (CmiCounterActionPending(C) != 0)
      fail("CmiCounterActionPending is 1 in a partly filled round");
    expectPending(2, "a partly filled round, before the migration");
    CmiRegionDestroy(R, 0, oldRegionDestroyed, nullptr);
    Ctl *s = newCtl(OP_SETUP);
    CmiCounterMove(C, &s->cs);
    if (s->cs.word != 2 || s->cs.curN != kN || s->cs.roundsArmed != 2 ||
        s->cs.roundsStarted != 1)
      fail("C's state: word %d, N %d, rounds armed %u, started %u",
           (int)s->cs.word, (int)s->cs.curN, s->cs.roundsArmed,
           s->cs.roundsStarted);
    expectPending(2, "the migration"); // not reported processed
    memcpy(s->data, mem, 2 * kBytes);
    send(newPe(), s);
    // the old region's destroy completes once its origins detach
    for (int o = 0; o < kN; o++) sendOp(originPe(o), OP_DETACH, o, nullptr, 1);
  } else if (m->tag == OP_STEP) {
    E = CmiCounterCreate(2, CmiCounterActionFn(onE, nullptr), 0);
    CmiCounterContribute(E, 2);
  } else if (m->tag == OP_CHECK) {
    // every origin detaches; the new PE then destroys what it owns
    acks = 0;
    for (int o = 2; o < kN; o++)
      sendOp(originPe(o), OP_DETACH, kN + o, nullptr, 1);
  } else if (m->tag == OP_DETACH && m->slot >= kN && ++acks == 2) {
    sendOp(newPe(), OP_END, 0, nullptr, 0);
  } else if (m->tag == OP_END) {
    newSideDone = true;
    maybePass();
  }
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  CmiRegionSetQdHook(hook);
  R = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  C = CmiCounterCreate(kN, CmiCounterActionHandler(CpvAccess(movedIdx)), 0);
  for (int o = 0; o < kN; o++) {
    CmiRegionAddPiece(R, (size_t)o * kBytes, kBytes, nullptr, 0);
    tOld[o] = CmiTargetMake(R, o, C);
  }
  for (int o = 0; o < kN; o++) sendPut(o, tOld[o], o, 1);
}
} // namespace movem

static void movedHandler(void *vm) {
  auto *f = (CmiCounterFiredMsg *)vm;
  movem::moved(f);
  CmiFree(f);
}

// ------------------------------------------------------------- inflight
// CmiAttachmentInFlight within one process: every PE puts, gets and signals
// through attachments to PE 0's region and counter; each transfer is
// complete when its call returns, so the count is 0 after every call.
namespace inflightm {
const int kBytes = 4096, kTimes = 50;
CmiRegion R;
CmiCounter C;
std::vector<unsigned char> mem;
int acks, dones;
void check(CmiAttachment a, const char *after) {
  int n = CmiAttachmentInFlight(a);
  if (n != 0) fail("%d transfers in flight after %s within the process", n, after);
}
void allDone(void *) {
  if (++dones == 2) pass("no transfer within the process is ever in flight");
}
void onCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiAttachment a = CmiAttachTarget(&m->t), s = CmiAttachTarget(&m->t2);
  check(a, "the attach");
  unsigned char *b = buf(2 * kBytes);
  for (int i = 0; i < kTimes; i++) {
    fill(b, i, CmiMyPe(), 0, kBytes);
    ok(CmiPut(a, 0, b, kBytes, nullptr, nullptr, nullptr), "CmiPut");
    check(a, "a put");
    ok(CmiGet(b + kBytes, kBytes, nullptr, a, 0, nullptr, nullptr), "CmiGet");
    check(a, "a get");
    ok(CmiSignal(s), "CmiSignal");
    check(s, "a signal");
  }
  CmiDetachTarget(a, nullptr, nullptr);
  CmiDetachTarget(s, nullptr, nullptr);
  ack0(OP_GO);
}
void onAck(Ctl *m) {
  if (m->tag != OP_GO || ++acks < npes()) return;
  CmiRegionDestroy(R, 0, allDone, nullptr);
  CmiCounterDestroy(C, 0, allDone, nullptr);
}
void start() {
  g_onCtl = onCtl;
  g_onAck = onAck;
  mem.assign((size_t)npes() * kBytes, 0);
  R = CmiRegionCreate(mem.data(), mem.size(), CMI_MEM_HOST, 0, 0);
  C = CmiCounterCreate(1 << 30, CmiCounterActionNone(), 0);
  for (int pe = 0; pe < npes(); pe++) {
    int p = CmiRegionAddPiece(R, (size_t)pe * kBytes, kBytes, nullptr, 0);
    Ctl *m = newCtl(OP_GO);
    m->t = CmiTargetMake(R, p, nullptr);
    m->t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, C);
    send(pe, m);
  }
}
} // namespace inflightm

static void autoFiredHandler(void *vm) {
  if (strncmp(g_mode, "race", 4) == 0) race::firedHandler(vm);
  else autoHandler::fired(vm);
}

// --------------------------------------------------------------- aborts
namespace aborts {
CmiCounter c;
CmiAttachment a;
void never(void *, CmiCounter) {}
void rearmEarly() {
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget t = CmiTargetMake(nullptr, 0, c);
  a = CmiAttachTarget(&t);
  ok(CmiSignal(a), "CmiSignal"); // the round fires; its action is queued
  CmiCounterRearm(c, 1);    // too early
  fail("the early re-arm was not refused");
}
void roundSkip() {
  c = CmiCounterCreate(2, CmiCounterActionFn(never, nullptr),
                       CMI_COUNTER_CHECK_ROUNDS);
  CmiTarget t = CmiTargetMake(nullptr, 0, c);
  a = CmiAttachTarget(&t);
  ok(CmiSignal(a), "CmiSignal");
  ok(CmiSignal(a), "CmiSignal"); // this attachment's second in round 1
  fail("the second contribution in one round was not refused");
}
// The owner has not yet handled the registration, so the destroy completes
// at once and the attachment is not yet detached: the generation check that
// every build has refuses the signal.
void stale() {
  c = CmiCounterCreate(5, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget t = CmiTargetMake(nullptr, 0, c);
  a = CmiAttachTarget(&t);
  CmiCounterDestroy(c, 0, nullptr, nullptr);
  int rc = CmiSignal(a);
  fail("a signal through a destroyed counter's target returned %d", rc);
}
// The same for a region, through a target with no counter: the slot's
// generation refuses the put before it writes into freed memory.
void staleRegion() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  a = CmiAttachTarget(&t);
  CmiRegionDestroy(r, 0, nullptr, nullptr);
  unsigned char b[8] = {0};
  int rc = CmiPut(a, 0, b, sizeof(b), nullptr, nullptr, nullptr);
  fail("a put through a destroyed region's target returned %d", rc);
}
// A detached handle is not reused by the next attach, so a put through it
// is refused, not counted as the new attachment's.
void detachedHandle() {
  unsigned char mem[64];
  CmiRegion r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  CmiAttachment old = CmiAttachTarget(&t);
  CmiDetachTarget(old, nullptr, nullptr);
  CmiAttachment fresh = CmiAttachTarget(&t);
  (void)fresh;
  unsigned char b[8] = {0};
  int rc = CmiPut(old, 0, b, sizeof(b), nullptr, nullptr, nullptr);
  fail("a put through a detached attachment returned %d", rc);
}
void doubleDetach() {
  unsigned char mem[64];
  CmiRegion r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  CmiAttachment pair[2];
  pair[0] = CmiAttachTarget(&t);
  pair[1] = pair[0];
  CmiDetachTargets(pair, 2, nullptr, nullptr);
  fail("the same attachment twice in one CmiDetachTargets was not refused");
}
void badFlags() {
  c = CmiCounterCreate(1, CmiCounterActionNone(), 0x100);
  fail("a counter with an unknown flag was not refused");
}
void allocNull() {
  void *p = CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, nullptr);
  fail("CmiRegionAlloc with out NULL returned %p", p);
}
// With CMI_DESTROY_DETACH_ALL the owner's detach request reaches this
// process before the done callback (the urgent queue first), and every
// build refuses the attachment itself.
void detachedDone(void *) {
  int rc = CmiSignal(a);
  fail("a signal through an attachment its owner ended returned %d", rc);
}
void detached() {
  c = CmiCounterCreate(5, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget t = CmiTargetMake(nullptr, 0, c);
  a = CmiAttachTarget(&t);
  CmiCounterDestroy(c, CMI_DESTROY_DETACH_ALL, detachedDone, nullptr);
}
// An attach to a destroyed region: the owner answers the registration with
// a detach request, after which every build refuses the put.
CmiTarget lateTarget;
void lateOnCtl(Ctl *m) {
  if (m->op != OP_STEP) return;
  unsigned char b[8] = {0};
  int rc = CmiPut(a, 0, b, sizeof(b), nullptr, nullptr, nullptr);
  fail("a put through an attachment to a destroyed region returned %d", rc);
}
void lateAttach() {
  g_onCtl = lateOnCtl;
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  lateTarget = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  CmiRegionDestroy(r, 0, nullptr, nullptr);
  a = CmiAttachTarget(&lateTarget);
  // the registration and the detach request are urgent: served first
  sendOp(0, OP_STEP, 0, nullptr, 0);
}
// PE 1 attaches to a region of PE 0, acknowledges, and then puts without
// pause. PE 0 destroys the region with CMI_DESTROY_DETACH_ALL; PE 1's puts
// after the detach request has run must abort.
// - PE 0 destroys one scheduler pass after the acknowledgement, on an
//   OP_STEP it sends itself. The registration (urgent) is queued before the
//   acknowledgement (ordinary), and the scheduler polls the urgent queue
//   before it takes the OP_STEP, so the destroy finds the registration
//   applied (default scheduler; not under +randomized_msgq). Without that
//   pass it could take the acknowledgement first, complete at once and
//   free the region under PE 1's puts.
// - Within the owner's process the refusal is a check before the copy
//   (conv-region.h). A put that passed the state check just before the
//   detach request set the state can reach the generation check after the
//   destroy completed and abort there ("this target is stale"), so either
//   message passes. The region is the test's own memory, so a put that
//   passed both checks before the destroy completed writes nothing freed.
alignas(64) unsigned char daMem[64];
CmiRegion daRegion;
void daFailLater(void *, double) {
  fail("the origin kept putting after the owner ended its attachment");
}
void daDone(void *) { CcdCallFnAfter(daFailLater, nullptr, 2000.0); }
void daOnCtl(Ctl *m) {
  if (m->op == OP_STEP) { // PE 0, one pass after the acknowledgement
    CmiRegionDestroy(daRegion, CMI_DESTROY_DETACH_ALL, daDone, nullptr);
    return;
  }
  if (m->op != OP_GO) return;
  CmiAttachment pa = CmiAttachTarget(&m->t);
  unsigned char b[64] = {0};
  ack0(OP_GO);
  for (;;) {
    int rc = CmiPut(pa, 0, b, sizeof(b), nullptr, nullptr, nullptr);
    if (rc != CMI_REGION_OK) fail("CmiPut returned %d", rc);
  }
}
void daOnAck(Ctl *m) {
  if (m->tag == OP_GO) sendOp(0, OP_STEP, 0, nullptr, 0);
}
void detachAllPut() {
  g_onCtl = daOnCtl;
  g_onAck = daOnAck;
  if (npes() < 2) fail("needs two PEs or more");
  daRegion = CmiRegionCreate(daMem, sizeof(daMem), CMI_MEM_HOST, 0, 0);
  CmiTarget t = CmiTargetMake(daRegion, CMI_PIECE_ALL, nullptr);
  sendOp(1, OP_GO, 0, &t, 0);
}
void wrongOnCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiCounterRearm(c, 1);
  fail("a re-arm on PE %d was not refused", CmiMyPe());
}
void wrongPe() {
  g_onCtl = wrongOnCtl;
  if (npes() < 2) fail("needs two PEs or more");
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  sendOp(1, OP_GO, 0, nullptr, 0);
}
void tableLimit() {
  for (int i = 0; i < 4; i++)
    CmiCounterCreate(1, CmiCounterActionNone(), 0);
  fail("a fourth counter under +counter_table 3 was not refused");
}
// The owner calls of CmiCounterContribute and the landed counts on PE 1:
// m->round chooses the call.
CmiRegion wrongRegion;
void wrongNewOnCtl(Ctl *m) {
  if (m->op != OP_GO) return;
  CmiCounterState st;
  if (m->round == 0) CmiCounterContribute(c, 1);
  else if (m->round == 1) (void)CmiCounterLanded(c);
  else if (m->round == 2) (void)CmiRegionLandedUncounted(wrongRegion);
  else if (m->round == 3) (void)CmiCounterActionPending(c);
  else if (m->round == 5) (void)CmiCounterValue(c);
  else CmiCounterMove(c, &st);
  fail("an owner call on PE %d was not refused", CmiMyPe());
}
void wrongPeNew(int which) {
  g_onCtl = wrongNewOnCtl;
  if (npes() < 2) fail("needs two PEs or more");
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &wrongRegion);
  sendOp(1, OP_GO, 0, nullptr, 0, which);
}
void contributeWrongPe() { wrongPeNew(0); }
void landedWrongPe() { wrongPeNew(1); }
void landedUncountedWrongPe() { wrongPeNew(2); }
void actionPendingWrongPe() { wrongPeNew(3); }
void moveWrongPe() { wrongPeNew(4); }
void valueWrongPe() { wrongPeNew(5); }
// A round fired and its action not started yet: CmiCounterMove refuses.
void movePending() {
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiCounterContribute(c, 1);
  if (CmiCounterActionPending(c) != 1)
    fail("CmiCounterActionPending is 0 after the round fired");
  CmiCounterState st;
  CmiCounterMove(c, &st);
  fail("CmiCounterMove with the round's action pending was not refused");
}
// A region the counter was paired with is still live.
void movePaired() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  (void)t;
  CmiCounterState st;
  CmiCounterMove(c, &st);
  fail("CmiCounterMove with a live paired region was not refused");
}
// The counter's destroy waits for the region it was paired with.
void moveDestroying() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  (void)t;
  CmiCounterDestroy(c, 0, nullptr, nullptr);
  CmiCounterState st;
  CmiCounterMove(c, &st);
  fail("CmiCounterMove of a counter being destroyed was not refused");
}
void moveNull() {
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiCounterMove(c, nullptr);
  fail("CmiCounterMove with no place for the state was not refused");
}
// A counter of flags 0 with an action, migrated; each case gets one thing
// wrong in its CmiCounterCreateFrom.
CmiCounterState movedState() {
  CmiCounterState st;
  c = CmiCounterCreate(2, CmiCounterActionFn(never, nullptr), 0);
  CmiCounterMove(c, &st);
  return st;
}
void createFromFlags() {
  CmiCounterState st = movedState();
  CmiCounterCreateFrom(&st, CmiCounterActionFn(never, nullptr),
                       CMI_COUNTER_CHECK_ROUNDS);
  fail("CmiCounterCreateFrom with other flags was not refused");
}
void createFromAction() {
  CmiCounterState st = movedState();
  CmiCounterCreateFrom(&st, CmiCounterActionNone(), 0);
  fail("CmiCounterCreateFrom without the migrated counter's action was not "
       "refused");
}
void createFromState() {
  CmiCounterState st = movedState();
  st.curN = 0;
  CmiCounterCreateFrom(&st, CmiCounterActionFn(never, nullptr), 0);
  fail("CmiCounterCreateFrom with N 0 was not refused");
}
// A counter with CMI_COUNTER_AUTO_REARM always has a round open: the next
// round is armed before its action runs.
void createFromAuto() {
  CmiCounterState st;
  c = CmiCounterCreate(2, CmiCounterActionFn(never, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  CmiCounterMove(c, &st);
  st.word = 0;
  st.roundsStarted = st.roundsArmed;
  CmiCounterCreateFrom(&st, CmiCounterActionFn(never, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  fail("CmiCounterCreateFrom of a CMI_COUNTER_AUTO_REARM counter with no "
       "round open was not refused");
}
// A counter named in a target keeps its count check across a migration: in
// its action it migrates, and an owner-side contribution to the new counter before
// its re-arm is early. Error-checking builds abort; production builds count
// it toward the next round.
CmiCounter movedEarly;
void earlyMoveAction(void *, CmiCounter cc) {
  CmiCounterState st;
  CmiCounterMove(cc, &st);
  movedEarly = CmiCounterCreateFrom(&st, CmiCounterActionFn(never, nullptr), 0);
  CmiCounterContribute(movedEarly, 1); // early
  if (CmiCounterValue(movedEarly) != -1)
    fail("the value is %d after an early contribution",
         CmiCounterValue(movedEarly));
  pass("an early owner-side contribution after a migration counted toward "
       "the "
       "next round");
}
void moveContributeEarly() {
  c = CmiCounterCreate(1, CmiCounterActionFn(earlyMoveAction, nullptr), 0);
  CmiTarget t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  (void)t;
  CmiCounterContribute(c, 1); // the round fires; its action migrates c
}
void inflightDetached() {
  unsigned char mem[64];
  CmiRegion r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  CmiAttachment a = CmiAttachTarget(&t);
  CmiDetachTarget(a, nullptr, nullptr);
  int n = CmiAttachmentInFlight(a);
  fail("CmiAttachmentInFlight of a detached attachment returned %d", n);
}
void createFromNull() {
  CmiCounterCreateFrom(nullptr, CmiCounterActionFn(never, nullptr), 0);
  fail("CmiCounterCreateFrom with no state was not refused");
}
// The counter's destroy waits for the region it was paired with, so the
// counter is being destroyed when the contribution is made.
void contributeDestroying() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &r);
  c = CmiCounterCreate(2, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  (void)t;
  CmiCounterDestroy(c, 0, nullptr, nullptr);
  CmiCounterContribute(c, 1);
  fail("a contribution to a counter being destroyed was not refused");
}
void contributeZero() {
  c = CmiCounterCreate(1, CmiCounterActionFn(never, nullptr), 0);
  CmiCounterContribute(c, 0);
  fail("a contribution of weight 0 was not refused");
}
// A counter named in a target is count-checked: an owner-side contribution
// after the round fired and before the re-arm aborts in an error-checking
// build. A production build counts it toward the next round, which the
// re-arm then fires at once.
int earlyRuns;
void earlyAction(void *, CmiCounter cc) {
  if (++earlyRuns == 1) {
    CmiCounterRearm(cc, 1);
    return;
  }
  pass("an early owner-side contribution counted toward the next round");
}
void contributeEarly() {
  c = CmiCounterCreate(1, CmiCounterActionFn(earlyAction, nullptr), 0);
  CmiTarget t = CmiTargetMake(nullptr, CMI_PIECE_ALL, c);
  (void)t;
  CmiCounterContribute(c, 1); // the round fires; its action is queued
  CmiCounterContribute(c, 1); // early
  if (CmiCounterValue(c) != -1)
    fail("the value is %d after an early contribution", CmiCounterValue(c));
}
} // namespace aborts

// ------------------------------------------------------------------ main
static void (*g_start)() = nullptr;

CmiStartFn mymain(int argc, char **argv) {
  (void)argc;
  // Bind this PE per +setcpuaffinity/+pemap (every PE takes part);
  // ConverseInit does not.
  CmiInitCPUAffinity(argv);
  CpvInitialize(int, ctlIdx);
  CpvAccess(ctlIdx) = CmiRegisterHandler(ctlHandler);
  CpvInitialize(int, firedIdx);
  CpvAccess(firedIdx) = CmiRegisterHandler(actions::firedHandler);
  CpvInitialize(int, autoFiredIdx);
  CpvAccess(autoFiredIdx) = CmiRegisterHandler(autoFiredHandler);
  CpvInitialize(int, movedIdx);
  CpvAccess(movedIdx) = CmiRegisterHandler(movedHandler);
  CpvInitialize(PeData *, pd);
  CpvAccess(pd) = new PeData();
  CmiNodeBarrier();
  if (CmiMyPe() == 0) g_start();
  return 0;
}

struct Case {
  const char *name;
  void (*start)();
};

static void startPut() { put::start(false); }
static void startRounds() { put::start(true); }

static const Case kCases[] = {
    {"signal", sig::start},         {"put", startPut},
    {"rounds", startRounds},        {"auto", autom::start},
    {"local", localm::start},       {"get", getm::start},
    {"nocounter", nocount::start},  {"combos", combos::start},
    {"actions", actions::start},    {"teardown", tdown::start},
    {"batch", batch::start},        {"errors", errors::start},
    {"qd", qd::start},              {"early", early::start},
    {"early_local", earlyLocal::start},
    {"queued", queued::start},      {"queued_early", queued::startEarly},
    {"queued_destroying", queuedDestroying::start},
    {"race", race::start},          {"race_explicit", race::startExplicit},
    {"race_handler", race::startHandler},
    {"race_data", raceData::start},
    {"race_data_explicit", raceData::startExplicit},
    {"attach", attachm::start},     {"attach_all", attachm::startAll},
    {"auto_handler", autoHandler::start},
    {"destroy_wait", destroyWait::start},
    {"destroy_order", destroyOrder::start},
    {"done_order_old", doneOrder::startOld},
    {"done_order_new", doneOrder::startNew},
    {"detach_done_batch", doneBatch::start},
    {"detach_done_ended", doneEnded::start},
    {"detach_done_shared", doneShared::start},
    {"rearm_early", aborts::rearmEarly},
    {"round_skip", aborts::roundSkip},
    {"stale", aborts::stale},       {"detached", aborts::detached},
    {"stale_region", aborts::staleRegion},
    {"detached_handle", aborts::detachedHandle},
    {"double_detach", aborts::doubleDetach},
    {"bad_flags", aborts::badFlags},
    {"alloc_null", aborts::allocNull},
    {"late_attach", aborts::lateAttach},
    {"detach_all_put", aborts::detachAllPut},
    {"wrong_pe", aborts::wrongPe},  {"table_limit", aborts::tableLimit},
    {"contribute", contrib::start}, {"landed", landedm::start},
    {"late_registration", lateReg::start},
    {"contribute_wrong_pe", aborts::contributeWrongPe},
    {"landed_wrong_pe", aborts::landedWrongPe},
    {"landed_uncounted_wrong_pe", aborts::landedUncountedWrongPe},
    {"contribute_destroying", aborts::contributeDestroying},
    {"contribute_zero", aborts::contributeZero},
    {"contribute_early", aborts::contributeEarly},
    {"move", movem::start},         {"late_move", lateReg::startMove},
    {"action_pending_wrong_pe", aborts::actionPendingWrongPe},
    {"move_wrong_pe", aborts::moveWrongPe},
    {"value_wrong_pe", aborts::valueWrongPe},
    {"move_pending", aborts::movePending},
    {"move_paired", aborts::movePaired},
    {"move_destroying", aborts::moveDestroying},
    {"move_null", aborts::moveNull},
    {"create_from_flags", aborts::createFromFlags},
    {"create_from_action", aborts::createFromAction},
    {"create_from_state", aborts::createFromState},
    {"create_from_auto", aborts::createFromAuto},
    {"create_from_null", aborts::createFromNull},
    {"move_contribute_early", aborts::moveContributeEarly},
    {"inflight", inflightm::start},
    {"inflight_detached", aborts::inflightDetached},
};

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "+randomized_msgq") == 0) g_randomized = true;
    if (strcmp(argv[i], "+region_test_registration_delay") == 0 && i + 1 < argc)
      g_regDelayMs = atoi(argv[i + 1]);
    if (strcmp(argv[i], "+region_test_notice_first") == 0) g_noticeFirst = true;
  }
  for (int i = 1; i < argc && g_start == nullptr; i++)
    for (const Case &c : kCases)
      if (strcmp(argv[i], c.name) == 0) {
        g_mode = c.name;
        g_start = c.start;
      }
  if (g_start == nullptr) {
    fprintf(stderr, "region_counter_local: name a case:");
    for (const Case &c : kCases) fprintf(stderr, " %s", c.name);
    fprintf(stderr, "\n");
    return 1;
  }
  g_onCtl = [](Ctl *) {};
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
