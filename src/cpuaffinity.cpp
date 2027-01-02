/*
 This scheme relies on using IP address to identify hosts and assign
 cpu affinity.

 When CMK_NO_SOCKETS, which is typically on cray xt3 and bluegene/L,
 there is no hostname.
 *
 * last updated 3/20/2010   Gengbin Zheng
 * new options +pemap +commmap takes complex pattern of a list of cores
*/

// _GNU_SOURCE must be defined before the first #include: it is what makes
// glibc's <sched.h> expose cpu_set_t and CPU_ZERO/CPU_OR, and once any header
// has pulled <sched.h> in under its own include guard, defining it later has
// no effect. Every C++ compiler on Linux happens to predefine it (libstdc++
// and libc++ both require it), so the old placement below the includes was
// harmless in practice -- but the guards on the CPU_OR blocks in this file
// silently compile the affinity code away if it is ever missing, so do not
// rely on that. Charm++'s src/conv-core/cpuaffinity.C defines it here too.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "converse_internal.h"

#include <thread> // std::thread::hardware_concurrency, for the no-hwloc CmiNumCores

#ifdef RECONVERSE_ENABLE_CPU_AFFINITY
#ifdef _WIN32
// Ahead of hwloc.h, which includes <windows.h>: this sets NOMINMAX and
// WIN32_LEAN_AND_MEAN for it. Also gives strtok_r (as strtok_s) and memset.
#include "win32_compat.h"
#endif

#include "hwloc.h"

#ifdef _WIN32
// Windows has no cpu_set_t; this mask of 1024 PUs stands in for it in the
// affinity check, and defining CPU_OR enables the same code as on Linux. See
// doc/internals/cpu-affinity.md, "Windows".
#define CMI_WIN_CPU_SETSIZE 1024
typedef struct {
  unsigned long long bits[CMI_WIN_CPU_SETSIZE / 64];
} cpu_set_t;
#define CPU_ZERO(s) memset((s), 0, sizeof(cpu_set_t))
#define CPU_SET(c, s) ((s)->bits[(c) / 64] |= 1ull << ((c) % 64))
#define CPU_OR(d, a, b)                                                      \
  do {                                                                       \
    for (int i_ = 0; i_ < CMI_WIN_CPU_SETSIZE / 64; ++i_)                    \
      (d)->bits[i_] = (a)->bits[i_] | (b)->bits[i_];                         \
  } while (0)
static int CPU_COUNT(const cpu_set_t *s) {
  int n = 0;
  for (int i = 0; i < CMI_WIN_CPU_SETSIZE / 64; ++i)
    for (unsigned long long w = s->bits[i]; w; w &= w - 1) ++n;
  return n;
}
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <queue>
#include <string>
#include <utility>
#include <vector>

static int affMsgsRecvd = 1;  // number of affinity messages received at PE0
#if defined(CPU_OR)
static cpu_set_t core_usage;  // used to record union of CPUs used by every PE in physical node
#endif
static int aff_is_set = 0;

static std::atomic<bool> cpuPhyAffCheckDone{};

struct affMsg {
  char core[CmiMsgHeaderSizeBytes];
  #if defined(CPU_OR)
  cpu_set_t affinity;
  #endif
};

CmiHwlocTopology CmiHwlocTopologyLocal;
static int cpuPhyNodeAffinityRecvHandlerIdx;

// topology is the set of resources available to this process
// legacy_topology includes resources disallowed by the system, to implement
// CmiNumCores
static hwloc_topology_t topology, legacy_topology;

// The CPUs the process was started on, when they are fewer than the topology
// holds: a launcher bound it (srun --cpu-bind, taskset, numactl, mpirun's
// binding). nullptr when the process may use every CPU of the topology, or
// when the platform cannot say. +setcpuaffinity places the process's PEs
// within these CPUs when they are on enough cores (reconverse#347). Set in
// CmiInitHwlocTopology on the main thread before the PE threads exist, and
// never changed afterwards.
static hwloc_cpuset_t start_binding = nullptr;

int CmiNumCores(void)
{
  // PU count is the intended output here rather than literal cores
  return CmiHwlocTopologyLocal.total_num_pus;
}

// A cpuset as text, in hwloc's mask format ("0x0000000f") or, with list set,
// as a list ("0-3"). The buffer is ours: never free() a string hwloc
// allocated. See doc/internals/cpu-affinity.md, "Strings from hwloc".
static std::string bitmapString(hwloc_const_bitmap_t set, bool list = false)
{
  int n = list ? hwloc_bitmap_list_snprintf(nullptr, 0, set)
               : hwloc_bitmap_snprintf(nullptr, 0, set);
  if (n < 0) return "?";
  std::string s((size_t)n + 1, '\0');
  if (list)
    hwloc_bitmap_list_snprintf(&s[0], s.size(), set);
  else
    hwloc_bitmap_snprintf(&s[0], s.size(), set);
  s.resize((size_t)n);
  return s;
}

static int search_pemap(char *pecoremap, int pe)
{
  int *map = (int *)malloc(CmiNumPesGlobal()*sizeof(int));
  char *ptr = NULL;
  int h, i, j, k, count;
  int plusarr[128];
  char *str;

  char *mapstr = (char*)malloc(strlen(pecoremap)+1);
  strcpy(mapstr, pecoremap);

  str = strtok_r(mapstr, ",", &ptr);
  count = 0;
  while (str && count < CmiNumPesGlobal())
  {
      int hasdash=0, hascolon=0, hasdot=0, hasstar1=0, hasstar2=0, numplus=0;
      int start, end, stride=1, block=1;
      int iter=1;
      plusarr[0] = 0;
      for (i=0; i<strlen(str); i++) {
          if (str[i] == '-' && i!=0) hasdash=1;
          else if (str[i] == ':') hascolon=1;
          else if (str[i] == '.') hasdot=1;
          else if (str[i] == 'x') hasstar1=1;
          else if (str[i] == 'X') hasstar2=1;
          else if (str[i] == '+') {
            if (str[i+1] == '+' || str[i+1] == '-') {
              printf("Warning: Check the format of \"%s\".\n", str);
            } else if (sscanf(&str[i], "+%d", &plusarr[++numplus]) != 1) {
              printf("Warning: Check the format of \"%s\".\n", str);
              --numplus;
            }
          }
      }
      if (hasstar1 || hasstar2) {
          if (hasstar1) sscanf(str, "%dx", &iter);
          if (hasstar2) sscanf(str, "%dX", &iter);
          while (*str!='x' && *str!='X') str++;
          str++;
      }
      if (hasdash) {
          if (hascolon) {
            if (hasdot) {
              if (sscanf(str, "%d-%d:%d.%d", &start, &end, &stride, &block) != 4)
                 printf("Warning: Check the format of \"%s\".\n", str);
            }
            else {
              if (sscanf(str, "%d-%d:%d", &start, &end, &stride) != 3)
                 printf("Warning: Check the format of \"%s\".\n", str);
            }
          }
          else {
            if (sscanf(str, "%d-%d", &start, &end) != 2)
                 printf("Warning: Check the format of \"%s\".\n", str);
          }
      }
      else {
          sscanf(str, "%d", &start);
          end = start;
      }
      if (block > stride) {
        printf("Warning: invalid block size in \"%s\" ignored.\n", str);
        block=1;
      }
      //if (CmiMyPe() == 0) printf("iter: %d start: %d end: %d stride: %d, block: %d. plus %d \n", iter, start, end, stride, block, numplus);
      for (k = 0; k<iter; k++) {
        for (i = start; i<=end; i+=stride) {
          for (j=0; j<block; j++) {
            if (i+j>end) break;
            for (h=0; h<=numplus; h++) {
              map[count++] = i+j+plusarr[h];
              if (count == CmiNumPesGlobal()) break;
            }
            if (count == CmiNumPesGlobal()) break;
          }
          if (count == CmiNumPesGlobal()) break;
        }
        if (count == CmiNumPesGlobal()) break;
      }
      str = strtok_r(NULL, ",", &ptr);
  }
  i = map[pe % count];

  free(map);
  free(mapstr);
  return i;
}

// Check if provided mapping string uses logical indices as assigned by hwloc.
// Logical indices are used if the first character of the map string is an L
// (case-insensitive).
static int check_logical_indices(char **mapptr) {
  if ((*mapptr)[0] == 'l' || (*mapptr)[0] == 'L') {
    (*mapptr)++; // Exclude the L character from the string
    return 1;
  }

  return 0;
}

/*print_thread_affinity from old converse*/
int CmiPrintCPUAffinity(void) {
  hwloc_cpuset_t cpuset = hwloc_bitmap_alloc();
  // And try to bind ourself there. */
  if (hwloc_get_cpubind(topology, cpuset, HWLOC_CPUBIND_THREAD) == -1) {
    int error = errno;
    CmiPrintf("[%d] thread CPU affinity mask is unknown %s\n", CmiMyPe(), strerror(error));
    hwloc_bitmap_free(cpuset);
    return -1;
  }

  CmiPrintf("[%d] thread CPU affinity mask is %s\n", CmiMyPe(),
            bitmapString(cpuset).c_str());
  hwloc_bitmap_free(cpuset);
  return 0;

}

static void cpuAffSyncWait(std::atomic<bool> & done)
{
  do
    CsdSchedulePoll();
  while (!done.load());

  CsdSchedulePoll();
}

static void cpuPhyNodeAffinityRecvHandler(void *msg)
{
  static int count = 0;

  affMsg *m = (affMsg *)msg;
#if defined(CPU_OR)
  CPU_OR(&core_usage, &core_usage, &m->affinity);
  affMsgsRecvd++;
#endif
  CmiFree(m);

  if (++count == CmiNumPesOnPhysicalNode(0) - 1)
    cpuPhyAffCheckDone = true;
}

#if defined(_WIN32)
int get_thread_affinity(cpu_set_t *cpuset) {
  CPU_ZERO(cpuset);
  hwloc_bitmap_t set = hwloc_bitmap_alloc();
  if (hwloc_get_cpubind(topology, set, HWLOC_CPUBIND_THREAD) == -1) {
    hwloc_bitmap_free(set);
    return -1;
  }
  unsigned pu;
  hwloc_bitmap_foreach_begin(pu, set)
    if (pu < CMI_WIN_CPU_SETSIZE) CPU_SET(pu, cpuset);
  hwloc_bitmap_foreach_end();
  hwloc_bitmap_free(set);
  return 0;
}
#elif defined(CPU_OR)
int get_thread_affinity(cpu_set_t *cpuset) {
  CPU_ZERO(cpuset);
  if ((errno = pthread_getaffinity_np(pthread_self(), sizeof(cpu_set_t), cpuset))) {
    perror("pthread_getaffinity");
    return -1;
  }
  return 0;
}
#endif

#if defined(CPU_OR)
int get_affinity(cpu_set_t *cpuset) {
  return get_thread_affinity(cpuset);
}
#endif

void CmiInitHwlocTopology(void) {
  int depth;

  hwloc_topology_init(&topology);
  hwloc_topology_load(topology);

  // packages == sockets
  depth = hwloc_get_type_depth(topology, HWLOC_OBJ_PACKAGE);
  CmiHwlocTopologyLocal.num_sockets =
      depth != HWLOC_TYPE_DEPTH_UNKNOWN
          ? hwloc_get_nbobjs_by_depth(topology, depth)
          : 1;

  // cores
  depth = hwloc_get_type_depth(topology, HWLOC_OBJ_CORE);
  CmiHwlocTopologyLocal.num_cores =
      depth != HWLOC_TYPE_DEPTH_UNKNOWN
          ? hwloc_get_nbobjs_by_depth(topology, depth)
          : 1;

  // PUs
  depth = hwloc_get_type_depth(topology, HWLOC_OBJ_PU);
  CmiHwlocTopologyLocal.num_pus =
      depth != HWLOC_TYPE_DEPTH_UNKNOWN
          ? hwloc_get_nbobjs_by_depth(topology, depth)
          : 1;

  // Legacy: Determine the system's total PU count

  hwloc_topology_init(&legacy_topology);
#if HWLOC_API_VERSION >= 0x00020000
  // HWLOC 2.0+ supports HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED
  hwloc_topology_set_flags(legacy_topology,
                           hwloc_topology_get_flags(legacy_topology) |
                               HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED);
#else
  // For HWLOC 1.x, use HWLOC_TOPOLOGY_FLAG_WHOLE_SYSTEM to include all PUs
  hwloc_topology_set_flags(legacy_topology,
                           hwloc_topology_get_flags(legacy_topology) |
                               HWLOC_TOPOLOGY_FLAG_WHOLE_SYSTEM);
#endif
  hwloc_topology_load(legacy_topology);

  depth = hwloc_get_type_depth(legacy_topology, HWLOC_OBJ_PU);
  CmiHwlocTopologyLocal.total_num_pus =
      depth != HWLOC_TYPE_DEPTH_UNKNOWN
          ? hwloc_get_nbobjs_by_depth(legacy_topology, depth)
          : 1;

  // The CPUs the launcher gave the process. ConverseInit calls this on the
  // main thread before it creates the PE threads, so nothing has been bound
  // by +setcpuaffinity yet, and ConverseInit has already undone any binding
  // made while the network was opened (reconverse#320). The topology already
  // leaves out CPUs the cgroup does not allow, but not CPUs outside this
  // binding.
  hwloc_cpuset_t binding = hwloc_bitmap_alloc();
  hwloc_const_cpuset_t all = hwloc_get_root_obj(topology)->cpuset;
#ifdef _WIN32
  // The process query: a thread's affinity covers one processor group only.
  // That query fails for a process spanning groups, so start_binding stays unset.
  // See doc/internals/cpu-affinity.md, "Processor groups".
  const hwloc_cpubind_flags_t start_flags = HWLOC_CPUBIND_PROCESS;
#else
  const hwloc_cpubind_flags_t start_flags = HWLOC_CPUBIND_THREAD;
#endif
  if (hwloc_get_cpubind(topology, binding, start_flags) == 0)
  {
    hwloc_bitmap_and(binding, binding, all);
    if (!hwloc_bitmap_iszero(binding) && !hwloc_bitmap_isequal(binding, all))
    {
      start_binding = binding;
      binding = nullptr;
    }
  }
  if (binding != nullptr) hwloc_bitmap_free(binding);
}

unsigned int CmiStartBindingFingerprint(void)
{
  if (start_binding == nullptr) return 0;
  // 32-bit FNV-1a over the CPU indices. Two processes of one host with
  // different masks get the same value about once in 2^32 pairs; they would
  // then count as one group, so their PEs still stay within their own masks
  // but the group could be judged too small for its PEs.
  unsigned int h = 2166136261u;
  for (int i = hwloc_bitmap_first(start_binding); i != -1;
       i = hwloc_bitmap_next(start_binding, i))
  {
    h ^= (unsigned int)i;
    h *= 16777619u;
  }
  return h != 0 ? h : 1;
}

// Both binders act on the caller: the process, or the calling thread.
static int set_process_affinity(hwloc_cpuset_t cpuset)
{
  if (hwloc_set_cpubind(topology, cpuset, HWLOC_CPUBIND_PROCESS|HWLOC_CPUBIND_STRICT))
  {
    int error = errno;
    CmiPrintf("HWLOC> Couldn't bind to cpuset %s: %s\n",
              bitmapString(cpuset).c_str(), strerror(error));
    return -1;
  }
  return 0;
}


static int set_thread_affinity(hwloc_cpuset_t cpuset)
{
  if (hwloc_set_cpubind(topology, cpuset, HWLOC_CPUBIND_THREAD|HWLOC_CPUBIND_STRICT))
  {
    int error = errno;
    CmiPrintf("HWLOC> Couldn't bind to cpuset %s: %s\n",
              bitmapString(cpuset).c_str(), strerror(error));
    return -1;
  }
  return 0;
}

static void bind_process_only(hwloc_obj_type_t process_unit)
{
  hwloc_cpuset_t cpuset;

  int process_unitcount = hwloc_get_nbobjs_by_type(topology, process_unit);

  int process_assignment = CmiMyRank() % process_unitcount;

  hwloc_obj_t process_obj = hwloc_get_obj_by_type(topology, process_unit, process_assignment);
  set_process_affinity(process_obj->cpuset);
}

static void bind_threads_only(hwloc_obj_type_t thread_unit)
{
  hwloc_cpuset_t cpuset;

  int thread_unitcount = hwloc_get_nbobjs_by_type(topology, thread_unit);

  int thread_assignment = CmiMyRank() % thread_unitcount;

  hwloc_obj_t thread_obj = hwloc_get_obj_by_type(topology, thread_unit, thread_assignment);
  hwloc_cpuset_t thread_cpuset = hwloc_bitmap_dup(thread_obj->cpuset);
  hwloc_bitmap_singlify(thread_cpuset);
  set_thread_affinity(thread_cpuset);
  hwloc_bitmap_free(thread_cpuset);
}

static void bind_process_and_threads(hwloc_obj_type_t process_unit, hwloc_obj_type_t thread_unit)
{
  hwloc_cpuset_t cpuset;

  int process_unitcount = hwloc_get_nbobjs_by_type(topology, process_unit);

  int process_assignment = CmiMyRank() % process_unitcount;

  hwloc_obj_t process_obj = hwloc_get_obj_by_type(topology, process_unit, process_assignment);
  set_process_affinity(process_obj->cpuset);

  int thread_unitcount = hwloc_get_nbobjs_inside_cpuset_by_type(topology, process_obj->cpuset, thread_unit);

  int thread_assignment = CmiMyRank() % thread_unitcount;

  hwloc_obj_t thread_obj = hwloc_get_obj_inside_cpuset_by_type(topology, process_obj->cpuset, thread_unit, thread_assignment);
  hwloc_cpuset_t thread_cpuset = hwloc_bitmap_dup(thread_obj->cpuset);
  hwloc_bitmap_singlify(thread_cpuset);
  set_thread_affinity(thread_cpuset);
  hwloc_bitmap_free(thread_cpuset);
}

static int set_default_affinity(void){
  char *s;
  int n = -1;

  if ((s = getenv("CmiProcessPerSocket")))
  {
    n = atoi(s);
    if (getenv("CmiOneWthPerCore"))
      bind_process_and_threads(HWLOC_OBJ_PACKAGE, HWLOC_OBJ_CORE);
    else if (getenv("CmiOneWthPerPU"))
      bind_process_and_threads(HWLOC_OBJ_PACKAGE, HWLOC_OBJ_PU);
    else
      bind_process_only(HWLOC_OBJ_PACKAGE);
  }
  else if ((s = getenv("CmiProcessPerCore")))
  {
    n = atoi(s);
    if (getenv("CmiOneWthPerPU"))
      bind_process_and_threads(HWLOC_OBJ_CORE, HWLOC_OBJ_PU);
    else
      bind_process_only(HWLOC_OBJ_CORE);
  }
  else if ((s = getenv("CmiProcessPerPU")))
  {
    n = atoi(s);
    bind_process_only(HWLOC_OBJ_PU);
  }
  else // if ((s = getenv("CmiProcessPerHost")))
  {
    if (getenv("CmiOneWthPerSocket"))
    {
      n = 0;
      bind_threads_only(HWLOC_OBJ_PACKAGE);
    }
    else if (getenv("CmiOneWthPerCore"))
    {
      n = 0;
      bind_threads_only(HWLOC_OBJ_CORE);
    }
    else if (getenv("CmiOneWthPerPU"))
    {
      n = 0;
      bind_threads_only(HWLOC_OBJ_PU);
    }
  }

  return n != -1;
}

/*
 * Distributes PUs among PEs in a multi-level round robin fashion.
 *
 * For example, a machine with two sockets x two cores x two PUs,
 *           M0
 *     S0          S1
 *  C0    C1    C2    C3
 * 0  1  2  3  4  5  6  7
 * will result in: 0 4 2 6 1 5 3 7
 *
 * With a single socket containing four cores instead,
 *           M0
 *           S0
 *  C0    C1    C2    C3
 * 0  1  2  3  4  5  6  7
 * the output is: 0 2 4 6 1 3 5 7
 *
 * The function takes a parameter to limit the count of PUs returned.
 * With the single socket example and +p5 in argv, the function returns: 0 2 4 6 1
 * The caller then sorts this list so that PE number locality implies PU locality,
 * while still spreading the work units as much as possible: 0 1 2 4 6
 * With +p8, the result would be: 0 1 2 3 4 5 6 7
 *
 * Given a cpuset `within`, the function skips every child that holds none of
 * its CPUs, so the round robin runs over the part of the tree that holds them
 * and returns only PUs in `within`. When the container is not itself the
 * parent of the cores (the root is not, on a host with packages), it takes a
 * PU from every core that `within` touches before a second PU of any, so
 * with no more ranks than those cores, every rank gets a core of its own.
 */
static std::vector<hwloc_obj_t> getPUListForAutoAffinity(hwloc_obj_t container, unsigned int numranks,
                                                         hwloc_const_cpuset_t within = nullptr)
{
  std::vector<hwloc_obj_t> pu_list;
  std::map<int, std::queue<std::pair<hwloc_obj_t, unsigned int>>> depthqueues;

  // The index of the first child at or after i that holds a CPU in `within`,
  // or obj->arity if there is none.
  auto nextChild = [within](hwloc_obj_t obj, unsigned int i) -> unsigned int
  {
    if (within != nullptr)
      while (i < obj->arity &&
             (obj->children[i]->cpuset == nullptr ||
              !hwloc_bitmap_intersects(obj->children[i]->cpuset, within)))
        ++i;
    return i;
  };

  depthqueues[container->depth].emplace(container, nextChild(container, 0));

  do
  {
    auto & thisqueue = depthqueues.begin()->second;

    // Loop through the current depth level, pushing children into queues for their depth level.
    do
    {
      auto entry = thisqueue.front();
      thisqueue.pop();

      hwloc_obj_t obj = entry.first;
      unsigned int childindex = entry.second;

      if (obj->type == HWLOC_OBJ_PU)
      {
        // Add this PU to the list.
        pu_list.push_back(obj);

        // Not just an optimization, the algorithm is pointless without this check and return.
        if (pu_list.size() == numranks)
          return pu_list;
      }

      if (childindex < obj->arity)
      {
        // Push one child at a time into its queue.
        hwloc_obj_t child = obj->children[childindex];
        depthqueues[obj->depth].emplace(child, nextChild(child, 0));
        childindex = nextChild(obj, childindex + 1);

        // If this node has more children, re-add it to the end of the current queue.
        if (childindex < obj->arity)
          thisqueue.emplace(obj, childindex);
      }
    }
    while (!thisqueue.empty());

    // Proceed to the next depth level.
    depthqueues.erase(depthqueues.begin());
  }
  while (!depthqueues.empty());

  return pu_list;
}

// The cores that hold the CPUs in `set`. A core counts once however many of
// its hardware threads `set` holds, even one. Without core objects in the
// topology, the CPUs themselves are counted.
static int coresCovering(hwloc_const_cpuset_t set)
{
  int cores = 0;
  for (hwloc_obj_t core = hwloc_get_next_obj_covering_cpuset_by_type(topology, set, HWLOC_OBJ_CORE, nullptr);
       core != nullptr;
       core = hwloc_get_next_obj_covering_cpuset_by_type(topology, set, HWLOC_OBJ_CORE, core))
    ++cores;
  return cores > 0 ? cores : hwloc_bitmap_weight(set);
}

// Counts logical nodes (processes) sharing this process's physical node, and this
// process's rank among them (ordered by node index). Every physical node is treated
// as running only worker PEs, since reconverse has no separate communication thread.
//
// This relies on CmiPhysicalNodeID(), which treats each process as its own
// physical node until CmiInitCPUTopology() has gathered which processes share
// a host; CmiInitCPUAffinity runs that gather before auto affinity.
static void getMyRankAndCountOnPhysicalNode(int *node_rank, int *nodes_on_host)
{
  const int mynode = CmiMyNode();
  const int myphysnode = CmiPhysicalNodeID(CmiMyPe());

  *node_rank = 0;
  *nodes_on_host = 0;
  for (int n = 0; n < CmiNumNodes(); n++)
  {
    if (CmiPhysicalNodeID(CmiNodeFirst(n)) == myphysnode)
    {
      if (n < mynode) ++*node_rank;
      ++*nodes_on_host;
    }
  }
}

// Automatically binds this worker PE to a PU, spreading PEs across the machine's
// sockets/cores/PUs so that no two PEs share a PU unless oversubscribed. Ported from
// Converse's cpuAffinityRecvHandler, but simplified: reconverse has no dedicated
// communication thread, so only worker PEs are considered here, and the physical-node
// grouping already computed by CmiPhysicalNodeID()/CmiPhysicalRank() is reused instead
// of re-deriving it from IP addresses.
static int set_auto_affinity(void)
{
  // Filter out packages with null cpusets, caused by system resource management.
  const int total_package_count = hwloc_get_nbobjs_by_type(topology, HWLOC_OBJ_PACKAGE);
  std::vector<hwloc_obj_t> packages;
  packages.reserve(total_package_count);
  for (int i = 0; i < total_package_count; i++)
  {
    hwloc_obj_t obj = hwloc_get_obj_by_type(topology, HWLOC_OBJ_PACKAGE, i);
    if (hwloc_get_nbobjs_inside_cpuset_by_type(topology, obj->cpuset, HWLOC_OBJ_PU) > 0)
      packages.emplace_back(obj);
  }
  const int package_count = packages.size();

  int node_rank, nodes_on_host;
  getMyRankAndCountOnPhysicalNode(&node_rank, &nodes_on_host);

  hwloc_obj_t obj;
  int numranks, myrank;
  hwloc_const_cpuset_t within = nullptr;

  // The PEs of a process go within the CPUs it was started on when a
  // launcher bound it to some of the host's CPUs (reconverse#347), and those
  // CPUs are on enough cores for its PEs. Processes on this host started on
  // the same CPUs divide them, as processes divide a package below: srun
  // --cpu-bind=sockets, Open MPI's socket binding of more than two processes,
  // and taskset or numactl around a launcher all bind several processes
  // alike. Without the topology gather, the group is this process alone.
  //
  // When the group has more PEs than the mask has cores, following the mask
  // would put two PEs on one core, so they are placed as for a process that
  // is not bound. Cores, not CPUs: Open MPI's default core binding of two
  // processes or fewer binds a process to one core, which is two CPUs on a
  // host with two hardware threads per core, and its PEs would then share
  // that core. A library that binds the main thread before ConverseInit (an
  // OpenMP runtime with OMP_PROC_BIND, MPI_Init on a network that binds)
  // leads here as well. So the PEs of a group do not share a core unless
  // they would have without the mask; +pemap puts PEs on the hardware threads
  // of a core. Processes started on different threads of one core (mpirun
  // --bind-to hwthread) are different groups, though, and their PEs share
  // that core, as the launcher asked. Every process of a group comes to the
  // same decision.
  bool use_start_binding = false;
  int group_first = 0, group_pes = 0;
  if (start_binding != nullptr)
  {
    const int mygroup = CmiStartBindingGroup(CmiMyNode());
    const int mynode = CmiMyNode();
    int processes = 0;
    for (int n = 0; n < CmiNumNodes(); n++)
    {
      if (n != mynode && (mygroup < 0 || CmiStartBindingGroup(n) != mygroup))
        continue;
      if (n < mynode) group_first += CmiNodeSize(n);
      group_pes += CmiNodeSize(n);
      ++processes;
    }

    const int cores = coresCovering(start_binding);
    use_start_binding = group_pes <= cores;

    // One line for the run, about process 0 and the processes started on
    // the same CPUs; +showcpuaffinity shows where every PE went.
    if (CmiMyPe() == 0)
    {
      const std::string cpus = bitmapString(start_binding, true);
      const char *str = cpus.c_str();
      if (use_start_binding && processes == 1)
        CmiPrintf("Reconverse> +setcpuaffinity: process 0 was started on CPUs %s (%d core(s)), and "
                  "its PEs are placed within them\n",
                  str, cores);
      else if (use_start_binding)
        CmiPrintf("Reconverse> +setcpuaffinity: process 0 and %d other process(es) on its host were "
                  "started on CPUs %s (%d core(s)), and their PEs are placed within them\n",
                  processes - 1, str, cores);
      else if (processes == 1)
        CmiPrintf("Reconverse> +setcpuaffinity: process 0 has %d PEs but was started on %d core(s) "
                  "(CPUs %s), so its PEs are placed as if it were not bound. (Open MPI's mpirun "
                  "binds each process to one core when it starts two or fewer; OMP_PROC_BIND binds "
                  "the main thread; +pemap places PEs on given CPUs.)\n",
                  group_pes, cores, str);
      else
        CmiPrintf("Reconverse> +setcpuaffinity: process 0 and %d other process(es) on its host were "
                  "started on the same %d core(s) (CPUs %s), fewer than their %d PEs, so their PEs "
                  "are placed as if they were not bound. (+pemap places PEs on given CPUs.)\n",
                  processes - 1, cores, str, group_pes);
    }
  }

  if (use_start_binding)
  {
    obj = hwloc_get_root_obj(topology);
    within = start_binding;
    numranks = group_pes;
    myrank = group_first + CmiMyRank();
  }
  else if (nodes_on_host > 1 && package_count > 1)
  {
    // If multiple processes are running on a machine with multiple packages, divide the
    // packages among the processes, and bind each process to its package.
    const int mypackage = node_rank % package_count;
    const int myphysnode = CmiPhysicalNodeID(CmiMyPe());
    const int mynode = CmiMyNode();

    // Count the number of PEs across all logical nodes on this host that share a
    // package (can exceed package_count when nodes_on_host > package_count).
    int my_first_pe_rank_on_package = 0;
    int pes_on_package = 0;
    int rank_on_host = 0;
    for (int n = 0; n < CmiNumNodes(); n++)
    {
      if (CmiPhysicalNodeID(CmiNodeFirst(n)) != myphysnode) continue;
      if (rank_on_host % package_count == mypackage)
      {
        if (n == mynode)
          my_first_pe_rank_on_package = pes_on_package;
        pes_on_package += CmiNodeSize(n);
      }
      ++rank_on_host;
    }

    obj = packages[mypackage];
    numranks = pes_on_package;
    myrank = my_first_pe_rank_on_package + CmiMyRank();

    // Set the process binding to be safe.
    if (CmiMyRank() == 0)
      set_process_affinity(obj->cpuset);

    // Ensure no thread sets affinity before the process call, or else the thread call will be overwritten.
    CmiNodeBarrier();
  }
  else
  {
    // Otherwise spread out among the entire machine.
    obj = hwloc_get_root_obj(topology);
    numranks = CmiNumPesOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()));
    myrank = CmiPhysicalRank(CmiMyPe());
  }

  std::vector<hwloc_obj_t> pu_list = getPUListForAutoAffinity(obj, numranks, within);

  if (pu_list.size() == 0)
    CmiAbort("CmiInitCPUAffinity: no PUs available for auto affinity!");

  std::sort(pu_list.begin(), pu_list.end(),
            [](hwloc_obj_t a, hwloc_obj_t b) -> bool { return a->logical_index < b->logical_index; });

  const int pu = pu_list[myrank % pu_list.size()]->logical_index;

  if (CmiSetCPUAffinityLogical(pu) == -1) CmiAbort("CmiSetCPUAffinityLogical failed!");

  return pu;
}

#if defined(CPU_OR)
// Binds this PE by the pemap, or without one (+setcpuaffinity) spreads the
// host's PEs across its sockets, cores and PUs. Uses the PE's number.
static void bindPe(char *pemap, int logical, int show) {
  int pu;
  if (pemap != NULL) {
    pu = search_pemap(pemap, CmiMyPeGlobal());
    if (logical) {
      if (CmiSetCPUAffinityLogical(pu) == -1) CmiAbort("CmiSetCPUAffinityLogical failed");
    }
    else {
      if (CmiSetCPUAffinity(pu) == -1) CmiAbort("CmiSetCPUAffinity failed!");
    }
  }
  else {
    pu = set_auto_affinity();
    logical = 1;
  }
  if (show)
    CmiPrintf("Charm++> set PE %d on node %d to PU %c#%d\n", CmiMyPe(), CmiMyNode(),
              logical ? 'L' : 'P', pu);
}
#endif

#if CMK_SHRINK_EXPAND
// The +pemap of a process that is to join, empty if none; it has no PE number
// of the job yet. One PE per process.
static struct {
  std::string pemap;
  int logical, show;
} joinBinding;

void CmiRescaleBindJoined(void) {
#if defined(CPU_OR)
  if (!joinBinding.pemap.empty())
    bindPe(&joinBinding.pemap[0], joinBinding.logical, joinBinding.show);
#endif
  joinBinding.pemap.clear();
}
#endif

void CmiInitCPUAffinity(char **argv) {
    #if defined(CPU_OR)
    // check for flags
    int affinity_flag = CmiGetArgFlagDesc(argv,"+setcpuaffinity", "set cpu affinity");
    // Not without the flag, nor depending on +pemap, which a process that joins
    // a job has of its own: the call registers handlers.
    const bool needsTopology = affinity_flag;
    int pemap_logical_flag = 0;
    int show_affinity_flag = 0;
    char *pemap = NULL;
    // 0 if OS-assigned, 1 if logical hwloc assigned
    // for now, stick with os-assigned only
    // also no commap, we have no commthreads
    CmiGetArgStringDesc(argv, "+pemap", &pemap, "define pe to core mapping");
    if (pemap!=NULL) affinity_flag = 1;
    if (pemap != NULL) pemap_logical_flag = check_logical_indices(&pemap);
    show_affinity_flag = CmiGetArgFlagDesc(argv,"+showcpuaffinity", "print cpu affinity");
    CmiAssignOnce(&cpuPhyNodeAffinityRecvHandlerIdx, CmiRegisterHandler((CmiHandler)cpuPhyNodeAffinityRecvHandler));
    // A survivor pass keeps the first pass's binding. It calls
    // CmiInitCPUTopology only if the first pass called it here. See
    // doc/internals/rescale.md, "Topology on a survivor pass".
    // Every PE of the process may write it.
    static std::atomic<bool> gatheredTopology{false};
    if (_Cmi_rescalePass > 0) {
      if (gatheredTopology.load(std::memory_order_relaxed))
        CmiInitCPUTopology(argv);
      if (show_affinity_flag && CmiMyPe() == 0)
        CmiPrintf("Reconverse> Rescale %d: cpu affinity kept from the first "
                  "pass\n", _Cmi_rescalePass);
      CmiNodeAllBarrier();
      return;
    }
    // setting default affinity (always needed, not the same as setting cpu affinity)
    int done = 0;
    CmiNodeAllBarrier();
    /* must bind the rank 0 which is the main thread first */
    /* binding the main thread seems to change binding for all threads */
    if (CmiMyRank() == 0) {
        done = set_default_affinity();
    }
    CmiNodeAllBarrier();
    if (CmiMyRank() != 0) {
      done = set_default_affinity();
    }
    if (done) {
      if (show_affinity_flag) CmiPrintCPUAffinity();
      return;
    }
    if (CmiMyRank() ==0) {
     aff_is_set = affinity_flag;
     CPU_ZERO(&core_usage);
  }
    //set cmi affinity
    if (!affinity_flag) {
      if (show_affinity_flag && CmiMyPe() == 0) CmiPrintCPUAffinity();
      if (CmiMyPe() == 0) CmiPrintf("Charm++> cpu affinity NOT enabled.\n");
      return;
    }
    if (CmiMyPe() == 0) {
     CmiPrintf("Charm++> cpu affinity enabled. \n");
     if (pemap!=NULL)
       CmiPrintf("Charm++> cpuaffinity PE-core map (%s): %s\n",
           pemap_logical_flag ? "logical indices" : "OS indices", pemap);
    }
    if (needsTopology) {
      CmiInitCPUTopology(argv);
      gatheredTopology.store(true, std::memory_order_relaxed);
    }
#if CMK_SHRINK_EXPAND
    if (CmiRescaleJoining()) {
      if (pemap != NULL)
        joinBinding = {pemap, pemap_logical_flag, show_affinity_flag};
      else
        CmiError("Reconverse> +newcomer: the job's +setcpuaffinity does not bind "
                 "this process, which runs unbound (its own +pemap binds it)\n");
      CmiNodeAllBarrier();
      return;
    }
#endif
    bindPe(pemap, pemap_logical_flag, show_affinity_flag);
    #else
    // hwloc is present, so this is the affinity-enabled build, but the binding
    // above needs cpu_set_t and the CPU_* macros, which are glibc's; on macOS
    // and other platforms without them the whole body compiles away. Consume
    // the flags anyway. Every one of them is removed from argv by a build that
    // can bind, and a caller that sees them survive reports them as
    // unrecognized -- Charm++'s init.C warns "+setcpuaffinity is a command line
    // argument beginning with a '+' but was not parsed by the RTS", which says
    // nothing about the real cause. Same contract as the no-hwloc
    // CmiInitCPUAffinity at the bottom of this file, different reason.
    char *pemap = NULL;
    int affinity_flag =
        CmiGetArgFlagDesc(argv, "+setcpuaffinity", "set cpu affinity");
    CmiGetArgStringDesc(argv, "+pemap", &pemap, "define pe to core mapping");
    int show_affinity_flag =
        CmiGetArgFlagDesc(argv, "+showcpuaffinity", "print cpu affinity");

    if (CmiMyPe() == 0) {
      if (affinity_flag)
        CmiPrintf("Reconverse> +setcpuaffinity disabled: this platform has no "
                  "cpu_set_t/CPU_* affinity macros.\n");
      if (pemap != NULL)
        CmiPrintf("Reconverse> +pemap disabled: this platform has no "
                  "cpu_set_t/CPU_* affinity macros.\n");
      if (show_affinity_flag)
        CmiPrintf("Reconverse> +showcpuaffinity disabled: this platform has no "
                  "cpu_set_t/CPU_* affinity macros.\n");
    }
    #endif
    CmiNodeAllBarrier();
}

int CmiSetCPUAffinityLogical(int mycore)
{
  int core = mycore;
  if (core < 0) {
    core = CmiHwlocTopologyLocal.num_pus + core;
  }
  if (core < 0) {
    CmiError("Error: Invalid parameter to CmiSetCPUAffinityLogical: %d\n", mycore);
    CmiAbort("CmiSetCPUAffinityLogical failed!");
  }

  int thread_unitcount = hwloc_get_nbobjs_by_type(topology, HWLOC_OBJ_PU);
  int thread_assignment = core % thread_unitcount;

  hwloc_obj_t thread_obj = hwloc_get_obj_by_type(topology, HWLOC_OBJ_PU, thread_assignment);

  int result = -1;

  if (thread_obj != nullptr)
  {
    result = set_thread_affinity(thread_obj->cpuset);
    //CpvAccess(myCPUAffToCore) = thread_obj->os_index;
  }

  if (result == -1)
    CmiError("Error: CmiSetCPUAffinityLogical failed to bind PE #%d to PU L#%d.\n", CmiMyPe(), mycore);

  return result;
}

// Uses PU indices assigned by the OS
int CmiSetCPUAffinity(int mycore) {
  #if defined(CPU_OR)
  int core = mycore;
  if (core < 0) {
    printf("Error with core number");
    CmiAbort("CmiSetCPUAffinity failed!");
  }
  /*
    if (core < 0) {
      core = CmiNumCores() + core;
    }
    if (core < 0) {
      CmiError("Error: Invalid parameter to CmiSetCPUAffinity: %d\n", mycore);
      CmiAbort("CmiSetCPUAffinity failed!");
    }
  */
  //  CpvAccess(myCPUAffToCore) = core;

  hwloc_obj_t thread_obj = hwloc_get_pu_obj_by_os_index(topology, core);

  int result = -1;

  if (thread_obj != nullptr)
    result = set_thread_affinity(thread_obj->cpuset);

  if (result == -1)
    printf("Error: CmiSetCPUAffinity failed to bind PE #%d to PU P#%d.\n",
           CmiMyPe(), mycore);

  return result;
  #else
  return -1;
  #endif
}

void CmiCheckAffinity(void)
{
  #if defined(CPU_OR)
  if (!CmiCpuTopologyEnabled()) return;  // only works if cpu topology enabled

  if (CmiNumPes() == 1)
    return;

  if (CmiMyPe() == 0)
  {
    // wait for every PE affinity from my physical node (for now only done on phy node 0)

    cpu_set_t my_aff;
    if (get_affinity(&my_aff) == -1) CmiAbort("get_affinity failed\n");
    CPU_OR(&core_usage, &core_usage, &my_aff); // add my affinity (pe0)

    // Only wait if another PE on this physical node will actually send.
    // cpuPhyAffCheckDone is set only in cpuPhyNodeAffinityRecvHandler, and
    // the senders below are exactly the PEs with CmiPhysicalNodeID(pe) == 0,
    // so with a single PE on physical node 0 there is no sender and this
    // wait never completes.
    if (CmiNumPesOnPhysicalNode(0) > 1)
      cpuAffSyncWait(cpuPhyAffCheckDone);

  }
  else if (CmiPhysicalNodeID(CmiMyPe()) == 0)
  {
    // send my affinity to first PE on physical node (only done on phy node 0 for now)
    affMsg *m = (affMsg*)CmiAlloc(sizeof(affMsg));
    CmiSetHandler((char *)m, cpuPhyNodeAffinityRecvHandlerIdx);
    if (get_affinity(&m->affinity) == -1) { // put my affinity in msg
      CmiFree(m);
      CmiAbort("get_affinity failed\n");
    }
    CmiSyncSendAndFree(0, sizeof(affMsg), (void *)m);

    CsdSchedulePoll();
  }

  CmiBarrier();

  if (CmiMyPe() == 0)
  {
    // NOTE this test is simple and may not detect every possible case of
    // oversubscription
    const int N = CmiNumPesOnPhysicalNode(0);
    if (CPU_COUNT(&core_usage) < N) {
      // TODO suggest command line arguments?
      if (!aff_is_set) {
        CmiAbort("Multiple PEs assigned to same core. Set affinity "
        "options to correct or lower the number of threads, or pass +setcpuaffinity to ignore.\n");
      } else {
        CmiPrintf("WARNING: Multiple PEs assigned to same core, recommend "
        "adjusting processor affinity or passing +CmiSleepOnIdle to reduce "
        "interference.\n");
      }
    }
  }
  #endif
}

#else
// RECONVERSE_ENABLE_CPU_AFFINITY is not set, so there is no hwloc to bind with
// and no affinity to report. The flags must still be consumed: every one of
// them is removed from argv by the enabled build, and a caller that sees them
// survive reports them as unrecognized. Charm++'s init.C does exactly that,
// warning "+setcpuaffinity is a command line argument beginning with a '+' but
// was not parsed by the RTS" -- which says nothing about the real cause, that
// this build has no hwloc. So parse them here too and say what actually
// happened, mirroring the unsupported-platform CmiInitCPUAffinity in
// Charm++'s src/conv-core/cpuaffinity.C.
void CmiInitCPUAffinity(char **argv) {
  char *pemap = NULL;
  int affinity_flag =
      CmiGetArgFlagDesc(argv, "+setcpuaffinity", "set cpu affinity");
  CmiGetArgStringDesc(argv, "+pemap", &pemap, "define pe to core mapping");
  int show_affinity_flag =
      CmiGetArgFlagDesc(argv, "+showcpuaffinity", "print cpu affinity");

  if (CmiMyPe() != 0)
    return;
  // A run that asks for binding must not go on unbound.
  if (affinity_flag || pemap != NULL)
    CmiAbort("%s was given, but this build cannot bind threads: it was "
             "configured without hwloc. Was the hwloc module loaded (or hwloc "
             "installed) when it was configured? Rebuild with hwloc available "
             "(configure reports RECONVERSE_ENABLE_CPU_AFFINITY), or run "
             "without +setcpuaffinity and +pemap.",
             affinity_flag ? "+setcpuaffinity" : "+pemap");
  if (show_affinity_flag)
    CmiPrintf("Reconverse> +showcpuaffinity disabled: this build has no hwloc "
              "(configure with RECONVERSE_ENABLE_CPU_AFFINITY=ON).\n");
}

void CmiCheckAffinity(void) {}

#if CMK_SHRINK_EXPAND
void CmiRescaleBindJoined(void) {}
#endif

// Without hwloc there is no binding to read; every process counts as unbound.
unsigned int CmiStartBindingFingerprint(void) { return 0; }

// Declared unconditionally in converse.h too. Binding is unsupported without
// hwloc, which the -1 says, as in classic Converse's unsupported platforms.
int CmiSetCPUAffinity(int core) { return -1; }
int CmiSetCPUAffinityLogical(int core) { return -1; }
int CmiPrintCPUAffinity(void) {
  CmiPrintf("Warning: CmiPrintCPUAffinity not supported: this build has no "
            "hwloc.\n");
  return -1;
}

// Declared unconditionally in converse.h, so it needs a definition here too:
// without one, any program calling it fails to link in a build with no hwloc
// (tests/physical_nodes did). hwloc is what reports the machine-wide PU count,
// so fall back to the concurrency this process can see, which is all the
// standard library offers. That is a best-effort answer, and it can differ from
// the enabled build's: inside a cpuset it reflects the cpuset rather than the
// machine. Never report 0, since callers use this as a divisor and a count.
int CmiNumCores(void) {
  unsigned int n = std::thread::hardware_concurrency();
  return (n == 0) ? 1 : (int)n;
}

#endif

int CmiOnCore(void)
{
  printf("WARNING: CmiOnCore IS NOT SUPPORTED ON THIS PLATFORM\n");
  return -1;
}
