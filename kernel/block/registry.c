#include <manson/block_registry.h>
#include <manson/spinlock.h>
#include <manson/string.h>

enum block_slot_state {
    BLOCK_SLOT_FREE = 0,
    BLOCK_SLOT_LIVE,
    BLOCK_SLOT_DYING,
};

struct block_registry_slot {
    struct block_device *device;
    struct block_identity identity;
    uint64_t generation;
    uint32_t references;
    enum block_slot_state state;
};

static spinlock_t registry_lock = SPINLOCK_INIT;
static struct block_registry_slot registry[BLOCK_REGISTRY_CAPACITY];

static bool handle_valid_locked(struct block_handle handle,
                                enum block_slot_state state,
                                struct block_registry_slot **slot_out) {
    if (handle.index >= BLOCK_REGISTRY_CAPACITY || !handle.generation)
        return false;
    struct block_registry_slot *slot = &registry[handle.index];
    if (slot->generation != handle.generation || slot->state != state)
        return false;
    if (slot_out) *slot_out = slot;
    return true;
}

static bool block_ready(const struct block_device *device) {
    return device && device->active && device->ops &&
           device->ops->add && device->ops->kick &&
           device->ops->poll && device->ops->wait &&
           device->driver_context && device->capacity_blocks &&
           device->logical_block_size;
}

static bool identity_valid(const struct block_identity *identity) {
    if (!identity || identity->backend < BLOCK_BACKEND_TEST ||
        identity->backend > BLOCK_BACKEND_AHCI)
        return false;
    const struct block_topology *topology = &identity->topology;
    if (topology->type == BLOCK_TOPOLOGY_NONE)
        return topology->target == BLOCK_TOPOLOGY_NO_TARGET &&
               !topology->segment && !topology->bus && !topology->device &&
               !topology->function;
    if (topology->type != BLOCK_TOPOLOGY_PCI)
        return false;
    return topology->device < 32U && topology->function < 8U;
}

bool block_registry_publish(struct block_device *device,
                            const struct block_identity *identity,
                            struct block_handle *handle) {
    if (!block_ready(device) || !identity_valid(identity) || !handle)
        return false;

    uint64_t flags = spin_lock_irqsave(&registry_lock);
    size_t free_slot = BLOCK_REGISTRY_CAPACITY;
    bool duplicate = false;
    for (size_t i = 0; i < BLOCK_REGISTRY_CAPACITY; i++) {
        if (registry[i].state == BLOCK_SLOT_FREE) {
            if (free_slot == BLOCK_REGISTRY_CAPACITY) free_slot = i;
        } else if (registry[i].device == device) {
            duplicate = true;
        }
    }

    bool ok = !duplicate && free_slot != BLOCK_REGISTRY_CAPACITY;
    if (ok) {
        struct block_registry_slot *slot = &registry[free_slot];
        uint64_t generation = slot->generation + 1U;
        if (!generation) generation++;
        slot->device = device;
        slot->identity = *identity;
        slot->generation = generation;
        slot->references = 0;
        slot->state = BLOCK_SLOT_LIVE;
        *handle = (struct block_handle) {
            .index = (uint32_t)free_slot,
            .generation = generation,
        };
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    return ok;
}

bool block_registry_open(struct block_handle handle,
                         struct block_reference *reference) {
    if (!reference || reference->active)
        return false;
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    struct block_registry_slot *slot;
    bool ok = handle_valid_locked(handle, BLOCK_SLOT_LIVE, &slot) &&
              slot->references != UINT32_MAX && block_ready(slot->device);
    if (ok) {
        slot->references++;
        *reference = (struct block_reference) {
            .device = slot->device,
            .handle = handle,
            .active = true,
        };
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    return ok;
}

bool block_registry_close(struct block_reference *reference) {
    if (!reference || !reference->active || !reference->device)
        return false;
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    struct block_registry_slot *slot = NULL;
    bool live = handle_valid_locked(reference->handle, BLOCK_SLOT_LIVE,
                                    &slot);
    bool dying = !live &&
        handle_valid_locked(reference->handle, BLOCK_SLOT_DYING, &slot);
    bool ok = (live || dying) && slot->device == reference->device &&
              slot->references != 0;
    if (ok) {
        slot->references--;
        *reference = (struct block_reference){0};
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    return ok;
}

bool block_registry_unpublish_begin(struct block_handle handle) {
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    struct block_registry_slot *slot;
    bool ok = handle_valid_locked(handle, BLOCK_SLOT_LIVE, &slot);
    if (ok) slot->state = BLOCK_SLOT_DYING;
    spin_unlock_irqrestore(&registry_lock, flags);
    return ok;
}

bool block_registry_unpublish_drained(struct block_handle handle) {
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    struct block_registry_slot *slot;
    bool ok = handle_valid_locked(handle, BLOCK_SLOT_DYING, &slot) &&
              slot->references == 0;
    spin_unlock_irqrestore(&registry_lock, flags);
    return ok;
}

bool block_registry_unpublish_finish(struct block_handle handle) {
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    struct block_registry_slot *slot;
    bool ok = handle_valid_locked(handle, BLOCK_SLOT_DYING, &slot) &&
              slot->references == 0 && slot->device &&
              !slot->device->active;
    if (ok) {
        slot->device = NULL;
        slot->identity = (struct block_identity){0};
        slot->references = 0;
        slot->state = BLOCK_SLOT_FREE;
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    return ok;
}

size_t block_registry_snapshot(struct block_publication_info *entries,
                               size_t capacity) {
    if (!entries && capacity) return 0;
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    size_t copied = 0;
    for (size_t i = 0; i < BLOCK_REGISTRY_CAPACITY; i++) {
        const struct block_registry_slot *slot = &registry[i];
        if (slot->state != BLOCK_SLOT_LIVE) continue;
        if (copied == capacity) continue;
        entries[copied++] = (struct block_publication_info) {
            .handle = {
                .index = (uint32_t)i,
                .generation = slot->generation,
            },
            .identity = slot->identity,
            .capacity_blocks = slot->device->capacity_blocks,
            .logical_block_size = slot->device->logical_block_size,
            .read_only = slot->device->read_only,
            .flush_supported = slot->device->flush_supported,
        };
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    return copied;
}

size_t block_registry_live_count(void) {
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    size_t count = 0;
    for (size_t i = 0; i < BLOCK_REGISTRY_CAPACITY; i++)
        if (registry[i].state == BLOCK_SLOT_LIVE) count++;
    spin_unlock_irqrestore(&registry_lock, flags);
    return count;
}

const char *block_backend_name(enum block_backend_type backend) {
    switch (backend) {
        case BLOCK_BACKEND_TEST: return "test";
        case BLOCK_BACKEND_VIRTIO: return "virtio-blk";
        case BLOCK_BACKEND_AHCI: return "ahci-sata";
    }
    return "invalid";
}

struct registry_test_backend {
    struct block_device device;
    uint32_t adds;
};

static bool registry_test_add(void *context,
                              const struct block_request *request) {
    struct registry_test_backend *backend = context;
    if (!backend || !request) return false;
    backend->adds++;
    return true;
}

static bool registry_test_kick(void *context) { return context != NULL; }

static enum block_completion_state registry_test_poll(
        void *context, struct block_completion *completion) {
    (void)completion;
    return context ? BLOCK_COMPLETION_EMPTY : BLOCK_COMPLETION_ERROR;
}

static enum block_completion_state registry_test_wait(
        void *context, uint64_t timeout_ns,
        struct block_completion *completion) {
    (void)timeout_ns;
    return registry_test_poll(context, completion);
}

static const struct block_device_ops registry_test_ops = {
    .add = registry_test_add,
    .kick = registry_test_kick,
    .poll = registry_test_poll,
    .wait = registry_test_wait,
};

bool block_registry_selftest(void) {
    static struct registry_test_backend backends[BLOCK_REGISTRY_CAPACITY + 1U];
    static struct block_handle handles[BLOCK_REGISTRY_CAPACITY];
    const struct block_identity identity = {
        .backend = BLOCK_BACKEND_TEST,
        .topology = {
            .type = BLOCK_TOPOLOGY_NONE,
            .target = BLOCK_TOPOLOGY_NO_TARGET,
        },
    };
    struct block_reference reference = {0};
    struct block_reference rejected = {0};
    struct block_publication_info entries[2];
    uint8_t request_token = 1;
    struct block_handle stale;
    struct block_handle reused;
    size_t published = 0;
    bool reused_published = false;
    bool ok = block_registry_live_count() == 0;

    memset(backends, 0, sizeof(backends));
    memset(handles, 0, sizeof(handles));
    for (size_t i = 0; i < BLOCK_REGISTRY_CAPACITY; i++) {
        bool initialized = block_device_init(
            &backends[i].device, &registry_test_ops,
            &backends[i], 1024U + i, 512U, false, true);
        bool registered = initialized && block_registry_publish(
            &backends[i].device, &identity, &handles[i]);
        if (!registered) {
            ok = false;
            break;
        }
        published++;
    }

    ok = ok && block_registry_live_count() == BLOCK_REGISTRY_CAPACITY &&
         block_registry_snapshot(entries, ARRAY_LEN(entries)) ==
             ARRAY_LEN(entries) &&
         entries[0].capacity_blocks == 1024U &&
         !block_registry_publish(&backends[0].device, &identity, &reused) &&
         block_device_init(&backends[BLOCK_REGISTRY_CAPACITY].device,
                           &registry_test_ops,
                           &backends[BLOCK_REGISTRY_CAPACITY],
                           2048U, 512U, false, false) &&
         !block_registry_publish(
             &backends[BLOCK_REGISTRY_CAPACITY].device, &identity, &reused);

    stale = handles[0];
    ok = ok && block_registry_open(stale, &reference) &&
         !block_registry_open(stale, &reference) &&
         !block_registry_unpublish_finish(stale) &&
         block_registry_unpublish_begin(stale) &&
         !block_registry_unpublish_begin(stale) &&
         !block_registry_open(stale, &rejected) &&
         !block_registry_unpublish_drained(stale);

    struct block_request request = {
        .operation = BLOCK_FLUSH,
        .token = &request_token,
    };
    ok = ok && reference.device == &backends[0].device &&
         block_device_add(reference.device, &request) &&
         backends[0].adds == 1U &&
         block_registry_close(&reference) &&
         !block_registry_close(&reference) &&
         block_registry_unpublish_drained(stale) &&
         block_device_deactivate(&backends[0].device) &&
         block_registry_unpublish_finish(stale) &&
         !block_registry_open(stale, &rejected);

    reused_published = block_registry_publish(
        &backends[BLOCK_REGISTRY_CAPACITY].device, &identity, &reused);
    ok = ok && reused_published && reused.index == stale.index &&
         reused.generation != stale.generation &&
         !block_registry_open(stale, &rejected);

    if (reference.active) ok = block_registry_close(&reference) && ok;
    for (size_t i = 1; i < published; i++) {
        bool begun = block_registry_unpublish_begin(handles[i]);
        bool drained = block_registry_unpublish_drained(handles[i]);
        bool deactivated = block_device_deactivate(&backends[i].device);
        bool finished = block_registry_unpublish_finish(handles[i]);
        ok = begun && drained && deactivated && finished && ok;
    }
    if (reused_published) {
        bool begun = block_registry_unpublish_begin(reused);
        bool drained = block_registry_unpublish_drained(reused);
        bool deactivated = block_device_deactivate(
            &backends[BLOCK_REGISTRY_CAPACITY].device);
        bool finished = block_registry_unpublish_finish(reused);
        ok = begun && drained && deactivated && finished && ok;
    }

    /* A failing selftest must not poison later production publication. */
    if (reference.active) (void)block_registry_close(&reference);
    for (size_t i = 0; i < published; i++) {
        (void)block_registry_unpublish_begin(handles[i]);
        if (block_registry_unpublish_drained(handles[i])) {
            (void)block_device_deactivate(&backends[i].device);
            (void)block_registry_unpublish_finish(handles[i]);
        }
    }
    if (reused_published) {
        (void)block_registry_unpublish_begin(reused);
        if (block_registry_unpublish_drained(reused)) {
            (void)block_device_deactivate(
                &backends[BLOCK_REGISTRY_CAPACITY].device);
            (void)block_registry_unpublish_finish(reused);
        }
    }

    return ok && block_registry_live_count() == 0;
}
