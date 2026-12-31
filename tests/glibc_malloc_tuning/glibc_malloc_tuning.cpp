// The glibc malloc tuning in effect: PE 0 allocates a 16 MB block. With an
// mmap threshold of 128 KB (glibc's default, raised only by the free of a
// larger mmapped block) and no room for it at the top of the heap, the block
// is mmapped; under the tuned threshold (32 MB) it comes from the heap.
// "-expect heap" or "-expect mmap" says which the run should see.
// The result goes out with printf, so that a run with ++quiet shows it.
#include "converse.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>

static const char *expected = "heap";

static int mmappedBlocks() {
#if __GLIBC_PREREQ(2, 33)
  return (int)mallinfo2().hblks;
#else
  return mallinfo().hblks;
#endif
}

// The block escapes through a volatile pointer, so the malloc is kept.
static char *volatile blockPtr;

static void mymain(int argc, char **argv) {
  if (CmiMyPe() == 0) {
    const int before = mmappedBlocks();
    blockPtr = (char *)malloc(16 << 20);
    const char *seen = mmappedBlocks() > before ? "mmap" : "heap";
    free(blockPtr);
    if (strcmp(seen, expected) != 0) {
      printf("glibc_malloc_tuning: FAIL: 16 MB block from %s, expected %s\n",
             seen, expected);
      fflush(stdout);
      CmiAbort("glibc_malloc_tuning: unexpected allocation");
    }
    printf("glibc_malloc_tuning: 16 MB block from %s: PASS\n", seen);
    fflush(stdout);
  }
  CsdExitScheduler();
}

int main(int argc, char **argv) {
  for (int i = 1; i + 1 < argc; i++)
    if (strcmp(argv[i], "-expect") == 0)
      expected = argv[i + 1];
  ConverseInit(argc, argv, mymain);
  return 0;
}
