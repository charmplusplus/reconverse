// The registrations of device buffers that CmiSetRdmaBufferInfo keeps
// (doc/internals/rdma.md) let go of freed memory: a registration can keep the
// memory of a freed allocation in use, so a program that replaces its
// allocations, near the capacity of the device, runs out of memory if their
// entries stay. With the mock device operations.
//
//   100 entries  a miss checks them all: one allocation freed, and another
//                made and used, leaves no entry of the freed one, wherever
//                it stands
//   300 entries  more than one miss checks (kChecks): three freed, and three
//                others made and used, leave none of the three, since the
//                misses check the entries in turn
//
// Registrations only, no transfer; both processes do the same.
//
// Usage: <launcher> -n 2 ./rdma_device_reg_cache_freed +pe 2
#include "conv-rdma.h"
#include "conv-region.h"
#include <converse.h>
#include <vector>

static const int kChecks = 128; // kDeviceRegChecks in src/conv-rdma.cpp
static const CmiDeviceOps *ops;
static std::vector<char *> bufs;
static int made = 0;

// Allocates a buffer and registers and releases it, as a transfer does. Every
// size is new, so the mock does not give out a freed block again: only the
// check on a miss can drop the freed one's entry.
static char *newBuffer() {
  int bytes = 1024 + 16 * made++;
  char *p = (char *)ops->allocDevice(bytes, 0);
  CmiNcpyBuffer b(p, bytes, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
  b.deregisterMem();
  return p;
}

// Replaces each buffer once, `together` at a time, spread over the list.
static void replaceAll(int entries, int together) {
  while ((int)bufs.size() < entries) bufs.push_back(newBuffer());
  const int stride = entries / together;
  for (int first = 0; first < stride; first++) {
    for (int k = 0; k < together; k++) ops->freeDevice(bufs[first + k * stride]);
    for (int k = 0; k < together; k++) bufs[first + k * stride] = newBuffer();
    if (CmiDeviceRegistrationsMade() != made)
      CmiAbort("rdma_device_reg_cache_freed: process %d: %ld registrations "
               "made, expected %d\n", CmiMyNode(),
               CmiDeviceRegistrationsMade(), made);
    if (CmiDeviceRegistrationsHeld() != entries)
      CmiAbort("rdma_device_reg_cache_freed: process %d, %d entries, buffer "
               "%d: %ld registrations are held after %d freed buffers were "
               "replaced, expected %d\n", CmiMyNode(), entries, first,
               CmiDeviceRegistrationsHeld(), together, entries);
  }
}

static void mymain(int argc, char **argv) {
  // One process does not start the network, and registers nothing.
  if (CmiNumNodes() != 2 || CmiMyNodeSize() != 1)
    CmiAbort("rdma_device_reg_cache_freed: needs 2 processes of 1 PE each\n");
  ops = CmiDeviceOpsMock();
  CmiRegionSetDeviceOps(ops);
  static_assert(100 <= kChecks && 300 > 2 * kChecks && 300 <= 3 * kChecks,
                "one miss checks 100 entries, and three check 300");
  replaceAll(100, 1);
  replaceAll(300, 3);
  CmiBarrier();
  if (CmiMyPe() == 0) {
    CmiPrintf("rdma_device_reg_cache_freed: %d buffers PASS\n", made);
    CmiExit(0);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
