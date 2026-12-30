#include <nuvix/assert.h>
#include <nuvix/bitops.h>
#include <nuvix/errno.h>
#include <nuvix/radix.h>
#include <nuvix/alloc.h>

#define RADIX_MAX_HEIGHT ((64U - 1U) / RADIX_BITS)

static inline uint64_t radix_max_index(uint8_t height)
{
    unsigned int bits = ((unsigned int)height + 1U) * RADIX_BITS;

    if (bits >= 64U)
        return UINT64_MAX;
    return (1ULL << bits) - 1ULL;
}

static inline uint8_t radix_height_for(uint64_t index)
{
    uint8_t height = 0;

    while (index > radix_max_index(height))
        height++;
    return height;
}

static inline struct radix_node *radix_node_alloc(uint8_t height)
{
    struct radix_node *node = kmalloc(sizeof(*node), ALLOC_NOWAIT | ALLOC_ZERO);

    if (node)
        node->height = height;
    return node;
}

static void radix_free_chain(struct radix_node *node, uint64_t index)
{
    while (node) {
        struct radix_node *next = NULL;

        if (node->height > 0) {
            unsigned int shift = (unsigned int)node->height * RADIX_BITS;
            unsigned int slot = (unsigned int)((index >> shift) & RADIX_MASK);

            next = node->slots[slot];
        }
        kfree(node);
        node = next;
    }
}

static struct radix_node *radix_alloc_chain(uint8_t top_height, uint64_t index,
                                            void *val)
{
    struct radix_node *child = NULL;

    for (uint8_t h = 0;; h++) {
        struct radix_node *node = radix_node_alloc(h);

        if (!node) {
            radix_free_chain(child, index);
            return NULL;
        }
        if (h == 0) {
            node->slots[index & RADIX_MASK] = val;
        } else {
            unsigned int shift = (unsigned int)h * RADIX_BITS;
            unsigned int slot = (unsigned int)((index >> shift) & RADIX_MASK);

            node->slots[slot] = child;
        }
        node->count = 1;
        child = node;
        if (h == top_height)
            return child;
    }
}

static void radix_shrink(struct radix_tree *tree)
{
    while (tree->root && tree->root->height > 0 && tree->root->count == 1 &&
           tree->root->slots[0] != NULL) {
        struct radix_node *old = tree->root;

        tree->root = old->slots[0];
        tree->height = tree->root->height;
        kfree(old);
    }

    if (tree->root && tree->root->count == 0) {
        kfree(tree->root);
        tree->root = NULL;
        tree->height = 0;
    }
}

void *radix_lookup(const struct radix_tree *tree, uint64_t index)
{
    struct radix_node *node;

    if (!tree->root || index > radix_max_index(tree->height))
        return NULL;

    node = tree->root;
    while (node->height > 0) {
        unsigned int shift = (unsigned int)node->height * RADIX_BITS;
        unsigned int slot = (unsigned int)((index >> shift) & RADIX_MASK);

        node = node->slots[slot];
        if (!node)
            return NULL;
    }

    return node->slots[index & RADIX_MASK];
}

static int radix_extend(struct radix_tree *tree, uint8_t target)
{
    struct radix_node *top = tree->root;

    for (uint8_t h = tree->height + 1; h <= target; h++) {
        struct radix_node *wrap = radix_node_alloc(h);

        if (!wrap) {
            while (top != tree->root) {
                struct radix_node *next = top->slots[0];

                kfree(top);
                top = next;
            }
            return -ENOMEM;
        }
        for (unsigned int i = 0; i < RADIX_TAGS; ++i)
            wrap->tags[i] = !!top->tags[i];
        wrap->slots[0] = top;
        wrap->count = 1;
        top = wrap;
    }

    tree->root = top;
    tree->height = target;
    return 0;
}

int radix_insert(struct radix_tree *tree, uint64_t index, void *val)
{
    struct radix_node *node;
    unsigned int slot;

    Assert(val != NULL, "radix_insert: NULL value\n");

    if (!tree->root) {
        uint8_t target = radix_height_for(index);
        struct radix_node *root = radix_alloc_chain(target, index, val);

        if (!root)
            return -ENOMEM;
        tree->root = root;
        tree->height = target;
        return 0;
    }

    if (index > radix_max_index(tree->height)) {
        if (radix_extend(tree, radix_height_for(index)) < 0)
            return -ENOMEM;
    }

    node = tree->root;
    while (node->height > 0) {
        unsigned int shift = (unsigned int)node->height * RADIX_BITS;

        slot = (unsigned int)((index >> shift) & RADIX_MASK);
        if (!node->slots[slot]) {
            struct radix_node *branch =
                radix_alloc_chain(node->height - 1, index, val);

            if (!branch) {
                radix_shrink(tree);
                return -ENOMEM;
            }
            node->slots[slot] = branch;
            node->count++;
            return 0;
        }
        node = node->slots[slot];
    }

    slot = (unsigned int)(index & RADIX_MASK);
    if (node->slots[slot])
        return -EEXIST;

    node->slots[slot] = val;
    node->count++;
    return 0;
}

void *radix_replace(struct radix_tree *tree, uint64_t index, void *val)
{
    struct radix_node *node;
    unsigned int slot;
    void *old;

    Assert(val != NULL, "radix_replace: NULL value\n");

    if (!tree->root || index > radix_max_index(tree->height))
        return NULL;

    node = tree->root;
    while (node->height > 0) {
        unsigned int shift = (unsigned int)node->height * RADIX_BITS;

        slot = (unsigned int)((index >> shift) & RADIX_MASK);
        node = node->slots[slot];
        if (!node)
            return NULL;
    }

    slot = (unsigned int)(index & RADIX_MASK);
    old = node->slots[slot];
    if (!old)
        return NULL;

    node->slots[slot] = val;
    return old;
}

static unsigned int radix_slot(uint64_t index, unsigned int height)
{
    return (index >> (height * RADIX_BITS)) & RADIX_MASK;
}

static void *radix_path(const struct radix_tree *tree, uint64_t index,
                        struct radix_node **path)
{
    struct radix_node *node = tree->root;

    if (!node || index > radix_max_index(tree->height))
        return NULL;
    while (node) {
        unsigned int h = node->height;
        void *entry = node->slots[radix_slot(index, h)];

        path[h] = node;
        if (!h)
            return entry;
        node = entry;
    }
    return NULL;
}

void radix_tag_set(struct radix_tree *tree, uint64_t index, unsigned int tag)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];

    if (!radix_path(tree, index, path))
        return;
    for (unsigned int h = 0; h <= tree->height; ++h) {
        uint64_t bit = BIT_ULL(radix_slot(index, h));

        if (path[h]->tags[tag] & bit)
            break;
        path[h]->tags[tag] |= bit;
    }
}

static void radix_clear_path(struct radix_node **path, unsigned int height,
                             uint64_t index, unsigned int tag)
{
    if (!(path[0]->tags[tag] & BIT_ULL(radix_slot(index, 0))))
        return;
    for (unsigned int h = 0; h <= height; ++h) {
        path[h]->tags[tag] &= ~BIT_ULL(radix_slot(index, h));
        if (path[h]->tags[tag])
            break;
    }
}

void radix_tag_clear(struct radix_tree *tree, uint64_t index, unsigned int tag)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];

    if (radix_path(tree, index, path))
        radix_clear_path(path, tree->height, index, tag);
}

void *radix_remove(struct radix_tree *tree, uint64_t index)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];
    void *val = radix_path(tree, index, path);

    if (!val)
        return NULL;
    for (unsigned int tag = 0; tag < RADIX_TAGS; ++tag)
        radix_clear_path(path, tree->height, index, tag);

    for (unsigned int h = 0; h <= tree->height; ++h) {
        struct radix_node *node = path[h];

        node->slots[radix_slot(index, h)] = NULL;
        if (--node->count || h == tree->height)
            break;
        kfree(node);
    }
    radix_shrink(tree);
    return val;
}

static struct radix_node *radix_advance(struct radix_node *const *path,
                                        uint8_t top, struct radix_node *node,
                                        uint64_t *cur, uint64_t max,
                                        unsigned int tag)
{
    uint8_t h = node->height;
    unsigned int shift = (unsigned int)h * RADIX_BITS;
    unsigned int slot = (unsigned int)((*cur >> shift) & RADIX_MASK);

    for (;;) {
        slot++;
        if (tag == RADIX_TAGS) {
            while (slot < RADIX_SLOTS && !node->slots[slot])
                slot++;
        } else if (slot < RADIX_SLOTS) {
            uint64_t mask = node->tags[tag] & (UINT64_MAX << slot);

            slot = ctz64(mask);
        }

        if (slot < RADIX_SLOTS) {
            uint64_t mask = radix_max_index(h);
            uint64_t next = (*cur & ~mask) | ((uint64_t)slot << shift);

            if (next > max)
                return NULL;
            *cur = next;
            return node;
        }

        if (h == top)
            return NULL;

        h++;
        node = path[h];
        shift = (unsigned int)h * RADIX_BITS;
        slot = (unsigned int)((*cur >> shift) & RADIX_MASK);
    }
}

static void *radix_search(const struct radix_tree *tree, uint64_t *index,
                          uint64_t max, unsigned int tag)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];
    struct radix_node *node;
    uint64_t cur = *index;

    if (!tree->root || cur > max || cur > radix_max_index(tree->height))
        return NULL;

    node = tree->root;
    for (;;) {
        unsigned int shift = (unsigned int)node->height * RADIX_BITS;
        unsigned int slot = (unsigned int)((cur >> shift) & RADIX_MASK);

        if (!node->slots[slot] ||
            (tag != RADIX_TAGS && !(node->tags[tag] & BIT_ULL(slot)))) {
            node = radix_advance(path, tree->height, node, &cur, max, tag);
            if (!node)
                return NULL;
            shift = (unsigned int)node->height * RADIX_BITS;
            slot = (unsigned int)((cur >> shift) & RADIX_MASK);
        }

        if (node->height == 0) {
            *index = cur;
            return node->slots[slot];
        }

        path[node->height] = node;
        node = node->slots[slot];
    }
}

void *radix_find(const struct radix_tree *tree, uint64_t *index, uint64_t max)
{
    return radix_search(tree, index, max, RADIX_TAGS);
}

void *radix_find_tagged(const struct radix_tree *tree, uint64_t *index,
                        uint64_t max, unsigned int tag)
{
    return radix_search(tree, index, max, tag);
}
