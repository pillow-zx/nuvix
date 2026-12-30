#ifndef _NUVIX_RADIX_H
#define _NUVIX_RADIX_H

#include <nuvix/ctypes.h>

/**
 * Sparse 64-way radix tree mapping 64-bit integer keys to non-NULL pointers.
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

#define RADIX_TAGS  2U
#define RADIX_BITS  6U
#define RADIX_SLOTS (1U << RADIX_BITS)
#define RADIX_MASK  (RADIX_SLOTS - 1U)

/** Node in a radix tree; allocated and managed internally. */
struct radix_node {
    /**< Distance from leaves (0 for leaf nodes). */
    uint8_t height;
    /**< Number of non-NULL entries in slots[]. */
    uint8_t count;
    uint64_t tags[RADIX_TAGS];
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

/** Look up the value at @index, or return NULL if absent. */
void *radix_lookup(const struct radix_tree *tree, uint64_t index);

/**
 * Insert @val at @index. @val must be non-NULL.
 * Returns 0 on success, -EEXIST if @index is already occupied, or -ENOMEM on
 * allocation failure (leaving the tree unchanged).
 */
int radix_insert(struct radix_tree *tree, uint64_t index, void *val);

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

/**
 * Find the first present entry in the closed range [*@index, @max].
 * On hit, updates *@index to the entry's key and returns its value; returns
 * NULL if no entry exists in that range. Does not cache node pointers, so
 * callers may safely mutate the tree between calls.
 */
void *radix_find(const struct radix_tree *tree, uint64_t *index, uint64_t max);

/**
 * Advance past *@index and find the next entry in (*@index, @max].
 * Guards against uint64_t wraparound when *@index == @max (e.g. UINT64_MAX).
 */
static inline void *radix_next(const struct radix_tree *tree, uint64_t *index,
                               uint64_t max)
{
    if (*index >= max)
        return NULL;

    (*index)++;
    return radix_find(tree, index, max);
}

/**
 * Iterate over all present entries in @tree in ascending key order.
 * @idx must be a uint64_t lvalue and @val a pointer lvalue. Safe against
 * radix_remove(@tree, @idx) inside the loop body.
 */
#define radix_for_each_range(tree, idx, val, start, max)                       \
    for ((idx) = (start), (val) = radix_find((tree), &(idx), (max)); (val);    \
         (val) = radix_next((tree), &(idx), (max)))

#define radix_for_each(tree, idx, val)                                         \
    radix_for_each_range ((tree), (idx), (val), 0, UINT64_MAX)

void radix_tag_set(struct radix_tree *tree, uint64_t index, unsigned int tag);
void radix_tag_clear(struct radix_tree *tree, uint64_t index, unsigned int tag);

static inline bool radix_tagged(const struct radix_tree *tree, unsigned int tag)
{
    return tree->root && tree->root->tags[tag];
}

void *radix_find_tagged(const struct radix_tree *tree, uint64_t *index,
                        uint64_t max, unsigned int tag);

static inline void *radix_next_tagged(const struct radix_tree *tree,
                                      uint64_t *index, unsigned int tag)
{
    if (*index == UINT64_MAX)
        return NULL;
    (*index)++;
    return radix_find_tagged(tree, index, UINT64_MAX, tag);
}

#endif
