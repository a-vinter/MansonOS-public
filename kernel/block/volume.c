#include <manson/volume.h>
#include <manson/spinlock.h>
#include <manson/string.h>
#include <manson/print.h>

enum volume_slot_state {
    VOLUME_SLOT_FREE = 0,
    VOLUME_SLOT_LIVE,
    VOLUME_SLOT_DYING,
};

struct volume_slot {
    struct block_device adapter;
    struct block_reference parent;
    struct volume_gpt_metadata gpt;
    struct block_handle parent_handle;
    uint64_t first_lba;
    uint64_t block_count;
    uint64_t generation;
    uint32_t references;
    enum volume_kind kind;
    enum volume_slot_state state;
    bool teardown_started;
};

static spinlock_t volume_lock = SPINLOCK_INIT;
static struct volume_slot volumes[VOLUME_REGISTRY_CAPACITY];

static bool block_handle_equal(struct block_handle left,
                               struct block_handle right) {
    return left.index == right.index && left.generation == right.generation;
}

static bool guid_zero(const struct volume_guid *guid) {
    if (!guid) return true;
    for (size_t i = 0; i < sizeof(guid->bytes); i++)
        if (guid->bytes[i]) return false;
    return true;
}

static bool handle_valid_locked(struct volume_handle handle,
                                enum volume_slot_state state,
                                struct volume_slot **slot_out) {
    if (handle.index >= VOLUME_REGISTRY_CAPACITY || !handle.generation)
        return false;
    struct volume_slot *slot = &volumes[handle.index];
    if (slot->state != state || slot->generation != handle.generation)
        return false;
    if (slot_out) *slot_out = slot;
    return true;
}

static bool volume_add(void *context, const struct block_request *request) {
    struct volume_slot *slot = context;
    if (!slot || !request || !slot->parent.active || !slot->parent.device ||
        !slot->adapter.active || !slot->block_count)
        return false;

    struct block_request translated = *request;
    if (request->operation != BLOCK_FLUSH) {
        uint32_t sector = slot->adapter.logical_block_size;
        if (!sector || !request->payload_bytes ||
            request->payload_bytes % sector)
            return false;
        uint64_t blocks = request->payload_bytes / sector;
        if (!blocks || blocks > slot->block_count ||
            request->lba > slot->block_count - blocks ||
            slot->first_lba > UINT64_MAX - request->lba ||
            blocks > slot->parent.device->capacity_blocks)
            return false;
        translated.lba = slot->first_lba + request->lba;
        if (translated.lba > slot->parent.device->capacity_blocks - blocks)
            return false;
    }
    return block_device_add(slot->parent.device, &translated);
}

static bool volume_kick(void *context) {
    struct volume_slot *slot = context;
    return slot && slot->parent.active && slot->parent.device &&
           block_device_kick(slot->parent.device);
}

static enum block_completion_state volume_poll(
        void *context, struct block_completion *completion) {
    struct volume_slot *slot = context;
    if (!slot || !slot->parent.active || !slot->parent.device)
        return BLOCK_COMPLETION_ERROR;
    return block_device_poll(slot->parent.device, completion);
}

static enum block_completion_state volume_wait(
        void *context, uint64_t timeout_ns,
        struct block_completion *completion) {
    struct volume_slot *slot = context;
    if (!slot || !slot->parent.active || !slot->parent.device)
        return BLOCK_COMPLETION_ERROR;
    return block_device_wait(slot->parent.device, timeout_ns, completion);
}

static const struct block_device_ops volume_ops = {
    .add = volume_add,
    .kick = volume_kick,
    .poll = volume_poll,
    .wait = volume_wait,
};

static bool metadata_valid(enum volume_kind kind,
                           const struct volume_gpt_metadata *metadata) {
    if (kind == VOLUME_WHOLE_DISK)
        return !metadata;
    return kind == VOLUME_GPT_PARTITION && metadata &&
           !guid_zero(&metadata->type_guid) &&
           !guid_zero(&metadata->unique_guid);
}

static bool publish_volume(
        struct block_handle parent_handle, enum volume_kind kind,
        uint64_t first_lba, uint64_t block_count,
        const struct volume_gpt_metadata *metadata,
        struct volume_handle *handle) {
    if (!handle || !parent_handle.generation ||
        (kind != VOLUME_WHOLE_DISK && !block_count) ||
        !metadata_valid(kind, metadata))
        return false;

    struct block_reference parent = {0};
    if (!block_registry_open(parent_handle, &parent)) return false;
    struct block_device *parent_device = parent.device;
    if (!parent_device) {
        (void)block_registry_close(&parent);
        return false;
    }
    if (kind == VOLUME_WHOLE_DISK) {
        first_lba = 0;
        block_count = parent_device->capacity_blocks;
    }
    bool range_valid = parent_device && parent_device->active &&
        block_count <= parent_device->capacity_blocks &&
        first_lba <= parent_device->capacity_blocks - block_count;
    bool whole_valid = parent_device &&
        (kind != VOLUME_WHOLE_DISK ||
         (!first_lba && block_count == parent_device->capacity_blocks));
    if (!range_valid || !whole_valid) {
        (void)block_registry_close(&parent);
        return false;
    }

    uint64_t flags = spin_lock_irqsave(&volume_lock);
    size_t free_slot = VOLUME_REGISTRY_CAPACITY;
    bool duplicate = false;
    for (size_t i = 0; i < VOLUME_REGISTRY_CAPACITY; i++) {
        const struct volume_slot *slot = &volumes[i];
        if (slot->state == VOLUME_SLOT_FREE) {
            if (free_slot == VOLUME_REGISTRY_CAPACITY) free_slot = i;
            continue;
        }
        if (block_handle_equal(slot->parent_handle, parent_handle) &&
            slot->kind == kind && slot->first_lba == first_lba &&
            slot->block_count == block_count)
            duplicate = true;
    }

    bool ok = !duplicate && free_slot != VOLUME_REGISTRY_CAPACITY;
    if (ok) {
        struct volume_slot *slot = &volumes[free_slot];
        uint64_t generation = slot->generation + 1U;
        if (!generation) generation++;
        *slot = (struct volume_slot) {
            .parent = parent,
            .parent_handle = parent_handle,
            .first_lba = first_lba,
            .block_count = block_count,
            .generation = generation,
            .kind = kind,
        };
        if (metadata) slot->gpt = *metadata;
        ok = block_device_init(
            &slot->adapter, &volume_ops, slot, block_count,
            parent_device->logical_block_size, parent_device->read_only,
            parent_device->flush_supported);
        if (ok) {
            slot->state = VOLUME_SLOT_LIVE;
            *handle = (struct volume_handle) {
                .index = (uint32_t)free_slot,
                .generation = generation,
            };
        } else {
            uint64_t preserved = slot->generation;
            *slot = (struct volume_slot){ .generation = preserved };
        }
    }
    spin_unlock_irqrestore(&volume_lock, flags);

    if (!ok && !block_registry_close(&parent))
        return false;
    return ok;
}

bool volume_publish_whole(struct block_handle parent,
                          struct volume_handle *handle) {
    return publish_volume(parent, VOLUME_WHOLE_DISK, 0, 0, NULL, handle);
}

bool volume_publish_gpt(struct block_handle parent, uint64_t first_lba,
                        uint64_t block_count,
                        const struct volume_gpt_metadata *metadata,
                        struct volume_handle *handle) {
    return publish_volume(parent, VOLUME_GPT_PARTITION,
                          first_lba, block_count, metadata, handle);
}

bool volume_open(struct volume_handle handle,
                 struct volume_reference *reference) {
    if (!reference || reference->active) return false;
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    struct volume_slot *slot;
    bool ok = handle_valid_locked(handle, VOLUME_SLOT_LIVE, &slot) &&
              slot->references != UINT32_MAX && slot->adapter.active &&
              slot->parent.active;
    if (ok) {
        slot->references++;
        *reference = (struct volume_reference) {
            .device = &slot->adapter,
            .handle = handle,
            .active = true,
        };
    }
    spin_unlock_irqrestore(&volume_lock, flags);
    return ok;
}

bool volume_close(struct volume_reference *reference) {
    if (!reference || !reference->active || !reference->device)
        return false;
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    struct volume_slot *slot = NULL;
    bool live = handle_valid_locked(reference->handle,
                                    VOLUME_SLOT_LIVE, &slot);
    bool dying = !live && handle_valid_locked(reference->handle,
                                              VOLUME_SLOT_DYING, &slot);
    bool ok = (live || dying) && !slot->teardown_started &&
              reference->device == &slot->adapter && slot->references;
    if (ok) {
        slot->references--;
        *reference = (struct volume_reference){0};
    }
    spin_unlock_irqrestore(&volume_lock, flags);
    return ok;
}

bool volume_unpublish_begin(struct volume_handle handle) {
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    struct volume_slot *slot;
    bool ok = handle_valid_locked(handle, VOLUME_SLOT_LIVE, &slot);
    if (ok) slot->state = VOLUME_SLOT_DYING;
    spin_unlock_irqrestore(&volume_lock, flags);
    return ok;
}

bool volume_unpublish_drained(struct volume_handle handle) {
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    struct volume_slot *slot;
    bool ok = handle_valid_locked(handle, VOLUME_SLOT_DYING, &slot) &&
              !slot->teardown_started && slot->references == 0;
    spin_unlock_irqrestore(&volume_lock, flags);
    return ok;
}

bool volume_unpublish_finish(struct volume_handle handle) {
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    struct volume_slot *slot;
    bool ok = handle_valid_locked(handle, VOLUME_SLOT_DYING, &slot) &&
              !slot->teardown_started && slot->references == 0 &&
              slot->adapter.active && slot->parent.active;
    if (ok) slot->teardown_started = true;
    spin_unlock_irqrestore(&volume_lock, flags);
    if (!ok) return false;

    if (!block_device_deactivate(&slot->adapter) ||
        !block_registry_close(&slot->parent))
        return false;

    flags = spin_lock_irqsave(&volume_lock);
    ok = handle_valid_locked(handle, VOLUME_SLOT_DYING, &slot) &&
         slot->teardown_started && slot->references == 0 &&
         !slot->adapter.active && !slot->parent.active;
    if (ok) {
        uint64_t generation = slot->generation;
        *slot = (struct volume_slot){ .generation = generation };
    }
    spin_unlock_irqrestore(&volume_lock, flags);
    return ok;
}

static void fill_info(size_t index, const struct volume_slot *slot,
                      struct volume_info *info) {
    *info = (struct volume_info) {
        .handle = {
            .index = (uint32_t)index,
            .generation = slot->generation,
        },
        .kind = slot->kind,
        .parent = slot->parent_handle,
        .first_lba = slot->first_lba,
        .block_count = slot->block_count,
        .logical_block_size = slot->adapter.logical_block_size,
        .read_only = slot->adapter.read_only,
        .flush_supported = slot->adapter.flush_supported,
        .gpt = slot->gpt,
    };
}

bool volume_get_info(struct volume_handle handle, struct volume_info *info) {
    if (!info) return false;
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    struct volume_slot *slot;
    bool ok = handle_valid_locked(handle, VOLUME_SLOT_LIVE, &slot);
    if (ok) fill_info(handle.index, slot, info);
    spin_unlock_irqrestore(&volume_lock, flags);
    return ok;
}

size_t volume_snapshot(struct volume_info *entries, size_t capacity) {
    if (!entries && capacity) return 0;
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    size_t copied = 0;
    for (size_t i = 0; i < VOLUME_REGISTRY_CAPACITY; i++) {
        const struct volume_slot *slot = &volumes[i];
        if (slot->state != VOLUME_SLOT_LIVE) continue;
        if (copied < capacity) fill_info(i, slot, &entries[copied++]);
    }
    spin_unlock_irqrestore(&volume_lock, flags);
    return copied;
}

size_t volume_live_count(void) {
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    size_t count = 0;
    for (size_t i = 0; i < VOLUME_REGISTRY_CAPACITY; i++)
        if (volumes[i].state == VOLUME_SLOT_LIVE) count++;
    spin_unlock_irqrestore(&volume_lock, flags);
    return count;
}

static size_t volume_occupied_count(void) {
    uint64_t flags = spin_lock_irqsave(&volume_lock);
    size_t count = 0;
    for (size_t i = 0; i < VOLUME_REGISTRY_CAPACITY; i++)
        if (volumes[i].state != VOLUME_SLOT_FREE) count++;
    spin_unlock_irqrestore(&volume_lock, flags);
    return count;
}

const char *volume_kind_name(enum volume_kind kind) {
    if (kind == VOLUME_WHOLE_DISK) return "whole";
    if (kind == VOLUME_GPT_PARTITION) return "gpt";
    return "invalid";
}

static void print_guid(const struct volume_guid *guid) {
    const uint8_t *b = guid->bytes;
    kprintf("%02x%02x%02x%02x-%02x%02x-%02x%02x-"
            "%02x%02x-%02x%02x%02x%02x%02x%02x",
            b[3], b[2], b[1], b[0], b[5], b[4], b[7], b[6],
            b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void print_name(const uint16_t name[VOLUME_GPT_NAME_UNITS]) {
    bool any = false;
    for (size_t i = 0; i < VOLUME_GPT_NAME_UNITS && name[i]; i++) {
        uint16_t unit = name[i];
        char c = unit >= 0x21U && unit <= 0x7eU && unit != '"'
            ? (char)unit : '_';
        kprintf("%c", c);
        any = true;
    }
    if (!any) kprintf("-");
}

void volume_print_all(void) {
    static struct volume_info entries[VOLUME_REGISTRY_CAPACITY];
    size_t count = volume_snapshot(entries, ARRAY_LEN(entries));
    kprintf("published volumes: %llu\n", (unsigned long long)count);
    for (size_t i = 0; i < count; i++) {
        const struct volume_info *entry = &entries[i];
        kprintf("volume%u:%llu kind=%s parent=block%u:%llu "
                "start=%llu length=%llu sector=%u %s flush=%s",
                entry->handle.index,
                (unsigned long long)entry->handle.generation,
                volume_kind_name(entry->kind), entry->parent.index,
                (unsigned long long)entry->parent.generation,
                (unsigned long long)entry->first_lba,
                (unsigned long long)entry->block_count,
                entry->logical_block_size,
                entry->read_only ? "ro" : "rw",
                entry->flush_supported ? "yes" : "no");
        if (entry->kind == VOLUME_GPT_PARTITION) {
            kprintf(" type=");
            print_guid(&entry->gpt.type_guid);
            kprintf(" id=");
            print_guid(&entry->gpt.unique_guid);
            kprintf(" attrs=%016llx name=",
                    (unsigned long long)entry->gpt.attributes);
            print_name(entry->gpt.name);
        }
        kprintf("\n");
    }
}

struct volume_test_backend {
    struct block_device device;
    struct block_request request;
    bool pending;
};

static bool test_add(void *context, const struct block_request *request) {
    struct volume_test_backend *backend = context;
    if (!backend || !request || backend->pending) return false;
    backend->request = *request;
    backend->pending = true;
    return true;
}

static bool test_kick(void *context) { return context != NULL; }

static enum block_completion_state test_poll(
        void *context, struct block_completion *completion) {
    struct volume_test_backend *backend = context;
    if (!backend || !completion) return BLOCK_COMPLETION_ERROR;
    if (!backend->pending) return BLOCK_COMPLETION_EMPTY;
    *completion = (struct block_completion) {
        .token = backend->request.token,
        .result = BLOCK_RESULT_OK,
        .bytes = backend->request.payload_bytes,
    };
    backend->pending = false;
    return BLOCK_COMPLETION_READY;
}

static enum block_completion_state test_wait(
        void *context, uint64_t timeout_ns,
        struct block_completion *completion) {
    if (!timeout_ns) return BLOCK_COMPLETION_ERROR;
    return test_poll(context, completion);
}

static const struct block_device_ops test_ops = {
    .add = test_add,
    .kick = test_kick,
    .poll = test_poll,
    .wait = test_wait,
};

static const struct block_identity test_identity = {
    .backend = BLOCK_BACKEND_TEST,
    .topology = {
        .type = BLOCK_TOPOLOGY_NONE,
        .target = BLOCK_TOPOLOGY_NO_TARGET,
    },
};

static bool destroy_test_parent(struct volume_test_backend *backend,
                                struct block_handle handle) {
    return block_registry_unpublish_drained(handle) &&
           block_device_deactivate(&backend->device) &&
           block_registry_unpublish_finish(handle);
}

static bool volume_lifecycle_selftest(struct volume_handle *stale_out) {
    static struct volume_test_backend backend;
    memset(&backend, 0, sizeof(backend));
    struct block_handle parent = {0};
    struct volume_handle volume = {0}, ignored = {0};
    struct volume_reference reference = {0}, rejected = {0};
    bool parent_published = false;
    bool parent_dying = false;
    bool volume_published = false;
    bool volume_dying = false;
    bool passed = false;

    if (!stale_out || volume_occupied_count() != 0 ||
        !block_device_init(&backend.device, &test_ops, &backend,
                           128, 512, false, true) ||
        !block_registry_publish(&backend.device, &test_identity, &parent))
        goto cleanup;
    parent_published = true;

    struct volume_gpt_metadata metadata = {
        .type_guid = { .bytes = {1} },
        .unique_guid = { .bytes = {2} },
    };
    if (!volume_publish_gpt(parent, 10, 4, &metadata, &volume))
        goto cleanup;
    volume_published = true;
    if (volume_publish_gpt(parent, 10, 4, &metadata, &ignored) ||
        volume_publish_gpt(parent, UINT64_MAX, 2, &metadata, &ignored) ||
        !volume_open(volume, &reference) ||
        volume_open(volume, &reference))
        goto cleanup;

    uint8_t token = 1;
    struct block_request exact = {
        .operation = BLOCK_READ,
        .lba = 3,
        .payload_device_address = 0x1000,
        .payload_bytes = 512,
        .token = &token,
    };
    struct block_request crossing = exact;
    crossing.payload_bytes = 1024;
    struct block_completion completion;
    if (!block_device_add(reference.device, &exact) ||
        backend.request.lba != 13 ||
        block_device_add(reference.device, &crossing) ||
        !block_device_kick(reference.device) ||
        block_device_wait(reference.device, 1, &completion) !=
            BLOCK_COMPLETION_READY ||
        completion.token != &token || completion.bytes != 512)
        goto cleanup;

    volume_dying = volume_unpublish_begin(volume);
    if (!volume_dying || volume_open(volume, &rejected) ||
        volume_unpublish_drained(volume))
        goto cleanup;
    parent_dying = block_registry_unpublish_begin(parent);
    if (!parent_dying || block_registry_unpublish_drained(parent) ||
        !block_device_add(reference.device, &exact) ||
        !block_device_kick(reference.device) ||
        block_device_poll(reference.device, &completion) !=
            BLOCK_COMPLETION_READY ||
        !volume_close(&reference) ||
        !volume_unpublish_drained(volume) ||
        !volume_unpublish_finish(volume))
        goto cleanup;
    volume_published = false;
    if (!block_registry_unpublish_drained(parent) ||
        !destroy_test_parent(&backend, parent) ||
        volume_open(volume, &rejected))
        goto cleanup;
    parent_published = false;
    *stale_out = volume;
    passed = true;

cleanup:
    if (reference.active) (void)volume_close(&reference);
    if (volume_published) {
        if (!volume_dying) volume_dying = volume_unpublish_begin(volume);
        if (volume_dying && volume_unpublish_drained(volume))
            volume_published = !volume_unpublish_finish(volume);
    }
    if (parent_published) {
        if (!parent_dying)
            parent_dying = block_registry_unpublish_begin(parent);
        if (parent_dying && block_registry_unpublish_drained(parent)) {
            bool deactivated = !backend.device.active ||
                               block_device_deactivate(&backend.device);
            if (deactivated && block_registry_unpublish_finish(parent))
                parent_published = false;
        }
    }
    return passed && !volume_published && !parent_published;
}

static bool volume_reuse_selftest(struct volume_handle stale) {
    static struct volume_test_backend backend;
    memset(&backend, 0, sizeof(backend));
    struct block_handle parent = {0};
    struct volume_handle reused = {0};
    struct volume_reference rejected = {0};
    bool parent_published = false;
    bool volume_published = false;
    bool volume_dying = false;
    bool parent_dying = false;
    bool passed = false;

    if (!block_device_init(&backend.device, &test_ops, &backend,
                           128, 512, false, true) ||
        !block_registry_publish(&backend.device, &test_identity, &parent))
        goto cleanup;
    parent_published = true;
    if (!volume_publish_whole(parent, &reused)) goto cleanup;
    volume_published = true;
    if (reused.index != stale.index || reused.generation == stale.generation ||
        volume_open(stale, &rejected))
        goto cleanup;
    volume_dying = volume_unpublish_begin(reused);
    if (!volume_dying || !volume_unpublish_drained(reused) ||
        !volume_unpublish_finish(reused))
        goto cleanup;
    volume_published = false;
    parent_dying = block_registry_unpublish_begin(parent);
    if (!parent_dying || !destroy_test_parent(&backend, parent)) goto cleanup;
    parent_published = false;
    passed = true;

cleanup:
    if (volume_published) {
        if (!volume_dying) volume_dying = volume_unpublish_begin(reused);
        if (volume_dying && volume_unpublish_drained(reused))
            volume_published = !volume_unpublish_finish(reused);
    }
    if (parent_published) {
        if (!parent_dying)
            parent_dying = block_registry_unpublish_begin(parent);
        if (parent_dying && block_registry_unpublish_drained(parent)) {
            bool deactivated = !backend.device.active ||
                               block_device_deactivate(&backend.device);
            if (deactivated && block_registry_unpublish_finish(parent))
                parent_published = false;
        }
    }
    return passed && !volume_published && !parent_published;
}

static bool volume_capacity_selftest(void) {
    static struct volume_test_backend backend;
    static struct volume_handle handles[VOLUME_REGISTRY_CAPACITY];
    static bool dying[VOLUME_REGISTRY_CAPACITY];
    memset(&backend, 0, sizeof(backend));
    memset(handles, 0, sizeof(handles));
    memset(dying, 0, sizeof(dying));
    struct block_handle parent = {0};
    bool parent_published = false;
    bool parent_dying = false;
    bool passed = false;
    size_t published = 0;

    if (!block_device_init(&backend.device, &test_ops, &backend,
                           128, 512, false, true) ||
        !block_registry_publish(&backend.device, &test_identity, &parent))
        goto cleanup;
    parent_published = true;

    struct volume_gpt_metadata metadata = {
        .type_guid = { .bytes = {1} },
    };
    for (size_t i = 0; i < VOLUME_REGISTRY_CAPACITY; i++) {
        metadata.unique_guid.bytes[0] = (uint8_t)(i + 1U);
        if (!volume_publish_gpt(parent, i, 1, &metadata, &handles[i]))
            goto cleanup;
        published++;
    }
    struct volume_handle extra;
    metadata.unique_guid.bytes[0] = 0xee;
    if (volume_live_count() != VOLUME_REGISTRY_CAPACITY ||
        volume_publish_gpt(parent, 100, 1, &metadata, &extra))
        goto cleanup;
    parent_dying = block_registry_unpublish_begin(parent);
    if (!parent_dying || block_registry_unpublish_drained(parent))
        goto cleanup;
    for (size_t i = 0; i < published; i++) {
        dying[i] = volume_unpublish_begin(handles[i]);
        if (!dying[i]) goto cleanup;
    }
    for (size_t i = published; i > 0; i--) {
        size_t index = i - 1U;
        if (!volume_unpublish_drained(handles[index]) ||
            !volume_unpublish_finish(handles[index]))
            goto cleanup;
        dying[index] = false;
        published--;
    }
    if (!block_registry_unpublish_drained(parent) ||
        !destroy_test_parent(&backend, parent))
        goto cleanup;
    parent_published = false;
    passed = true;

cleanup:
    for (size_t i = 0; i < published; i++) {
        if (!dying[i]) dying[i] = volume_unpublish_begin(handles[i]);
    }
    for (size_t i = published; i > 0; i--) {
        size_t index = i - 1U;
        if (dying[index] && volume_unpublish_drained(handles[index]) &&
            volume_unpublish_finish(handles[index]))
            dying[index] = false;
    }
    bool volumes_clean = volume_occupied_count() == 0;
    if (parent_published) {
        if (!parent_dying)
            parent_dying = block_registry_unpublish_begin(parent);
        if (parent_dying && block_registry_unpublish_drained(parent)) {
            bool deactivated = !backend.device.active ||
                               block_device_deactivate(&backend.device);
            if (deactivated && block_registry_unpublish_finish(parent))
                parent_published = false;
        }
    }
    return passed && volumes_clean && !parent_published;
}

bool volume_registry_selftest(void) {
    struct volume_handle stale;
    return volume_lifecycle_selftest(&stale) &&
           volume_reuse_selftest(stale) &&
           volume_capacity_selftest() && volume_occupied_count() == 0;
}
