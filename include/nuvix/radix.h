#ifndef _NUVIX_RADIX_H
#define _NUVIX_RADIX_H

#include <nuvix/assert.h>
#include <nuvix/ctypes.h>
#include <nuvix/range.h>

/**
 * Sparse 64-way radix tree mapping [0, UINT64_MAX) to non-NULL pointers.
 *
 * Organization and indexing:
 * - Each node holds RADIX_SLOTS (64) slots indexed by RADIX_BITS (6) bits of
 *   the key: at node height h, the slot is (index >> (h * RADIX_BITS)) &
 *   RADIX_MASK.
 * - Leaf nodes (height == 0) store caller values directly; internal nodes
 *   (height > 0) store child struct radix_node * pointers. NULL denotes an
 *   empty slot, so stored values must be non-NULL.
 * - Tree height grows dynamically when inserting a key beyond the current
 *   root's span (by wrapping the old root at slot 0) and shrinks when removing
 *   entries leaves empty nodes or a single-child slot-0 root chain.
 */

#define RADIX_BITS  6U
#define RADIX_SLOTS (1U << RADIX_BITS)
#define RADIX_MASK  (RADIX_SLOTS - 1U)

enum radix_tag {
    RADIX_PRESENT,
    RADIX_TAG_0,
    RADIX_TAG_1,
    RADIX_TAG_COUNT,
};

/** RADIX_PRESENT tracks occupied slots and is maintained by the tree. */
struct radix_node {
    uint64_t tags[RADIX_TAG_COUNT];
    void *slots[RADIX_SLOTS];
};

/** Root descriptor for a radix tree. */
struct radix_tree {
    /**< Topmost node, or NULL when the tree is empty. */
    struct radix_node *root;
    /**< Height of root (0 when empty or single leaf). */
    uint8_t height;
};

/** Initialize an empty radix tree. */
static inline void radix_init(struct radix_tree *tree)
{
    tree->root = NULL;
    tree->height = 0;
}

static inline bool radix_empty(const struct radix_tree *tree)
{
    return !tree->root;
}

/** Look up the value at @index, or return NULL if absent. */
void *radix_lookup(const struct radix_tree *tree, uint64_t index);

/**
 * Insert @val at @index, allocating nodes with @flags.
 * Returns -EINVAL for a NULL value or the reserved index UINT64_MAX.
 * Returns 0 on success, -EEXIST if @index is already occupied, or -ENOMEM on
 * allocation failure (leaving the tree unchanged).
 */
int radix_insert(struct radix_tree *tree, uint64_t index, void *val,
                 unsigned long flags);

/**
 * Replace an existing entry at @index with @val (@val must be non-NULL).
 * Returns the previous value, or NULL if @index is not present.
 */
void *radix_replace(struct radix_tree *tree, uint64_t index, void *val);

/**
 * Remove the entry at @index, freeing empty nodes and shrinking the tree.
 * Returns the removed value, or NULL if @index is not present.
 */
void *radix_remove(struct radix_tree *tree, uint64_t index);

void radix_tag_set(struct radix_tree *tree, uint64_t index, enum radix_tag tag);
void radix_tag_clear(struct radix_tree *tree, uint64_t index, enum radix_tag tag);

static inline bool radix_tagged(const struct radix_tree *tree, enum radix_tag tag)
{
    if (WARN((unsigned int)tag >= RADIX_TAG_COUNT, "invalid radix tag\n"))
        return false;
    return tree->root && tree->root->tags[tag];
}

struct radix_iter {
    const struct radix_tree *tree;
    struct range range;
    uint64_t index;
    enum radix_tag tag;
};

#define RADIX_ITER_INIT(t, r, tag_)                                            \
    ((struct radix_iter){.tree = (t), .range = (r), .tag = (tag_)})

#define DEFINE_RADIX_ITER(name, t, r, tag_)                                    \
    struct radix_iter name = RADIX_ITER_INIT(t, r, tag_)

/**
 * Search the remaining half-open range for the next tagged entry.
 * On a hit, index holds its key and range.start advances past it.
 * Returns NULL on exhaustion. No node pointers survive between calls,
 * so callers may modify the tree or remove the current entry.
 */
void *radix_iter_next(struct radix_iter *iter);

#define radix_for_each(iter, value)                                            \
    while (((value) = radix_iter_next(&(iter))) != NULL)

#endif
