#include "conv-topology.h"
#include "converse_internal.h" /* CmiStartBindingFingerprint */
#ifndef _WIN32 /* on Windows, sockRoutines.h has brought in Winsock */
#include <sys/socket.h>
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#include <netinet/in.h> /* for sockaddr_in */
#include <ifaddrs.h> /* for getifaddrs */
#include <net/if.h> /* for IFF_RUNNING */
#include <netdb.h> /* for getaddrinfo */
#endif
#include <cstring>


#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#define DEBUGP(x) /** CmiPrintf x; */

/** This scheme relies on using IP address to identify physical nodes
 * written by Gengbin Zheng  9/2008
 *
 * last updated 10/4/2009   Gengbin Zheng
 * added function CmiCpuTopologyEnabled() which retuens 1 when supported
 * when not supported return 0
 * all functions when cputopology not support, now act like a normal non-smp
 * case and all PEs are unique.
 *
 * major changes 10/28/09   Gengbin Zheng
 * - parameters changed from pe to node to be consistent with the function name
 * - two new functions:   CmiPhysicalNodeID and CmiPhysicalRank
 *
 * 3/5/2010   Gengbin Zheng
 * - use CmiReduce to optimize the collection of node info
 */

#if 1

#  include <stdio.h>
#  include <stdlib.h>
#ifndef _WIN32
#  include <unistd.h>
#endif
#include <atomic>
#include <cerrno>



void CmiInitMemAffinity(char **argv) {
    char *tmpstr = NULL;
    int maffinity_flag = CmiGetArgFlagDesc(argv,"+maffinity",
                                           "memory affinity");
    if (maffinity_flag && CmiMyPe()==0)
        CmiPrintf("memory affinity is not supported, +maffinity flag disabled.\n");

    /* consume the remaining possible arguments */
    CmiGetArgStringDesc(argv, "+memnodemap", &tmpstr, "define memory node mapping");
    CmiGetArgStringDesc(argv, "+mempol", &tmpstr, "define memory policy {bind, preferred or interleave} ");
}




struct _procInfo
{
  skt_ip_t ip;
  int pe;
  unsigned int binding;  // CmiStartBindingFingerprint() of the PE's process
  int rank;
  int nodeID;
};

typedef struct _hostnameMsg
{
  char core[CmiMsgHeaderSizeBytes];
  int n;
  _procInfo* procs;
} hostnameMsg;

// Followed by CmiNumPes() ints, the node of each PE, and then CmiNumNodes()
// ints, the start binding group of each process (see CmiStartBindingGroup).
typedef struct _nodeTopoMsg
{
  char core[CmiMsgHeaderSizeBytes];
  int* nodes;
} nodeTopoMsg;

// nodeIDs[pe] is the node number of processor pe
class CpuTopology
{
public:
  static int* nodeIDs;
  static int numPes;
  static int numNodes;
  static std::vector<int>* bynodes;
  static int supported;

  ~CpuTopology()
  {
    auto n = bynodes;
    bynodes = nullptr;
    delete[] n;
  }

  // return -1 when not supported
  int numUniqNodes()
  {
#  if 0
    if (numNodes != 0) return numNodes;
    int n = 0;
    for (int i=0; i<CmiNumPes(); i++) 
      if (nodeIDs[i] > n)
	n = nodeIDs[i];
    numNodes = n+1;
    return numNodes;
#  else
    if (numNodes > 0)
      return numNodes;  // already calculated
    std::vector<int> unodes(numPes);
    int i;
    for (i = 0; i < numPes; i++) unodes[i] = nodeIDs[i];
    std::sort(unodes.begin(), unodes.end());
    int last = -1;
    std::map<int, int> nodemap;  // nodeIDs can be out of range of [0,numNodes]
    for (i = 0; i < numPes; i++)
    {
      if (unodes[i] != last)
      {
        last = unodes[i];
        nodemap[unodes[i]] = numNodes;
        numNodes++;
      }
    }
    if (numNodes == 0)
    {
      numNodes = CmiNumNodes();
      numPes = CmiNumPes();
    }
    else
    {
      // re-number nodeIDs, which may be necessary e.g. on BlueGene/P
      for (i = 0; i < numPes; i++) nodeIDs[i] = nodemap[nodeIDs[i]];
      CpuTopology::supported = 1;
    }
    return numNodes;
#  endif
  }

  void sort()
  {
    int i;
    numUniqNodes();
    bynodes = new std::vector<int>[numNodes];
    if (supported)
    {
      for (i = 0; i < numPes; i++)
      {
        CmiAssert(nodeIDs[i] >= 0 &&
                  nodeIDs[i] <=
                      numNodes);  // Sanity check for bug that occurs on mpi-crayxt
        bynodes[nodeIDs[i]].push_back(i);
      }
    }
    else
    { /* not supported/enabled */
      for (i = 0; i < CmiNumPes(); i++) bynodes[CmiNodeOf(i)].push_back(i);
    }
  }

  void print()
  {
    // each line is assembled first and printed with one CmiPrintf
    CmiPrintf("Charm++> Cpu topology info:\n");
    std::string line = "PE to node map: ";
    for (int i = 0; i < CmiNumPes(); i++)
      line += std::to_string(nodeIDs[i]) + " ";
    CmiPrintf("%s\n", line.c_str());
    CmiPrintf("Node to PE map:\n");
    for (int i = 0; i < numNodes; i++)
    {
      line = "Chip #" + std::to_string(i) + ": ";
      for (int j = 0; j < bynodes[i].size(); j++)
        line += std::to_string(bynodes[i][j]) + " ";
      CmiPrintf("%s\n", line.c_str());
    }
  }
};

int* CpuTopology::nodeIDs = NULL;
int CpuTopology::numPes = 0;
int CpuTopology::numNodes = 0;
std::vector<int>* CpuTopology::bynodes = NULL;
int CpuTopology::supported = 0;

namespace CpuTopoDetails
{

static nodeTopoMsg* topomsg = NULL;
static std::map<skt_ip_t, _procInfo*> hostTable;
// The first process seen of each host and start binding, for the binding
// groups.
static std::map<std::pair<skt_ip_t, unsigned int>, int> bindingTable;
// startBindingGroups[node] is the binding group of a process: the same for
// processes on one host started on the same CPUs. NULL until the gather has
// run. It points into the broadcast message, after nodeIDs.
static int* startBindingGroups = NULL;

static int cpuTopoHandlerIdx;
static int cpuTopoRecvHandlerIdx;

static CpuTopology cpuTopo;
static int done = 0;
static int _noip = 0;
// LrtsPeOnNode's answer when the gather did not run: logical node -> its PEs.
// Filled on first use, under bylogicalnodeLock: the PEs of a process may ask
// at the same time.
static std::vector<std::vector<int>> bylogicalnode;
static std::mutex bylogicalnodeLock;
// The broadcast message the last gather kept (nodeIDs and startBindingGroups
// point into it).
static nodeTopoMsg* keptTopoMsg = NULL;


}  // namespace CpuTopoDetails

using namespace CpuTopoDetails;

// static void printTopology(int numNodes)
// {
//   // assume all nodes have same number of cores
//   const int ways = CmiHwlocTopologyLocal.num_pus;
//   if (ways > 1)
//     CmiPrintf(
//         "Charm++> Running on %d hosts (%d sockets x %d cores x %d PUs = %d-way SMP)\n",
//         numNodes, CmiHwlocTopologyLocal.num_sockets,
//         CmiHwlocTopologyLocal.num_cores / CmiHwlocTopologyLocal.num_sockets,
//         CmiHwlocTopologyLocal.num_pus / CmiHwlocTopologyLocal.num_cores, ways);
//   else
//     CmiPrintf("Charm++> Running on %d hosts\n", numNodes);
// }

static std::atomic<bool> cpuTopoSyncHandlerDone{};

// Clears the results of the last gather. Run by rank 0 of each process,
// between node barriers.
static void cpuTopoReset()
{
  topomsg = NULL;
  if (keptTopoMsg != NULL) CmiFree(keptTopoMsg);
  keptTopoMsg = NULL;
  cpuTopo.nodeIDs = NULL;
  startBindingGroups = NULL;
  delete[] cpuTopo.bynodes;
  cpuTopo.bynodes = NULL;
  cpuTopo.numPes = 0;
  cpuTopo.numNodes = 0;
  CpuTopology::supported = 0;
  hostTable.clear();
  bindingTable.clear();
  bylogicalnode.clear();
  done = 0;
  cpuTopoSyncHandlerDone = false;
}

static void cpuTopoSyncWait(std::atomic<bool>& done)
{
  do CsdSchedulePoll();
  while (!done.load());

  CsdSchedulePoll();
}

/* called on PE 0 */
static void cpuTopoHandler(void* m)
{
  _procInfo* rec;
  hostnameMsg* msg = (hostnameMsg*)m;
  int pe;

  if (topomsg == NULL)
  {
    int i;
    topomsg = (nodeTopoMsg*)CmiAlloc(sizeof(nodeTopoMsg) +
                                     (CmiNumPes() + CmiNumNodes()) * sizeof(int));
    CmiSetHandler((char*)topomsg, cpuTopoRecvHandlerIdx);
    topomsg->nodes = (int*)((char*)topomsg + sizeof(nodeTopoMsg));
    for (i = 0; i < CmiNumPes() + CmiNumNodes(); i++) topomsg->nodes[i] = -1;
  }
  CmiAssert(topomsg != NULL);

  msg->procs = (_procInfo*)((char*)msg + sizeof(hostnameMsg));
  CmiAssert(msg->n == CmiNumPes());
  for (int i = 0; i < msg->n; i++)
  {
    _procInfo* proc = msg->procs + i;

    /*   for debug
      skt_print_ip(str, msg->ip);
      printf("hostname: %d %s\n", msg->pe, str);
    */
    skt_ip_t& ip = proc->ip;
    pe = proc->pe;
    auto iter = hostTable.find(ip);
    if (iter != hostTable.end())
    {
      rec = iter->second;
    }
    else
    {
      proc->nodeID = pe;  // we will compact the node ID later
      rec = proc;
      hostTable.emplace(ip, proc);
    }
    topomsg->nodes[pe] = rec->nodeID;
    rec->rank++;

    const int node = CmiNodeOf(pe);
    topomsg->nodes[CmiNumPes() + node] =
        bindingTable.try_emplace(std::make_pair(ip, proc->binding), node).first->second;
  }

  // printTopology(hostTable.size());

  hostTable.clear();
  bindingTable.clear();
  CmiFree(msg);

  cpuTopoSyncHandlerDone = true;
}

/* called on each processor */
static void cpuTopoRecvHandler(void* msg)
{
  nodeTopoMsg* m = (nodeTopoMsg*)msg;
  m->nodes = (int*)((char*)m + sizeof(nodeTopoMsg));

  if (cpuTopo.nodeIDs == NULL)
  {
    keptTopoMsg = m;
    cpuTopo.nodeIDs = m->nodes;
    startBindingGroups = m->nodes + CmiNumPes();
    cpuTopo.sort();
  }
  else
    CmiFree(m);
  done++;

  // if (CmiMyPe() == 0) cpuTopo.print();

  cpuTopoSyncHandlerDone = true;
}

// reduction function
static void* combineMessage(int* size, void* data, void** remote, int count)
{
  int i, j;
  int nprocs = ((hostnameMsg*)data)->n;
  if (count == 0)
    return data;
  for (i = 0; i < count; i++) nprocs += ((hostnameMsg*)remote[i])->n;
  *size = sizeof(hostnameMsg) + sizeof(_procInfo) * nprocs;
  hostnameMsg* msg = (hostnameMsg*)CmiAlloc(*size);
  msg->procs = (_procInfo*)((char*)msg + sizeof(hostnameMsg));
  msg->n = nprocs;
  CmiSetHandler((char*)msg, cpuTopoHandlerIdx);

  int n = 0;
  hostnameMsg* m = (hostnameMsg*)data;
  m->procs = (_procInfo*)((char*)m + sizeof(hostnameMsg));
  for (j = 0; j < m->n; j++) msg->procs[n++] = m->procs[j];
  for (i = 0; i < count; i++)
  {
    m = (hostnameMsg*)remote[i];
    m->procs = (_procInfo*)((char*)m + sizeof(hostnameMsg));
    for (j = 0; j < m->n; j++) msg->procs[n++] = m->procs[j];
  }
  return msg;
}

/******************  API implementation **********************/

int LrtsCpuTopoEnabled() { return CpuTopology::supported; }

int LrtsPeOnSameNode(int pe1, int pe2)
{
  int* nodeIDs = cpuTopo.nodeIDs;
  if (!cpuTopo.supported || nodeIDs == NULL)
    return CmiNodeOf(pe1) == CmiNodeOf(pe2);
  else
    return nodeIDs[pe1] == nodeIDs[pe2];
}

// return -1 when not supported
int LrtsNumNodes()
{
  if (!cpuTopo.supported)
    return CmiNumNodes();
  else
    return cpuTopo.numUniqNodes();
}

int LrtsNodeSize(int node)
{
  return !cpuTopo.supported ? CmiNodeSize(node) : (int)cpuTopo.bynodes[node].size();
}

// pelist points to system memory, user should not free it.
// Without topology information (no hwloc, or +no_topo), every other query
// here treats each logical node as its own physical node; do the same, or
// this dereferences the never-built bynodes table.
void LrtsPeOnNode(int node, int** pelist, int* num)
{
  if (!cpuTopo.supported)
  {
    std::lock_guard<std::mutex> guard(bylogicalnodeLock);
    if (bylogicalnode.empty())
    {
      bylogicalnode.resize(CmiNumNodes());
      for (int n = 0; n < CmiNumNodes(); n++)
        for (int pe = CmiNodeFirst(n); pe < CmiNodeFirst(n) + CmiNodeSize(n); pe++)
          bylogicalnode[n].push_back(pe);
    }
    *num = bylogicalnode[node].size();
    if (pelist != NULL && *num > 0) *pelist = bylogicalnode[node].data();
    return;
  }
  *num = cpuTopo.bynodes[node].size();
  if (pelist != NULL && *num > 0)
    *pelist = cpuTopo.bynodes[node].data();
}

int LrtsRankOf(int pe)
{
  if (!cpuTopo.supported)
    return CmiRankOf(pe);
  const std::vector<int>& v = cpuTopo.bynodes[cpuTopo.nodeIDs[pe]];
  int rank = 0;
  int npes = v.size();
  while (rank < npes && v[rank] < pe) rank++;  // already sorted
  CmiAssert(v[rank] == pe);
  return rank;
}

int LrtsNodeOf(int pe)
{
  if (!cpuTopo.supported)
    return CmiNodeOf(pe);
  return cpuTopo.nodeIDs[pe];
}

// the least number processor on the same physical node
int LrtsNodeFirst(int node)
{
  if (!cpuTopo.supported)
    return CmiNodeFirst(node);
  return cpuTopo.bynodes[node][0];
}

// Registers the gather's handlers.
static void LrtsCpuTopoRegister()
{
  CmiAssignOnce(&cpuTopoHandlerIdx, CmiRegisterHandler((CmiHandler)cpuTopoHandler));
  CmiAssignOnce(&cpuTopoRecvHandlerIdx,
                CmiRegisterHandler((CmiHandler)cpuTopoRecvHandler));
}

#if CMK_SHRINK_EXPAND
extern int Cmi_mynode;  // convcore.cpp

// CmiRescaleGatherTopology's table for process i: its host and binding, and 1
// if it has a table now.
struct RescaleTopoEntry
{
  long ip, binding, have;
};

// A survivor pass after a no-op rescale: consumes the gather's flags and
// registers its handlers, and keeps the last gather's answers.
static void LrtsKeepCpuTopo(char** argv)
{
  CmiGetArgFlagDesc(argv, "+obtain_cpu_topology", "obtain cpu topology info");
  CmiGetArgFlagDesc(argv, "+skip_cpu_topology",
                    "skip the processof getting cpu topology info");
  CmiGetArgFlagDesc(argv, "+show_cpu_topology", "Show cpu topology info");
  LrtsCpuTopoRegister();
  CmiNodeAllBarrier();
  CcdRaiseCondition(CcdTOPOLOGY_AVAIL);
}
#endif

void LrtsInitCpuTopo(char** argv)
{
  static skt_ip_t myip;
  double startT;

  int obtain_flag = 1;  // default on
  int show_flag = 0;    // default not show topology

#  if __FAULT__
  obtain_flag = 0;
#  endif
  if (CmiGetArgFlagDesc(argv, "+obtain_cpu_topology", "obtain cpu topology info"))
    obtain_flag = 1;
  if (CmiGetArgFlagDesc(argv, "+skip_cpu_topology",
                        "skip the processof getting cpu topology info"))
    obtain_flag = 0;
  if (CmiGetArgFlagDesc(argv, "+show_cpu_topology", "Show cpu topology info"))
    show_flag = 1;

  LrtsCpuTopoRegister();

  if (!obtain_flag)
  {
    if (CmiMyRank() == 0)
      cpuTopo.sort();
    CmiNodeAllBarrier();
    CcdRaiseCondition(CcdTOPOLOGY_AVAIL);  // call callbacks
    return;
  }

  if (CmiMyPe() == 0)
  {
    startT = CmiWallTimer();
  }

#  if 0
  if (gethostname(hostname, 999)!=0) {
      strcpy(hostname, "");
  }
#  endif
#  if CMK_CRAYXE || CMK_CRAYXC || CMK_CRAYEX
  if (CmiMyRank() == 0)
  {
    int numPes = cpuTopo.numPes = CmiNumPes();
    int numNodes = CmiNumNodes();
    cpuTopo.nodeIDs = new int[numPes];
    CpuTopology::supported = 1;

    int nid;
    for (int i = 0; i < numPes; i++)
    {
      nid = getXTNodeID(CmiNodeOf(i), numNodes);
      cpuTopo.nodeIDs[i] = nid;
    }
    int prev = -1;
    nid = -1;

    // this assumes that all cores on a node have consecutive MPI rank IDs
    // and then changes nodeIDs to 0 to numNodes-1
    for (int i = 0; i < numPes; i++)
    {
      if (cpuTopo.nodeIDs[i] != prev)
      {
        prev = cpuTopo.nodeIDs[i];
        cpuTopo.nodeIDs[i] = ++nid;
      }
      else
        cpuTopo.nodeIDs[i] = nid;
    }
    cpuTopo.sort();
    if (CmiMyPe() == 0)
      printTopology(cpuTopo.numNodes);
  }
  CmiNodeAllBarrier();

#  else

  /* get my ip address */
  if (CmiMyRank() == 0)
  {
    myip = skt_my_ip(); /* not thread safe, so only calls on rank 0 */
    // fprintf(stderr, "[%d] IP is %d.%d.%d.%d\n", CmiMyPe(),
    // myip.data[0],myip.data[1],myip.data[2],myip.data[3]);
    cpuTopo.numPes = CmiNumPes();
  }

  CmiNodeAllBarrier();
  if (_noip)
  {
    if (CmiMyRank() == 0)
      cpuTopo.sort();
    CcdRaiseCondition(CcdTOPOLOGY_AVAIL);  // call callbacks
    return;
  }

  {
    /* prepare a msg to send */
    hostnameMsg* msg = (hostnameMsg*)CmiAlloc(sizeof(hostnameMsg) + sizeof(_procInfo));
    msg->n = 1;
    msg->procs = (_procInfo*)((char*)msg + sizeof(hostnameMsg));
    CmiSetHandler((char*)msg, cpuTopoHandlerIdx);
    auto proc = &msg->procs[0];
    proc->pe = CmiMyPe();
    proc->ip = myip;
    proc->binding = CmiStartBindingFingerprint();
    proc->rank = 0;
    proc->nodeID = 0;
    CmiReduce(msg, sizeof(hostnameMsg) + sizeof(_procInfo), combineMessage);

    cpuTopoSyncWait(cpuTopoSyncHandlerDone);

    if (CmiMyRank() == 0)
    {
      if (CmiMyPe() == 0)
      {
        CmiSyncNodeBroadcastAllAndFree(
            sizeof(nodeTopoMsg) + (CmiNumPes() + CmiNumNodes()) * sizeof(int), (char*)topomsg);
        topomsg = NULL;  // freed by the broadcast

        CsdSchedulePoll();
      }

    }
  }

  CmiBarrier();

  if (CmiMyPe() == 0)
  {
    CmiPrintf("Charm++> cpu topology info is gathered in %.3f seconds.\n",
              CmiWallTimer() - startT);
  }
#  endif

  // now every one should have the node info
  CcdRaiseCondition(CcdTOPOLOGY_AVAIL);  // call callbacks
  if (CmiMyPe() == 0 && show_flag)
    cpuTopo.print();
}

#else /* not supporting cpu topology */

extern "C" void LrtsInitCpuTopo(char** argv)
{
  /* do nothing */
  int obtain_flag =
      CmiGetArgFlagDesc(argv, "+obtain_cpu_topology", "obtain cpu topology info");
  CmiGetArgFlagDesc(argv, "+skip_cpu_topology",
                    "skip the processof getting cpu topology info");
  CmiGetArgFlagDesc(argv, "+show_cpu_topology", "Show cpu topology info");
}

#endif

/* Idempotent, because there are now two callers: reconverse runs the gather
 * itself when +ipc needs to know which processes share a host, and Charm++
 * runs it from its own init. A second gather would post a reduction whose
 * partners never arrive, so a repeat call only re-raises the availability
 * condition -- which is what a caller between the two calls is waiting on.
 *
 * Every PE sets the flag at the end of its own first call, and reads it at
 * the start of its next one, so no PE can skip a gather its peers are still
 * running: LrtsInitCpuTopo has a node barrier every PE must reach. */
/* The flag holds the pass of the last first call, plus one. On a survivor
 * pass the first call runs again: after a no-op rescale it keeps the last
 * answers, and after a membership change it gathers again. See
 * doc/internals/rescale.md, "Topology on a no-op rescale". */
static std::atomic<int> cpuTopoInitDone{0};

void CmiInitCPUTopology(char** argv)
{
  const int pass = _Cmi_rescalePass;
  const int seen = cpuTopoInitDone.load(std::memory_order_acquire);
  if (seen == pass + 1)
  {
    CcdRaiseCondition(CcdTOPOLOGY_AVAIL);
    return;
  }
#if CMK_SHRINK_EXPAND
  if (seen != 0 && !_Cmi_rescaleMembershipChanged)
  {
    LrtsKeepCpuTopo(argv);
    cpuTopoInitDone.store(pass + 1, std::memory_order_release);
    return;
  }
#endif
  if (seen != 0)
  {
    CmiNodeAllBarrier();
    if (CmiMyRank() == 0) cpuTopoReset();
    CmiNodeAllBarrier();
  }
  LrtsInitCpuTopo(argv);
  cpuTopoInitDone.store(pass + 1, std::memory_order_release);
}

#if CMK_SHRINK_EXPAND
// On every process after the set of processes has changed, before the survivor
// pass: builds the tables again for the new numbers, without the scheduler
// (one PE per process). If a process had none, no process has one afterwards.
void CmiRescaleGatherTopology(void)
{
  const int n = CmiNumNodes();
  // CmiMyNode() is the old number until the PE resumes.
  const int me = Cmi_mynode;
  const bool had = keptTopoMsg != NULL;
  std::vector<RescaleTopoEntry> all(n, RescaleTopoEntry{0, 0, 0});
  if (had)
  {
    const skt_ip_t ip = skt_my_ip();
    RescaleTopoEntry& mine = all[me];
    memcpy(&mine.ip, &ip, sizeof(ip));
    mine.binding = (long)CmiStartBindingFingerprint();
    mine.have = 1;
  }
  comm_backend::allreduceSumLong(&all[0].ip, 3 * n);
  cpuTopoReset();
  if (cpuTopoInitDone.load() != 0) cpuTopoInitDone.store(_Cmi_rescalePass + 1);
  for (const RescaleTopoEntry& e : all)
    if (e.have == 0) return;
  nodeTopoMsg* m = (nodeTopoMsg*)CmiAlloc(sizeof(nodeTopoMsg) + 2 * n * sizeof(int));
  m->nodes = (int*)((char*)m + sizeof(nodeTopoMsg));
  std::map<long, int> hosts;
  std::map<std::pair<long, long>, int> bindings;
  for (int i = 0; i < n; i++)
  {
    m->nodes[i] = hosts.emplace(all[i].ip, i).first->second;
    m->nodes[n + i] =
        bindings.emplace(std::make_pair(all[i].ip, all[i].binding), i).first->second;
  }
  cpuTopoRecvHandler(m);
}
#endif

int CmiCpuTopologyEnabled() { return LrtsCpuTopoEnabled(); }
int CmiPeOnSamePhysicalNode(int pe1, int pe2) { return LrtsPeOnSameNode(pe1, pe2); }
int CmiNumPhysicalNodes() { return LrtsNumNodes(); }
int CmiNumPesOnPhysicalNode(int node) { return LrtsNodeSize(node); }
void CmiGetPesOnPhysicalNode(int node, int** pelist, int* num)
{
  LrtsPeOnNode(node, pelist, num);
}
int CmiPhysicalRank(int pe) { return LrtsRankOf(pe); }
int CmiPhysicalNodeID(int pe) { return LrtsNodeOf(pe); }
int CmiGetFirstPeOnPhysicalNode(int node) { return LrtsNodeFirst(node); }

/* -1 when the gather has not run (+skip_cpu_topology, no IP address): callers
 * then know only their own process's binding. The gather, like the rest of
 * this file, covers the processes of this partition only (+partitions). */
int CmiStartBindingGroup(int node)
{
  return startBindingGroups != NULL ? startBindingGroups[node] : -1;
}

/* Rank of a logical node (process) among the logical nodes that share its
 * physical node -- the quantity callers need to index per-host structures
 * such as GPU device assignments and IPC pools.
 *
 * Derived from the topology the machine layer reports, not from arithmetic
 * over node counts. A formula like
 *     CmiNodeOf(pe) % (CmiNumNodes() / CmiNumPhysicalNodes())
 * assumes processes per host are uniform, that logical node numbering is
 * contiguous within a host and ordered by host, and that the totals do not
 * change; heterogeneous launches, cyclic rank placement and job resizing each
 * break one of those silently. Enumeration holds in all of them.
 *
 * O(PEs on the physical node): intended to be called once and cached, not on
 * a per-operation path.
 */
int CmiNodeRankOnPhysicalNode(int node)
{
  int* pelist = NULL;
  int num = 0;
  CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(CmiNodeFirst(node)), &pelist, &num);
  if (pelist == NULL || num <= 0) return 0; // topology unavailable: one node per host

  std::vector<int> nodes;
  nodes.reserve(num);
  for (int i = 0; i < num; i++)
  {
    const int n = CmiNodeOf(pelist[i]);
    if (std::find(nodes.begin(), nodes.end(), n) == nodes.end()) nodes.push_back(n);
  }
  std::sort(nodes.begin(), nodes.end());
  const std::vector<int>::iterator it = std::lower_bound(nodes.begin(), nodes.end(), node);
  if (it == nodes.end() || *it != node) return 0;
  return (int)(it - nodes.begin());
}
