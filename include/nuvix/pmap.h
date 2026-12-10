#ifndef _NUVIX_PMAP_H
#define _NUVIX_PMAP_H

#include <nuvix/atomic.h>
#include <nuvix/bitops.h>
#include <nuvix/ctypes.h>
#include <nuvix/range.h>
#include <nuvix/spinlock.h>
#include <asm/pmap.h>
#include <asm/tlb.h>

#define PMAP_R   BIT(0)
#define PMAP_W   BIT(1)
#define PMAP_X   BIT(2)

#define PMAP_RO  (PMAP_R | PMAP_X)
#define PMAP_ALL (PMAP_R | PMAP_W | PMAP_X)

struct pmap {
    spinlock_t lock;
    paddr_t pgd;
    uint64_t cpus;
    struct pmap_context context;
};

int pmap_init(paddr_t *paddr);
int pmap_create(struct pmap *pmap);
void pmap_destroy(struct pmap *pmap);
void pmap_switch(struct pmap *prev, struct pmap *next);

int pmap_map(struct pmap *pmap, vaddr_t addr, paddr_t paddr,
             unsigned long prot);
bool pmap_lookup(struct pmap *pmap, vaddr_t addr, paddr_t *paddr,
                 unsigned long *prot);
void pmap_unmap(struct pmap *pmap, struct range range);
void pmap_protect(struct pmap *pmap, struct range range, unsigned long prot);
int pmap_copy(struct pmap *dst, struct pmap *src, struct range range);
int pmap_move(struct pmap *pmap, vaddr_t old_start, vaddr_t new_start,
              size_t len);
int pmap_map_io(vaddr_t vaddr, paddr_t paddr, size_t size);

#endif /* _NUVIX_PMAP_H */
