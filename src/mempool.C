
/** 

Memory pool implementation. It is used in two places-
1 - For UGNI management of pinned memory
2 - Isomalloc allocation

Memory is allocated in terms of blocks from the OS and the user
is given back memory after rounding to nearest power of 2.

Written by Yanhua Sun 08-27-2011
Generalized by Gengbin Zheng  10/5/2011
Heavily modified by Nikhil Jain 11/28/2011
*/

#define MEMPOOL_DEBUG 0
#if MEMPOOL_DEBUG
#define DEBUG_PRINT(...) CmiPrintf(__VA_ARGS__)
#else
#define DEBUG_PRINT(...)
#endif

#include "converse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if CMK_HAS_MALLOC_H
#include <malloc.h>
#endif

#if CMK_C_INLINE
#define INLINE_KEYWORD inline static
#else
#define INLINE_KEYWORD static
#endif

#include "mempool.h"
// const, so it lives in read-only data. As a writable global it shared a
// cache line with CthThreadInit's serialno (a fetch_add on every CthCreate),
// and which_pow2() reads it on every mempool CmiAlloc/CmiFree.
static const int cutOffPoints[] = {64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768,
                      65536, 131072, 262144, 524288, 1048576, 2097152, 4194304,
                      8388608, 16777216, 33554432, 67108864, 134217728,
                      268435456, 536870912, 1073741824};

INLINE_KEYWORD int which_pow2(size_t size)
{
  int i;
  for (i = 0; i <= cutOffNum; i++)
  {
    if (size <= cutOffPoints[i])
    {
      return i;
    }
  }
  return i;
}

//method to initialize the freelists of a newly allocated block
INLINE_KEYWORD void fillblock(mempool_type* mptr, block_header* block_head, size_t pool_size, int expansion)
{
  for (int i = 0; i < cutOffNum; i++)
  {
    block_head->freelists[i] = 0;
  }

  void* pool = block_head;
  size_t taken = expansion ? MEMPOOL_BLOCK_SLOTS_OFFSET : MEMPOOL_POOL_SLOTS_OFFSET;
  size_t left = pool_size - taken;
  size_t loc = (char*)pool + taken - (char*)mptr;
  int power = which_pow2(left);
  if (power <= cutOffNum)
  {
    if (left < cutOffPoints[power])
    {
      power--;
    }
  }

  if (power >= cutOffNum)
  {
    CmiAbort(
        "Mempool-should never reach here for filling blocks when doing \
    small allocations. Please report the bug to Charm++ developers.\n");
  }

  DEBUG_PRINT("Left is %d, Max power obtained is %d\n", left, power);

  for (int i = power; i >= 0; i--)
  {
    if (left >= cutOffPoints[i])
    {
      block_head->freelists[i] = loc;
      loc += cutOffPoints[i];
      left -= cutOffPoints[i];
    }
  }

  slot_header* head;
  size_t prev = 0;
  for (int i = power; i >= 0; i--)
  {
    if (block_head->freelists[i])
    {
      head = (slot_header*)((char*)mptr + block_head->freelists[i]);
      head->size = cutOffPoints[i];
      head->power = i;
      head->status = 1;
      head->block_ptr = block_head;
      head->prev = head->next = 0;
      head->gprev = prev;
      if (i != power)
      {
        ((slot_header*)((char*)mptr + prev))->gnext = block_head->freelists[i];
      }
      DEBUG_PRINT("Pow %d size %ld addr %p offset %ld block_head->freelists[i]=%p\n", head->power, head->size, head, head- (slot_header*)((char *)mptr), block_head->freelists[i]);
      prev = block_head->freelists[i];
    }
  }
  head->gnext = 0;
}

//method to check if a request can be met by this block
//if yes, alter the block free list appropiately
int checkblock(mempool_type* mptr, block_header* current, int power)
{
  slot_header* head_free = current->freelists[power] ? (slot_header*)((char*)mptr + current->freelists[power]) : NULL;

  //if the freelist of required size is empty, check if free
  //list of some larger size is non-empty and break a slot from it
  int powiter = power + 1;
  while (head_free == NULL && powiter < cutOffNum)
  {
    if (current->freelists[powiter])
    {
      slot_header* head_move = (slot_header*)((char*)mptr + current->freelists[powiter]);
      size_t gnext = head_move->gnext;
      size_t loc = current->freelists[powiter];
      current->freelists[powiter] = head_move->next;
      current->freelists[power] = loc;
      //we get 2 entries for smallest size required
      loc = loc + cutOffPoints[power];
      for (int i = power + 1; i < powiter; i++)
      {
        loc = loc + cutOffPoints[i - 1];
        current->freelists[i] = loc;
      }

      head_move->size = cutOffPoints[power];
      head_move->power = power;
      size_t prev = current->freelists[power];
      head_move->next = prev + cutOffPoints[power];
      slot_header* head = (slot_header*)((char*)head_move + cutOffPoints[power]);
      for (int i = power; i < powiter; i++)
      {
        if (i != power)
        {
          head = (slot_header*)((char*)head + cutOffPoints[i - 1]);
        }
        head->size = cutOffPoints[i];
        head->power = i;
        head->status = 1;
        head->block_ptr = current;
        head->prev = head->next = 0;
        head->gprev = prev;
        ((slot_header*)((char*)mptr + prev))->gnext = (char*)head - (char*)mptr;
        if (i != power)
        {
          prev = prev + cutOffPoints[i - 1];
        }
        else
        {
          prev = prev + cutOffPoints[i];
        }
      }
      ((slot_header*)((char*)head_move + cutOffPoints[power]))->prev =
          current->freelists[power];
      head->gnext = gnext;
      if (gnext != 0)
      {
        ((slot_header*)((char*)mptr + gnext))->gprev = prev;
      }
      if (current->freelists[powiter])
      {
        slot_header* head_next = (slot_header*)((char*)mptr + current->freelists[powiter]);
        head_next->prev = 0;
      }
      head_free = (slot_header*)((char*)mptr + current->freelists[power]);
    }
    powiter++;
  }

  return head_free != NULL;
}

void removeblocks(mempool_type* mptr)
{
  if (mptr == NULL) return;
  mempool_freeblock freefn = mptr->freeblockfn;
  block_header* tail = (block_header*)((char*)mptr + mptr->block_tail);
  block_header* prev = &(mptr->block_head);
  block_header* current = prev->block_next ? (block_header*)((char*)mptr + prev->block_next) : NULL;

  while (current != NULL)
  {
    if (current->used <= 0)
    {
      block_header* tofree = current;
      current = current->block_next ? (block_header*)((char*)mptr + current->block_next) : NULL;
      if (tail == tofree)
      {
        mptr->block_tail = tofree->block_prev;
      }
      prev->block_next = tofree->block_next;
      if (current != NULL)
      {
        current->block_prev = tofree->block_prev;
      }
      mptr->size -= tofree->size;
      freefn(tofree, tofree->mem_hndl);
      if (mptr->size < mptr->limit) return;
    }
    else
    {
      prev = current;
      current = current->block_next ? (block_header*)((char*)mptr + current->block_next) : NULL;
    }
  }
}


/** initialize mempool */
mempool_type* mempool_init(size_t pool_size, mempool_newblockfn allocfn, mempool_freeblock freefn, size_t limit)
{
  int power = which_pow2(pool_size);
  if (power > cutOffNum)
  {
    pool_size = 1 * 1024 * 1024;
  }

  mem_handle_t mem_hndl;
  void* pool = allocfn(&pool_size, &mem_hndl, 0);
  mempool_type* mptr = (mempool_type*)pool;
  mptr->newblockfn = allocfn;
  mptr->freeblockfn = freefn;
  mptr->block_tail = 0;
  mptr->limit = limit;
  mptr->size = pool_size;
  mptr->mempoolLock = CmiCreateLock();
  mptr->remote_free = NULL;
  mptr->block_head.mptr = (struct mempool_type*)pool;
  mptr->block_head.mem_hndl = mem_hndl;
  mptr->block_head.size = pool_size;
  mptr->block_head.used = 0;
  mptr->block_head.block_prev = 0;
  mptr->block_head.block_next = 0;
  fillblock(mptr, &mptr->block_head, pool_size, 0);
  mptr->large_blocks = 0;
  DEBUG_PRINT("Initialized pool of size %zd\n", pool_size);
  return mptr;
}

void mempool_destroy(mempool_type* mptr)
{
  if (mptr == NULL) return;
  mempool_freeblock freefn = mptr->freeblockfn;

  large_block_header* lcurr = (mptr->large_blocks) ? (large_block_header*)((char*)mptr + mptr->large_blocks) : NULL;
  while (lcurr != NULL)
  {
    large_block_header* ltofree = lcurr;
    lcurr = lcurr->block_next ? (large_block_header*)((char*)mptr + lcurr->block_next) : NULL;
    freefn(ltofree, ltofree->mem_hndl);
  }

  block_header* current = &(mptr->block_head);
  while (current != NULL)
  {
    block_header* tofree = current;
    current = current->block_next ? (block_header*)((char*)mptr + current->block_next) : NULL;
    freefn(tofree, tofree->mem_hndl);
  }
}

/** The pool a block belongs to */
mempool_type* mempool_owner(void* ptr_free)
{
  slot_header* to_free = (slot_header*)((char*)ptr_free - sizeof(used_header));
  return to_free->status == -1
             ? (mempool_type*)(((large_block_header*)(to_free->block_ptr))->mptr)
             : (mempool_type*)(((block_header*)(to_free->block_ptr))->mptr);
}

/* The remote_free stack's atomics. MSVC lacks the GCC builtins; its
   _Interlocked*Pointer intrinsics are full barriers, which covers the release
   on the push and the acquire on the take. */
#if CMI_MSVC
#include <intrin.h>
static inline void* remote_free_peek(mempool_type* mptr)
{
  return *(void* volatile*)&mptr->remote_free;
}
/* Pushes desired if the head is still *expected; otherwise *expected becomes
   the head seen */
static inline int remote_free_cas(mempool_type* mptr, void** expected, void* desired)
{
  void* seen = _InterlockedCompareExchangePointer(
      (void* volatile*)&mptr->remote_free, desired, *expected);
  if (seen == *expected)
    return 1;
  *expected = seen;
  return 0;
}
static inline void* remote_free_take(mempool_type* mptr)
{
  return _InterlockedExchangePointer((void* volatile*)&mptr->remote_free, NULL);
}
#else
static inline void* remote_free_peek(mempool_type* mptr)
{
  return __atomic_load_n(&mptr->remote_free, __ATOMIC_RELAXED);
}
static inline int remote_free_cas(mempool_type* mptr, void** expected, void* desired)
{
  return __atomic_compare_exchange_n(&mptr->remote_free, expected, desired, 1,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}
static inline void* remote_free_take(mempool_type* mptr)
{
  return __atomic_exchange_n(&mptr->remote_free, NULL, __ATOMIC_ACQUIRE);
}
#endif

/**
 * Free a block of another thread's pool without taking its lock: push it on
 * the pool's remote_free stack (one compare-and-swap). The owner takes the
 * whole stack (an exchange, so no ABA) and frees each block at its next
 * allocation or its next free of one of its own blocks, under the lock it
 * takes there anyway.
 */
void mempool_free_remote(mempool_type* mptr, void* ptr_free)
{
  void* head = remote_free_peek(mptr);
  do {
    *(void**)ptr_free = head;
  } while (!remote_free_cas(mptr, &head, ptr_free));
}

/** With the pool's lock held: free every block other threads handed back */
static void take_remote_frees(mempool_type* mptr)
{
  if (!remote_free_peek(mptr))
    return;
  void* p = remote_free_take(mptr);
  while (p) {
    void* next = *(void**)p;
    mempool_free(mptr, p);
    p = next;
  }
}

// append slot_header size before the real memory buffer
void* mempool_malloc(mempool_type* mptr, size_t size, int expand)
{
  size_t size_with_used_header = size + sizeof(used_header); // "bestfit"?
  int power = which_pow2(size_with_used_header); //closest power of cutoffpoint
  if (power >= cutOffNum)
  {
    // mempool_large_malloc acquires/releases the lock itself
    return mempool_large_malloc(mptr, size, expand);
  }

  CmiLock(mptr->mempoolLock);
  take_remote_frees(mptr);

  size_t bestfit_size = cutOffPoints[power];
  DEBUG_PRINT("Request size is %d, power value is %d, size is %d\n", size, power, bestfit_size);

  slot_header* head_free = NULL;
  block_header* current = &mptr->block_head;
  while (current != NULL)
  {
    if (checkblock(mptr, current, power))
    {
      head_free = current->freelists[power] ? (slot_header*)((char*)mptr + current->freelists[power]) : NULL;
      break;
    }
    else
    {
      current = current->block_next ? (block_header*)((char*)mptr + current->block_next) : NULL;
    }
  }

  //no space in current blocks, get a new one
  if (head_free == NULL)
  {
    if (!expand)
    {
      CmiUnlock(mptr->mempoolLock);
      return NULL;
    }

    DEBUG_PRINT("Expanding size %lld limit %lld\n", mptr->size, mptr->limit);
    //free blocks which are not being used
    if ((mptr->size > mptr->limit) && (mptr->limit > 0))
    {
      removeblocks(mptr);
    }

    block_header* tail = (block_header*)((char*)mptr + mptr->block_tail);
    size_t expand_size = bestfit_size + MEMPOOL_BLOCK_SLOTS_OFFSET;
    mem_handle_t mem_hndl;
    void* pool = mptr->newblockfn(&expand_size, &mem_hndl, expand);
    if (pool == NULL)
    {
      DEBUG_PRINT("Mempool-Did not get memory while expanding\n");
      CmiUnlock(mptr->mempoolLock);
      return NULL;
    }

    mptr->size += expand_size;
    current = (block_header*)pool;
    tail->block_next = ((char*)current - (char*)mptr);
    current->block_prev = mptr->block_tail;
    mptr->block_tail = tail->block_next;

    current->mptr = mptr;
    current->mem_hndl = mem_hndl;
    current->used = 0;
    current->size = expand_size;
    current->block_next = 0;

    fillblock(mptr, current, expand_size, 1);
    if (checkblock(mptr, current, power))
    {
      head_free = current->freelists[power] ? (slot_header*)((char*)mptr + current->freelists[power]) : NULL;
    }
    else
    {
      CmiAbort("Mempool-No free block after expansion, something is broken in mempool\n");
    }
  }

  if (head_free != NULL)
  {
    head_free->status = 0;
    current->freelists[power] = head_free->next;
    slot_header* head_next = current->freelists[power] ? (slot_header*)((char*)mptr + current->freelists[power]) : NULL;
    if (head_next != NULL)
    {
      head_next->prev = 0;
    }

    head_free->block_ptr = current;
    current->used += power;
    CmiUnlock(mptr->mempoolLock);
    DEBUG_PRINT("Malloc done\n");
    return (char*)head_free + sizeof(used_header);
  }

  CmiAbort("Mempool-Reached a location which it should never have reached\n");
}

void* mempool_large_malloc(mempool_type* mptr, size_t size, int expand)
{
  CmiLock(mptr->mempoolLock);
  take_remote_frees(mptr);

  size_t expand_size = size + sizeof(large_block_header) + sizeof(used_header);
  DEBUG_PRINT("Mempool-Large block allocation\n");
  mem_handle_t mem_hndl;
  void* pool = mptr->newblockfn(&expand_size, &mem_hndl, expand);

  if (pool == NULL)
  {
    DEBUG_PRINT("Mempool-Did not get memory while expanding\n");
    CmiUnlock(mptr->mempoolLock);
    return NULL;
  }

  large_block_header* current = (large_block_header*)pool;
  current->block_prev = current->block_next = 0;

  if (mptr->large_blocks != 0)
  {
    large_block_header* first_block = (large_block_header*)((char*)mptr + mptr->large_blocks);
    first_block->block_prev = ((char*)current - (char*)mptr);
    current->block_next = mptr->large_blocks;
  }
  mptr->large_blocks = ((char*)current - (char*)mptr);

  current->mptr = mptr;
  current->mem_hndl = mem_hndl;
  current->size = expand_size;
  mptr->size += expand_size;

  used_header* head_free = (used_header*)((char*)current + sizeof(large_block_header));
  head_free->block_ptr = (block_header*)current;
  head_free->size = expand_size - sizeof(large_block_header);
  head_free->status = -1;
  CmiUnlock(mptr->mempoolLock);
  DEBUG_PRINT("Large malloc done\n");
  return (char*)head_free + sizeof(used_header);
}

void mempool_free_thread(void* ptr_free)

{

  slot_header* to_free = (slot_header*)((char*)ptr_free - sizeof(used_header));
  mempool_type* mptr = to_free->status == -1
             ? (mempool_type*)(((large_block_header*)(to_free->block_ptr))->mptr)
             : (mempool_type*)(((block_header*)(to_free->block_ptr))->mptr);
  CmiLock(mptr->mempoolLock);
  // With +mempool_remote_free only the owner gets here (other threads push
  // on the stack instead), so a PE that frees but no longer allocates still
  // drains it. Without the flag the stack is always empty.
  take_remote_frees(mptr);
  mempool_free(mptr, ptr_free);
  CmiUnlock(mptr->mempoolLock);
}

void mempool_free(mempool_type* mptr, void* ptr_free)
{
  DEBUG_PRINT("Free request for %lld\n", ((char*)ptr_free - (char*)mptr - sizeof(used_header)));

  slot_header* to_free = (slot_header*)((char*)ptr_free - sizeof(used_header));

  if (to_free->status == -1)
  {
    large_block_header* largeblockhead = (large_block_header*)to_free->block_ptr;
    if (mptr->large_blocks == ((char*)largeblockhead - (char*)mptr))
    {
      mptr->large_blocks = largeblockhead->block_next;
    }
    else
    {
      large_block_header* temp = (large_block_header*)((char*)mptr + largeblockhead->block_prev);
      temp->block_next = largeblockhead->block_next;
    }
    if (largeblockhead->block_next != 0)
    {
      large_block_header* temp = (large_block_header*)((char*)mptr + largeblockhead->block_next);
      temp->block_prev = largeblockhead->block_prev;
    }
    mptr->size -= largeblockhead->size;
    mptr->freeblockfn(largeblockhead, largeblockhead->mem_hndl);
    DEBUG_PRINT("Large free done\n");
    return;
  }

  to_free->status = 1;
  block_header* block_head = to_free->block_ptr;
  block_head->used -= to_free->size;

  //find the neighborhood of to_free which is also free and
  //can be merged to get larger free slots
  size_t size = 0;
  slot_header* first;
  slot_header* current = to_free;
  while (current->status == 1)
  {
    size += current->size;
    first = current;
    current = current->gprev ? (slot_header*)((char*)mptr + current->gprev) : NULL;
    if (current == NULL)
      break;
  }

  size -= to_free->size;
  current = to_free;
  while (current->status == 1)
  {
    size += current->size;
    current = current->gnext ? (slot_header*)((char*)mptr + current->gnext) : NULL;
    if (current == NULL)
      break;
  }
  slot_header* used_next = current;

  //remove the free slots in neighbor hood from their respective
  //free lists
  current = first;
  while (current != used_next)
  {
    if (current != to_free)
    {
      slot_header* temp;
      int power = current->power;
      temp = current->prev ? (slot_header*)((char*)mptr + current->prev) : NULL;
      if (temp != NULL)
      {
        temp->next = current->next;
      }
      else
      {
        block_head->freelists[power] = current->next;
      }
      temp = current->next ? (slot_header*)((char*)mptr + current->next) : NULL;
      if (temp != NULL)
      {
        temp->prev = current->prev;
      }
    }
    current = current->gnext ? (slot_header*)((char*)mptr + current->gnext) : NULL;
  }

  //now create the new free slots of as large a size as possible
  int power = which_pow2(size);
  if (size < cutOffPoints[power])
  {
    power--;
  }
  size_t left = size;

#if MEMPOOL_DEBUG
  if (CmiMyPe() == 0)
    DEBUG_PRINT("Free was for %zd, merging for %zd, power %d\n", to_free->size, size, power);
#endif

  size_t loc = (char*)first - (char*)mptr;
  size_t prev;
  for (int i = power; i >= 0; i--)
  {
    if (left >= cutOffPoints[i])
    {
      current = (slot_header*)((char*)mptr + loc);
      current->size = cutOffPoints[i];
      current->power = i;
      current->status = 1;
      current->block_ptr = block_head;
      if (i != power)
      {
        current->gprev = prev;
      }
      current->gnext = loc + cutOffPoints[i];
      current->prev = 0;
      if (block_head->freelists[i] == 0)
      {
        current->next = 0;
      }
      else
      {
        current->next = block_head->freelists[i];
        slot_header* temp = (slot_header*)((char*)mptr + block_head->freelists[i]);
        temp->prev = loc;
      }
      block_head->freelists[i] = loc;
      prev = loc;
      loc += cutOffPoints[i];
      left -= cutOffPoints[i];
    }
  }
  if (used_next != NULL)
  {
    used_next->gprev = (char*)current - (char*)mptr;
  }
  else
  {
    current->gnext = 0;
  }
  DEBUG_PRINT("Free done\n");
}
