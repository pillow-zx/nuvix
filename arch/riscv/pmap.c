#include <nuvix/pmap.h>
#include <nuvix/assert.h>
#include <nuvix/cpu.h>
#include <nuvix/errno.h>
#include <nuvix/irq.h>
#include <nuvix/layout.h>
#include <nuvix/math.h>
#include <nuvix/page.h>
#include <nuvix/preempt.h>
#include <nuvix/string.h>
#include <nuvix/tlb.h>
#include <asm/riscv/csr.h>

static_assert(CONFIG_NR_CPUS <= 64,
              "pmap CPU masks require CONFIG_NR_CPUS <= 64");

static inline pte_t *pmap_ptr(paddr_t paddr)
{
    return (pte_t *)__va(paddr);
}

static inline uint64_t pmap_to_pte(unsigned long prot)
{
    uint64_t flags = PTE_V | PTE_U | PTE_A;

    if (prot & PMAP_R)
        flags |= PTE_R;
    if (prot & PMAP_W)
        flags |= PTE_R | PTE_W | PTE_D;
    if (prot & PMAP_X)
        flags |= PTE_X;
    return flags;
}

static inline unsigned long pte_to_pmap(pte_t entry)
{
    unsigned long prot = 0;

    if (entry & PTE_R)
        prot |= PMAP_R;
    if (entry & PTE_W)
        prot |= PMAP_W;
    if (entry & PTE_X)
        prot |= PMAP_X;
    return prot;
}

static inline struct page *anon_page(paddr_t paddr)
{
    struct page *page = phys_to_page(paddr);

    return (page && (page->flags & PG_ANON)) ? page : NULL;
}

struct pte_iter {
    pte_t *pgd;
    pte_t *table;
    vaddr_t addr;
    vaddr_t end;
    vaddr_t limit;
};

static bool pte_iter_step(struct pte_iter *it)
{
    while (it->addr < it->end) {
        pte_t entry = pte_read(&it->pgd[PGD_INDEX(it->addr)]);
        pte_t *pmd;

        if (!(entry & PTE_V)) {
            it->addr = ALIGN_DOWN(it->addr, PGD_SIZE) + PGD_SIZE;
            continue;
        }
        pmd = pmap_ptr(pte_paddr(entry));
        entry = pte_read(&pmd[PMD_INDEX(it->addr)]);
        if (!(entry & PTE_V)) {
            it->addr = ALIGN_DOWN(it->addr, PMD_SIZE) + PMD_SIZE;
            continue;
        }
        it->table = pmap_ptr(pte_paddr(entry));
        it->limit = MIN(it->end, ALIGN_DOWN(it->addr, PMD_SIZE) + PMD_SIZE);
        return true;
    }
    return false;
}

static pte_t *pte_iter_next(struct pte_iter *it, vaddr_t *addrp)
{
    while (it->addr < it->end) {
        vaddr_t addr;
        pte_t *slot;

        if (it->addr >= it->limit && !pte_iter_step(it))
            return NULL;
        addr = it->addr;
        slot = &it->table[PTE_INDEX(addr)];
        it->addr += PAGE_SIZE;
        if (!pte_valid(pte_read(slot)))
            continue;
        *addrp = addr;
        return slot;
    }
    return NULL;
}

#define PTEITER_INIT(root, r)                                                  \
    ((struct pte_iter){.pgd = (root), .addr = (r).start, .end = (r).end})
#define DEFINE_PTEITER(name, root, r)                                          \
    struct pte_iter name = PTEITER_INIT(root, r)

#define for_each_pte(it, addr, slot)                                           \
    while (((slot) = pte_iter_next(&(it), &(addr))) != NULL)

static int alloc_pmap(paddr_t *paddr)
{
    struct page *page = alloc_page();

    if (!page)
        return -ENOMEM;
    *paddr = page_to_phys(page);
    memset(pmap_ptr(*paddr), 0, PAGE_SIZE);
    page->flags |= PG_PGTABLE;
    return 0;
}

static void free_pmap(paddr_t paddr)
{
    struct page *page = phys_to_page(paddr);

    Assert(page->flags == (PG_ALLOCATED | PG_PGTABLE) && page->order == 0 &&
               refcount_read(&page->refcount) == 1,
           "page table free requires exclusive ownership of a buddy page\n");
    page->flags &= ~PG_PGTABLE;
    free_page(page);
}

static pte_t *walk_pte(pte_t *pgd, vaddr_t addr)
{
    pte_t entry = pte_read(&pgd[PGD_INDEX(addr)]);
    pte_t *pmd;

    if (!(entry & PTE_V))
        return NULL;
    pmd = pmap_ptr(pte_paddr(entry)) + PMD_INDEX(addr);
    entry = pte_read(pmd);
    if (!(entry & PTE_V))
        return NULL;
    return pmap_ptr(pte_paddr(entry)) + PTE_INDEX(addr);
}

static int walk_pte_create(pte_t *pgd, vaddr_t addr, pte_t **pte)
{
    pte_t entry = pte_read(&pgd[PGD_INDEX(addr)]);
    pte_t *pmd;
    paddr_t paddr;
    int ret;

    if (!(entry & PTE_V)) {
        ret = alloc_pmap(&paddr);
        if (ret)
            return ret;
        entry = pte_make(paddr, PTE_TABLE);
        pte_write(&pgd[PGD_INDEX(addr)], entry);
    }
    pmd = pmap_ptr(pte_paddr(entry)) + PMD_INDEX(addr);
    entry = pte_read(pmd);
    if (!(entry & PTE_V)) {
        ret = alloc_pmap(&paddr);
        if (ret)
            return ret;
        entry = pte_make(paddr, PTE_TABLE);
        pte_write(pmd, entry);
    }
    *pte = pmap_ptr(pte_paddr(entry)) + PTE_INDEX(addr);
    return 0;
}

int pmap_create(struct pmap *pmap)
{
    paddr_t root;
    int ret = alloc_pmap(&root);

    if (ret)
        return ret;
    memcpy(pmap_ptr(root) + KERNEL_PGD_FIRST,
           pmap_ptr(kernel_pgd) + KERNEL_PGD_FIRST,
           (PT_ENTRIES - KERNEL_PGD_FIRST) * sizeof(pte_t));
    spin_lock_init(&pmap->lock);
    pmap->pgd = root;
    pmap->cpus = 0;
    memset(&pmap->context, 0, sizeof(pmap->context));
    return 0;
}

void pmap_destroy(struct pmap *pmap)
{
    pte_t *pgd = pmap_ptr(pmap->pgd);

    if (!arch_pmap_asid_enabled())
        Assert(!load_relaxed(&pmap->cpus), "freeing a pmap with active CPUs\n");
    for (unsigned int i = 0; i < KERNEL_PGD_FIRST; ++i) {
        pte_t entry = pte_read(&pgd[i]);
        paddr_t pmd_paddr;
        pte_t *pmd;

        if (!(entry & PTE_V))
            continue;
        pte_write(&pgd[i], 0);
        pmd_paddr = pte_paddr(entry);
        pmd = pmap_ptr(pmd_paddr);
        for (unsigned int j = 0; j < PT_ENTRIES; ++j) {
            entry = pte_read(&pmd[j]);
            if (!(entry & PTE_V))
                continue;
            pte_write(&pmd[j], 0);
            free_pmap(pte_paddr(entry));
        }
        free_pmap(pmd_paddr);
    }
    free_pmap(pmap->pgd);
    pmap->pgd = 0;
}

void pmap_switch(struct pmap *prev, struct pmap *next)
{
#ifdef CONFIG_RISCV_ASID
    if (asid_switch(prev, next))
        return;
#endif
    unsigned int cpu = current_cpu_id();
    paddr_t pgd = next ? next->pgd : kernel_pgd;

    if (prev == next)
        return;
    if (next)
        (void)fetch_or(&next->cpus, 1ULL << cpu);
    csr_write(satp, SATP_SV39 | (pgd >> PAGE_SHIFT));
    local_flush_tlb_all();
    if (prev)
        (void)fetch_and(&prev->cpus, ~(1ULL << cpu));
}

int pmap_map(struct pmap *pmap, vaddr_t addr, paddr_t paddr, unsigned long prot)
{
    struct page *page = phys_to_page(paddr);
    pte_t *pte;
    pte_t old = 0;
    unsigned long flags;
    int ret;

    if (prot & PMAP_W) {
        if (page && (load_relaxed(&page->flags) & PG_ICACHE_CLEAN))
            (void)fetch_and_relaxed(&page->flags, ~PG_ICACHE_CLEAN);
        if (prot & PMAP_X)
            flush_icache_all();
    } else if (prot & PMAP_X) {
        if (!page || !(load_acquire(&page->flags) & PG_ICACHE_CLEAN)) {
            flush_icache_all();
            if (page)
                (void)fetch_or_release(&page->flags, PG_ICACHE_CLEAN);
        }
    }

    spin_lock_irqsave(&pmap->lock, flags);
    ret = walk_pte_create(pmap_ptr(pmap->pgd), addr, &pte);
    if (!ret) {
        old = pte_read(pte);
        pte_write(pte, pte_make(paddr, pmap_to_pte(prot)));
    }
    spin_unlock_irqrestore(&pmap->lock, flags);

    if (ret || !pte_valid(old))
        return ret;
    flush_tlb_page(pmap, addr);
    if (pte_paddr(old) != paddr)
        free_page(anon_page(pte_paddr(old)));
    return 0;
}

bool pmap_lookup(struct pmap *pmap, vaddr_t addr, paddr_t *paddr,
                 unsigned long *prot)
{
    pte_t *pte;
    pte_t cur = 0;
    unsigned long flags;

    spin_lock_irqsave(&pmap->lock, flags);
    pte = walk_pte(pmap_ptr(pmap->pgd), addr);
    if (pte)
        cur = pte_read(pte);
    spin_unlock_irqrestore(&pmap->lock, flags);

    if (!pte_valid(cur))
        return false;
    if (paddr)
        *paddr = pte_paddr(cur);
    if (prot)
        *prot = pte_to_pmap(cur);
    return true;
}

#define PMAP_UNMAP_BATCH 64

void pmap_unmap(struct pmap *pmap, struct range range)
{
    DEFINE_PTEITER(it, pmap_ptr(pmap->pgd), range);
    struct page *batch[PMAP_UNMAP_BATCH];

    if (range_empty(range))
        return;

    while (it.addr < it.end) {
        DEFINE_RANGE(flush, 0, 0);
        unsigned int nr = 0;
        unsigned long flags;
        vaddr_t addr;
        pte_t *slot;

        it.limit = 0;
        spin_lock_irqsave(&pmap->lock, flags);
        while (nr < PMAP_UNMAP_BATCH && (slot = pte_iter_next(&it, &addr))) {
            struct page *page = anon_page(pte_paddr(pte_read(slot)));

            pte_write(slot, 0);
            range_extend(&flush, addr, addr + PAGE_SIZE);
            if (page)
                batch[nr++] = page;
        }
        spin_unlock_irqrestore(&pmap->lock, flags);

        if (!range_empty(flush))
            flush_tlb_range(pmap, flush);
        for (unsigned int i = 0; i < nr; ++i)
            free_page(batch[i]);
    }
}

void pmap_protect(struct pmap *pmap, struct range range, unsigned long prot)
{
    DEFINE_PTEITER(it, pmap_ptr(pmap->pgd), range);
    DEFINE_RANGE(flush, 0, 0);
    uint64_t bits = pmap_to_pte(prot);
    unsigned long flags;
    vaddr_t addr;
    pte_t *slot;

    if (range_empty(range))
        return;
    if (prot & PMAP_X)
        flush_icache_all();

    spin_lock_irqsave(&pmap->lock, flags);
    for_each_pte (it, addr, slot) {
        pte_t cur = pte_read(slot);
        pte_t val = pte_make(pte_paddr(cur), bits);

        if (val == cur)
            continue;
        pte_write(slot, val);
        range_extend(&flush, addr, addr + PAGE_SIZE);
    }
    spin_unlock_irqrestore(&pmap->lock, flags);

    if (!range_empty(flush))
        flush_tlb_range(pmap, flush);
}

int pmap_copy(struct pmap *dst, struct pmap *src, struct range range)
{
    DEFINE_PTEITER(it, pmap_ptr(src->pgd), range);
    DEFINE_RANGE(flush, 0, 0);
    pte_t *pgd = pmap_ptr(dst->pgd);
    unsigned long flags;
    vaddr_t addr;
    pte_t *slot;
    int ret = 0;

    if (range_empty(range))
        return 0;

    spin_lock_irqsave(&src->lock, flags);
    for_each_pte (it, addr, slot) {
        pte_t cur = pte_read(slot);
        paddr_t paddr = pte_paddr(cur);
        struct page *page = anon_page(paddr);
        unsigned long prot;
        pte_t *dslot;

        if (!page)
            continue;
        ret = walk_pte_create(pgd, addr, &dslot);
        if (ret)
            break;
        prot = pte_to_pmap(cur) & ~PMAP_W;
        if (cur & PTE_W) {
            pte_write(slot, pte_make(paddr, pmap_to_pte(prot)));
            range_extend(&flush, addr, addr + PAGE_SIZE);
        }
        refcount_inc(&page->refcount);
        pte_write(dslot, pte_make(paddr, pmap_to_pte(prot)));
    }
    spin_unlock_irqrestore(&src->lock, flags);

    if (!range_empty(flush))
        flush_tlb_range(src, flush);
    return ret;
}

int pmap_move(struct pmap *pmap, vaddr_t ostart, vaddr_t nstart, size_t len)
{
    pte_t *pgd = pmap_ptr(pmap->pgd);
    vaddr_t oend = ostart + len;
    DEFINE_PTEITER(it, pgd, RANGE_INIT(ostart, oend));
    DEFINE_RANGE(flush, 0, 0);
    vaddr_t addr;
    pte_t *slot;
    unsigned long flags;
    int ret = 0;

    if (!len)
        return 0;

    spin_lock_irqsave(&pmap->lock, flags);
    for_each_pte (it, addr, slot) {
        pte_t cur = pte_read(slot);
        pte_t *dslot;

        if (!anon_page(pte_paddr(cur)))
            goto clear;
        ret = walk_pte_create(pgd, nstart + (addr - ostart), &dslot);
        if (ret)
            goto rollback;
        pte_write(dslot, cur);
    clear:
        pte_write(slot, 0);
        range_extend(&flush, addr, addr + PAGE_SIZE);
    }
    goto out;

rollback:
    it = PTEITER_INIT(pgd, RANGE_INIT(nstart, nstart + (addr - ostart)));
    for_each_pte (it, addr, slot) {
        pte_t *oslot = walk_pte(pgd, ostart + (addr - nstart));

        Assert(oslot != NULL, "rollback slot vanished in pmap_move\n");
        pte_write(oslot, pte_read(slot));
        pte_write(slot, 0);
    }
out:
    spin_unlock_irqrestore(&pmap->lock, flags);

    if (!range_empty(flush))
        flush_tlb_range(pmap, flush);
    return ret;
}

int pmap_map_io(vaddr_t vaddr, paddr_t paddr, size_t size)
{
    pte_t *pgd = pmap_ptr(kernel_pgd);

    if (!size || ((vaddr | paddr | size) & (PAGE_SIZE - 1)))
        return -EINVAL;
    if (size > UINT64_MAX - vaddr || size > UINT64_MAX - paddr)
        return -EOVERFLOW;
    if (vaddr < IOREMAP_VBASE)
        return -EINVAL;

    for (size_t offset = 0; offset < size; offset += PAGE_SIZE) {
        pte_t *pte;
        int ret = walk_pte_create(pgd, vaddr + offset, &pte);

        if (ret)
            return ret;
        if (!pte_none(pte_read(pte)))
            return -EEXIST;
        pte_write(pte, pte_make(paddr + offset, PTE_KERNEL_RW));
    }
    local_flush_tlb_all();
    return 0;
}
