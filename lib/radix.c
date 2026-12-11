#include <nuvix/assert.h>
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

void *radix_remove(struct radix_tree *tree, uint64_t index)
{
    struct radix_node *path[RADIX_MAX_HEIGHT + 1];
    unsigned int slots[RADIX_MAX_HEIGHT + 1];
    struct radix_node *node;
    unsigned int depth = 0;
    unsigned int slot;
    void *val;

    if (!tree->root || index > radix_max_index(tree->height))
        return NULL;

    node = tree->root;
    while (node->height > 0) {
        unsigned int shift = (unsigned int)node->height * RADIX_BITS;

        slot = (unsigned int)((index >> shift) & RADIX_MASK);
        if (!node->slots[slot])
            return NULL;
        path[depth] = node;
        slots[depth] = slot;
        depth++;
        node = node->slots[slot];
    }

    slot = (unsigned int)(index & RADIX_MASK);
    val = node->slots[slot];
    if (!val)
        return NULL;

    node->slots[slot] = NULL;
    node->count--;

    while (node->count == 0 && depth > 0) {
        depth--;
        kfree(node);
        node = path[depth];
        node->slots[slots[depth]] = NULL;
        node->count--;
    }

    radix_shrink(tree);
    return val;
}

static struct radix_node *radix_advance(struct radix_node *const *path,
                                        uint8_t top, struct radix_node *node,
                                        uint64_t *cur, uint64_t max)
{
    uint8_t h = node->height;
    unsigned int shift = (unsigned int)h * RADIX_BITS;
    unsigned int slot = (unsigned int)((*cur >> shift) & RADIX_MASK);

    for (;;) {
        slot++;
        while (slot < RADIX_SLOTS && !node->slots[slot])
            slot++;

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

void *radix_find(const struct radix_tree *tree, uint64_t *index, uint64_t max)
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

        if (!node->slots[slot]) {
            node = radix_advance(path, tree->height, node, &cur, max);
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
