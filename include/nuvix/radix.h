/**
 * @file
 * @brief Sparse radix tree mapping indices in `[0, UINT64_MAX)` to non-NULL
 * pointers.
 *
 * Each level uses six bits of the index to select one of 64 slots. Lookup
 * starts at the root and follows child pointers down to a leaf. At height
 * `h`, the slot is `(index >> (h * RADIX_BITS)) & RADIX_MASK`. The leaf
 * uses the lowest six bits. For example, in a tree of height one, index 130
 * selects root slot 2 and then leaf slot 1.
 *
 * Insertion allocates only the missing nodes along the path. If the index
 * exceeds the root's span, each new root takes the old root as child 0.
 * Removal frees empty nodes and promotes child 0 whenever it is the root's
 * only child.
 *
 * Each tag has one bit per slot. A set bit marks a matching entry at a
 * leaf or a child containing at least one match at an internal node.
 * Iteration uses these bitmaps to skip entire subtrees in index order.
 *
 * Callers synchronize access to the tree and manage the lifetime of values.
 */

#ifndef _NUVIX_RADIX_H
#define _NUVIX_RADIX_H

#include <nuvix/assert.h>
#include <nuvix/ctypes.h>
#include <nuvix/range.h>

#define RADIX_BITS  6U
#define RADIX_SLOTS (1U << RADIX_BITS)
#define RADIX_MASK  (RADIX_SLOTS - 1U)

/**
 * RADIX_PRESENT tracks occupied slots and is maintained by the tree.
 * Callers may set and clear RADIX_TAG_0 and RADIX_TAG_1 independently.
 */
enum radix_tag {
    RADIX_PRESENT,
    RADIX_TAG_0,
    RADIX_TAG_1,
    RADIX_TAG_COUNT,
};

/**
 * A 64-slot internal node or leaf.
 *
 * - @c tags holds a slot bitmap for each tag.
 * - @c slots holds child pointers above the leaves and caller values at
 *   the leaves. NULL marks an empty slot.
 */
struct radix_node {
    uint64_t tags[RADIX_TAG_COUNT];
    void *slots[RADIX_SLOTS];
};

/**
 * Root and height of a radix tree.
 *
 * - @c root points to the topmost node or is NULL for an empty tree.
 * - @c height counts edges from the root to a leaf. It is zero for an
 *   empty tree or a tree consisting of a single leaf.
 */
struct radix_tree {
    struct radix_node *root;
    uint8_t height;
};

/** Initialize @p tree as an empty tree. */
static inline void radix_init(struct radix_tree *tree)
{
    tree->root = NULL;
    tree->height = 0;
}

/** Return true if @p tree contains no entries. */
static inline bool radix_empty(const struct radix_tree *tree)
{
    return !tree->root;
}

/** Return the value at @p index or NULL if the entry is absent. */
void *radix_lookup(const struct radix_tree *tree, uint64_t index);

/**
 * Insert @p val at @p index. Node allocation may sleep.
 *
 * On failure, the tree remains unchanged.
 *
 * @retval 0 The entry was inserted.
 * @retval -EINVAL @p val is NULL or @p index is UINT64_MAX.
 * @retval -EEXIST The index is already occupied.
 * @retval -ENOMEM A required node could not be allocated.
 */
int radix_insert(struct radix_tree *tree, uint64_t index, void *val);

/**
 * Insert @p val at @p index without waiting for memory.
 *
 * @return The same status codes as radix_insert().
 */
int radix_insert_nowait(struct radix_tree *tree, uint64_t index, void *val);

/**
 * Replace the value at @p index with @p val, preserving all tags.
 *
 * @pre @p val is non-NULL.
 * @return The previous value or NULL if the entry is absent.
 */
void *radix_replace(struct radix_tree *tree, uint64_t index, void *val);

/**
 * Remove the entry at @p index and clear its tags.
 *
 * @return The removed value or NULL if the entry is absent.
 */
void *radix_remove(struct radix_tree *tree, uint64_t index);

/**
 * Set @p tag at @p index if the entry exists.
 *
 * @pre @p tag is RADIX_TAG_0 or RADIX_TAG_1.
 */
void radix_tag_set(struct radix_tree *tree, uint64_t index, enum radix_tag tag);

/**
 * Clear @p tag at @p index if the entry exists.
 *
 * @pre @p tag is RADIX_TAG_0 or RADIX_TAG_1.
 */
void radix_tag_clear(struct radix_tree *tree, uint64_t index, enum radix_tag tag);

/** Return true if any entry in @p tree has @p tag. */
static inline bool radix_tagged(const struct radix_tree *tree, enum radix_tag tag)
{
    if (WARN((unsigned int)tag >= RADIX_TAG_COUNT, "invalid radix tag\n"))
        return false;
    return tree->root && tree->root->tags[tag];
}

/**
 * Cursor for an ascending scan of tagged entries.
 *
 * - @c tree points to the tree being scanned.
 * - @c range is the remaining half-open interval `[start, end)`.
 * - @c index holds the key of the last entry returned.
 * - @c tag selects matching entries. Use RADIX_PRESENT for all entries.
 */
struct radix_iter {
    const struct radix_tree *tree;
    struct range range;
    uint64_t index;
    enum radix_tag tag;
};

/** Initialize an iterator over entries in @p r matching @p tag_ in @p t. */
#define RADIX_ITER_INIT(t, r, tag_)                                            \
    ((struct radix_iter){.tree = (t), .range = (r), .tag = (tag_)})

/** Declare and initialize an iterator named @p name. */
#define DEFINE_RADIX_ITER(name, t, r, tag_)                                    \
    struct radix_iter name = RADIX_ITER_INIT(t, r, tag_)

/**
 * Find the next matching entry in ascending index order.
 *
 * On success, `iter->index` holds the key and `iter->range.start` advances
 * past it. The iterator retains no node pointers between calls, so callers
 * may modify the tree or remove the current entry.
 *
 * @return The matching value or NULL when the range is exhausted.
 */
void *radix_iter_next(struct radix_iter *iter);

/** Assign each match to @p value and its index to `iter.index`. */
#define radix_for_each(iter, value)                                            \
    while (((value) = radix_iter_next(&(iter))) != NULL)

#endif
