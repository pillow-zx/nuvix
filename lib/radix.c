#include <nuvix/assert.h>
#include <nuvix/bitops.h>
#include <nuvix/errno.h>
#include <nuvix/radix.h>
#include <nuvix/alloc.h>

#define RADIX_MAX_HEIGHT ((64U - 1U) / RADIX_BITS)

static inline uint64_t radix_max_index(unsigned int height)
{
    unsigned int bits = (height + 1U) * RADIX_BITS;

    if (bits >= 64U)
        return UINT64_MAX;
    return (1ULL << bits) - 1ULL;
}

static inline unsigned int radix_slot(uint64_t index, unsigned int height)
{
    return (index >> (height * RADIX_BITS)) & RADIX_MASK;
}

static inline struct radix_node *radix_node_alloc(unsigned long flags)
{
    return kmalloc(sizeof(struct radix_node), flags | ALLOC_ZERO);
}

static inline void radix_link(struct radix_node *node, unsigned int slot, void *val)
{
    node->slots[slot] = val;
    node->tags[RADIX_PRESENT] |= BIT_ULL(slot);
}

static struct radix_node *radix_alloc_chain(unsigned int height, uint64_t index,
                                            void *val, unsigned long flags)
{
    struct radix_node *child = NULL;

    for (unsigned int h = 0; h <= height; h++) {
        struct radix_node *node = radix_node_alloc(flags);

        if (!node) {
            while (h) {
                struct radix_node *next = NULL;

                h--;
                if (h)
                    next = child->slots[radix_slot(index, h)];
                kfree(child);
                child = next;
            }
            return NULL;
        }
        radix_link(node, radix_slot(index, h), h ? child : val);
        child = node;
    }
    return child;
}

static void radix_shrink(struct radix_tree *tree)
{
    while (tree->height && tree->root->tags[RADIX_PRESENT] == 1) {
        struct radix_node *old = tree->root;

        tree->root = old->slots[0];
        tree->height--;
        kfree(old);
    }
    if (!tree->root->tags[RADIX_PRESENT]) {
        kfree(tree->root);
        radix_init(tree);
    }
}

static int radix_insert_flags(struct radix_tree *tree, uint64_t index, void *val,
                              unsigned long flags)
{
    struct radix_node *node;
    unsigned int slot;

    if (WARN(!val, "radix_insert: NULL value\n") || index == UINT64_MAX)
        return -EINVAL;
    if (radix_empty(tree)) {
        unsigned int height = 0;

        while (index > radix_max_index(height))
            height++;
        tree->root = radix_alloc_chain(height, index, val, flags);
        if (!tree->root)
            return -ENOMEM;
        tree->height = height;
        return 0;
    }

    while (index > radix_max_index(tree->height)) {
        struct radix_node *root = radix_node_alloc(flags);

        if (!root)
            goto nomem;
        root->slots[0] = tree->root;
        for (unsigned int i = 0; i < RADIX_TAG_COUNT; i++)
            root->tags[i] = !!tree->root->tags[i];
        tree->root = root;
        tree->height++;
    }

    node = tree->root;
    for (unsigned int h = tree->height; h; h--) {
        slot = radix_slot(index, h);
        if (!node->slots[slot]) {
            struct radix_node *branch =
                radix_alloc_chain(h - 1, index, val, flags);

            if (!branch)
                goto nomem;
            radix_link(node, slot, branch);
            return 0;
        }
        node = node->slots[slot];
    }
    slot = radix_slot(index, 0);
    if (node->slots[slot])
        return -EEXIST;
    radix_link(node, slot, val);
    return 0;

nomem:
    radix_shrink(tree);
    return -ENOMEM;
}

int radix_insert(struct radix_tree *tree, uint64_t index, void *val)
{
    return radix_insert_flags(tree, index, val, ALLOC_WAIT);
}

int radix_insert_nowait(struct radix_tree *tree, uint64_t index, void *val)
{
    return radix_insert_flags(tree, index, val, ALLOC_NOWAIT);
}

static inline void **radix_lookup_slot(const struct radix_tree *tree,
                                       uint64_t index, struct radix_node **path)
{
    struct radix_node *node = tree->root;

    if (!node || index > radix_max_index(tree->height))
        return NULL;
    for (unsigned int h = tree->height;; h--) {
        void **slot = &node->slots[radix_slot(index, h)];

        if (!*slot)
            return NULL;
        if (path)
            path[h] = node;
        if (!h)
            return slot;
        node = *slot;
    }
}

void *radix_lookup(const struct radix_tree *tree, uint64_t index)
{
    void **slot = radix_lookup_slot(tree, index, NULL);

    return slot ? *slot : NULL;
}

void *radix_replace(struct radix_tree *tree, uint64_t index, void *val)
{
    void **slot = radix_lookup_slot(tree, index, NULL);
    void *old;

    if (WARN(!val, "radix_replace: NULL value\n") || !slot)
        return NULL;
    old = *slot;
    *slot = val;
    return old;
}

static inline bool radix_tag_writable(enum radix_tag tag)
{
    return !WARN(tag == RADIX_PRESENT || (unsigned int)tag >= RADIX_TAG_COUNT,
                 "invalid writable radix tag\n");
}

void radix_tag_set(struct radix_tree *tree, uint64_t index, enum radix_tag tag)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];

    if (!radix_tag_writable(tag) || !radix_lookup_slot(tree, index, path))
        return;
    for (unsigned int h = 0; h <= tree->height; ++h) {
        uint64_t bit = BIT_ULL(radix_slot(index, h));

        if (path[h]->tags[tag] & bit)
            break;
        path[h]->tags[tag] |= bit;
    }
}

static void radix_clear_path(struct radix_node **path, unsigned int height,
                             uint64_t index, enum radix_tag tag)
{
    if (!(path[0]->tags[tag] & BIT_ULL(radix_slot(index, 0))))
        return;
    for (unsigned int h = 0; h <= height; ++h) {
        path[h]->tags[tag] &= ~BIT_ULL(radix_slot(index, h));
        if (path[h]->tags[tag])
            break;
    }
}

void radix_tag_clear(struct radix_tree *tree, uint64_t index,
                     enum radix_tag tag)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];

    if (radix_tag_writable(tag) && radix_lookup_slot(tree, index, path))
        radix_clear_path(path, tree->height, index, tag);
}

void *radix_remove(struct radix_tree *tree, uint64_t index)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];
    void **slot = radix_lookup_slot(tree, index, path);
    void *val;

    if (!slot)
        return NULL;
    val = *slot;
    for (unsigned int tag = RADIX_TAG_0; tag < RADIX_TAG_COUNT; ++tag)
        radix_clear_path(path, tree->height, index, tag);

    for (unsigned int h = 0; h <= tree->height; ++h) {
        struct radix_node *node = path[h];
        unsigned int pos = radix_slot(index, h);

        node->slots[pos] = NULL;
        node->tags[RADIX_PRESENT] &= ~BIT_ULL(pos);
        if (node->tags[RADIX_PRESENT] || h == tree->height)
            break;
        kfree(node);
    }
    radix_shrink(tree);
    return val;
}

void *radix_iter_next(struct radix_iter *iter)
{
    const struct radix_tree *tree = iter->tree;
    const struct radix_node *path[RADIX_MAX_HEIGHT + 1];
    unsigned int h = tree->height;
    uint64_t index = iter->range.start;
    enum radix_tag tag = iter->tag;

    if (range_empty(iter->range) || index > radix_max_index(h) ||
        !radix_tagged(tree, tag))
        goto done;

    path[h] = tree->root;
    for (;;) {
        const struct radix_node *node = path[h];
        unsigned int slot = radix_slot(index, h);

        if (!(node->tags[tag] & BIT_ULL(slot))) {
            for (;;) {
                uint64_t mask = node->tags[tag] & (~1ULL << slot);

                if (mask) {
                    slot = ctz64(mask);
                    index = (index & ~radix_max_index(h)) |
                            ((uint64_t)slot << (h * RADIX_BITS));
                    if (index >= iter->range.end)
                        goto done;
                    break;
                }
                if (h == tree->height)
                    goto done;
                node = path[++h];
                slot = radix_slot(index, h);
            }
        }
        if (!h) {
            iter->index = index;
            iter->range.start = index + 1;
            return node->slots[slot];
        }
        path[--h] = node->slots[slot];
    }
done:
    iter->range.start = iter->range.end;
    return NULL;
}
