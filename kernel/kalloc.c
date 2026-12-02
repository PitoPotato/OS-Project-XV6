// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
  int refs[(PHYSTOP - KERNBASE) / PGSIZE];
} kmem;

static uint
pageindex(void *pa)
{
  uint64 addr = (uint64)pa;

  if (addr % PGSIZE != 0 || addr < (uint64)end || addr >= PHYSTOP)
    panic("pageindex");
  return (addr - KERNBASE) / PGSIZE;
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE) {
    // Seed the reference that kfree() drops at boot.
    kmem.refs[pageindex(p)] = 1;
    kfree(p);
  }
}

void
krefinc(void *pa)
{
  uint index = pageindex(pa);

  acquire(&kmem.lock);
  if (kmem.refs[index] <= 0)
    panic("krefinc");
  kmem.refs[index]++;
  release(&kmem.lock);
}

int
krefunique(void *pa)
{
  uint index = pageindex(pa);
  int unique;

  acquire(&kmem.lock);
  unique = kmem.refs[index] == 1;
  release(&kmem.lock);
  return unique;
}

// Drop a reference to pa and recycle the page after the last one.
void
kfree(void *pa)
{
  struct run *r;
  uint index = pageindex(pa);

  acquire(&kmem.lock);
  if (kmem.refs[index] <= 0)
    panic("kfree");
  if (--kmem.refs[index] != 0) {
    release(&kmem.lock);
    return;
  }

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r) {
    kmem.freelist = r->next;
    kmem.refs[pageindex(r)] = 1;
  }
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}
