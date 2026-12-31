#include <manson/storage.h>
#include <manson/block_registry.h>
#include <manson/volume.h>
#include <manson/gpt.h>
#include <manson/virtio_blk.h>
#include <manson/ahci.h>
#include <manson/pci.h>
#include <manson/cpu.h>
#include <manson/log.h>
#include <manson/print.h>
#include <manson/string.h>
#include <manson/vfs.h>

#define STORAGE_MAX_VIRTIO_BLOCK 8U
#define STORAGE_MAX_AHCI_DISKS 8U

struct storage_virtio_owner {
    struct virtio_blk_device device;
    struct block_handle handle;
    bool published;
    bool dying;
};

struct storage_ahci_owner {
    struct ahci_disk_device device;
    struct block_handle handle;
    bool published;
    bool dying;
};

struct storage_volume_owner {
    struct volume_handle handle;
    bool published;
    bool dying;
};

static struct storage_virtio_owner virtio_devices[STORAGE_MAX_VIRTIO_BLOCK];
static struct storage_ahci_owner ahci_devices[STORAGE_MAX_AHCI_DISKS];
static struct storage_volume_owner volume_devices[VOLUME_REGISTRY_CAPACITY];
static size_t virtio_count;
static size_t ahci_count;
static size_t volume_count;
static size_t whole_volume_count;
static size_t gpt_volume_count;
static bool storage_active;

static struct block_identity pci_identity(
        enum block_backend_type backend, const struct pci_device *device,
        uint32_t target) {
    return (struct block_identity) {
        .backend = backend,
        .topology = {
            .type = BLOCK_TOPOLOGY_PCI,
            .target = target,
            .segment = device->segment,
            .bus = device->bus,
            .device = device->device,
            .function = device->function,
        },
    };
}

static bool unpublish_virtio(struct storage_virtio_owner *owner) {
    if (!owner->published) return true;
    if (!owner->dying) {
        if (!block_registry_unpublish_begin(owner->handle)) return false;
        owner->dying = true;
    }
    if (!block_registry_unpublish_drained(owner->handle)) return false;
    if (!virtio_blk_close(&owner->device)) return false;
    if (!block_registry_unpublish_finish(owner->handle)) return false;
    memset(owner, 0, sizeof(*owner));
    return true;
}

static bool unpublish_ahci(struct storage_ahci_owner *owner) {
    if (!owner->published) return true;
    if (!owner->dying) {
        if (!block_registry_unpublish_begin(owner->handle)) return false;
        owner->dying = true;
    }
    if (!block_registry_unpublish_drained(owner->handle)) return false;
    if (!ahci_disk_close(&owner->device)) return false;
    if (!block_registry_unpublish_finish(owner->handle)) return false;
    memset(owner, 0, sizeof(*owner));
    return true;
}

static bool unpublish_volumes(void) {
    for (size_t i = 0; i < volume_count; i++) {
        struct storage_volume_owner *owner = &volume_devices[i];
        if (owner->published && !owner->dying) {
            if (!volume_unpublish_begin(owner->handle)) return false;
            owner->dying = true;
        }
    }
    for (size_t i = 0; i < volume_count; i++)
        if (volume_devices[i].published &&
            !volume_unpublish_drained(volume_devices[i].handle))
            return false;
    for (size_t i = volume_count; i > 0; i--) {
        struct storage_volume_owner *owner = &volume_devices[i - 1U];
        if (owner->published && !volume_unpublish_finish(owner->handle))
            return false;
        memset(owner, 0, sizeof(*owner));
    }
    volume_count = 0;
    return true;
}

static bool storage_rollback(void) {
    bool ok = unpublish_volumes();
    if (!ok) return false;
    for (size_t i = 0; i < virtio_count; i++)
        ok = unpublish_virtio(&virtio_devices[i]) && ok;
    for (size_t i = 0; i < ahci_count; i++)
        ok = unpublish_ahci(&ahci_devices[i]) && ok;
    if (ok) {
        virtio_count = 0;
        ahci_count = 0;
        whole_volume_count = 0;
        gpt_volume_count = 0;
        storage_active = false;
    }
    return ok;
}

bool storage_init(void) {
    if (storage_active) return true;
    if (virtio_count || ahci_count || volume_count || whole_volume_count ||
        gpt_volume_count)
        return false;
    memset(virtio_devices, 0, sizeof(virtio_devices));
    memset(ahci_devices, 0, sizeof(ahci_devices));
    memset(volume_devices, 0, sizeof(volume_devices));

    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci_device = pci_device_at(i);
        if (!virtio_blk_pci_device_supported(pci_device)) continue;
        if (virtio_count == ARRAY_LEN(virtio_devices)) goto fail;

        struct storage_virtio_owner *owner =
            &virtio_devices[virtio_count];
        if (!virtio_blk_open(pci_device, &owner->device)) goto fail;
        struct block_identity identity = pci_identity(
            BLOCK_BACKEND_VIRTIO, pci_device, BLOCK_TOPOLOGY_NO_TARGET);
        if (!block_registry_publish(
                virtio_blk_block_device(&owner->device),
                &identity, &owner->handle)) {
            if (!virtio_blk_close(&owner->device))
                panic("storage rollback lost virtio-blk ownership");
            goto fail;
        }
        owner->published = true;
        virtio_count++;
    }

    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci_device = pci_device_at(i);
        if (!ahci_pci_device_supported(pci_device)) continue;
        if (ahci_count == ARRAY_LEN(ahci_devices)) goto fail;

        struct storage_ahci_owner *owner = &ahci_devices[ahci_count];
        enum ahci_disk_open_result result = ahci_disk_open(
            pci_device, cpu_id(), &owner->device);
        if (result == AHCI_DISK_OPEN_NO_DEVICE) continue;
        if (result != AHCI_DISK_OPEN_READY) goto fail;

        struct block_identity identity = pci_identity(
            BLOCK_BACKEND_AHCI, pci_device, owner->device.port);
        if (!block_registry_publish(
                ahci_disk_block_device(&owner->device),
                &identity, &owner->handle)) {
            if (!ahci_disk_close(&owner->device))
                panic("storage rollback lost AHCI disk ownership");
            goto fail;
        }
        owner->published = true;
        ahci_count++;
    }

    static struct block_publication_info blocks[BLOCK_REGISTRY_CAPACITY];
    size_t block_count = block_registry_snapshot(blocks, ARRAY_LEN(blocks));
    if (block_count != virtio_count + ahci_count ||
        block_count > ARRAY_LEN(volume_devices))
        goto fail;
    for (size_t i = 0; i < block_count; i++) {
        struct storage_volume_owner *owner = &volume_devices[volume_count];
        if (!volume_publish_whole(blocks[i].handle, &owner->handle))
            goto fail;
        owner->published = true;
        volume_count++;
        whole_volume_count++;
    }

    static struct volume_handle discovered[VOLUME_REGISTRY_CAPACITY];
    for (size_t i = 0; i < whole_volume_count; i++) {
        size_t discovered_count = 0;
        struct gpt_discovery_report report;
        enum gpt_discovery_result result = gpt_discover_and_publish(
            volume_devices[i].handle, discovered,
            ARRAY_LEN(volume_devices) - volume_count,
            &discovered_count, &report);
        KINFO("gpt", "parent=volume%u:%llu result=%s reason=%s partitions=%llu",
              volume_devices[i].handle.index,
              (unsigned long long)volume_devices[i].handle.generation,
              gpt_discovery_result_name(result), report.reason,
              (unsigned long long)report.partition_count);
        if (gpt_discovery_is_fatal(result)) goto fail;
        if (result != GPT_DISCOVERY_VALID) continue;
        if (discovered_count > ARRAY_LEN(volume_devices) - volume_count)
            goto fail;
        for (size_t child = 0; child < discovered_count; child++) {
            struct storage_volume_owner *owner =
                &volume_devices[volume_count++];
            owner->handle = discovered[child];
            owner->published = true;
            gpt_volume_count++;
        }
    }

    storage_active = true;
    KINFO("block", "published=%llu virtio=%llu ahci=%llu",
          (unsigned long long)(virtio_count + ahci_count),
          (unsigned long long)virtio_count,
          (unsigned long long)ahci_count);
    KINFO("volume", "published=%llu whole=%llu gpt=%llu",
          (unsigned long long)volume_count,
          (unsigned long long)whole_volume_count,
          (unsigned long long)gpt_volume_count);
    return true;

fail:
    if (!storage_rollback())
        panic("storage initialization rollback lost backend ownership");
    return false;
}

bool storage_shutdown(void) {
    if (!storage_active) return false;

    if (!vfs_unmount_storage()) return false;
    if (!unpublish_volumes()) return false;

    /* First hide every device, then wait for the complete pin set to drain. */
    for (size_t i = 0; i < virtio_count; i++) {
        struct storage_virtio_owner *owner = &virtio_devices[i];
        if (!owner->dying) {
            if (!block_registry_unpublish_begin(owner->handle)) return false;
            owner->dying = true;
        }
    }
    for (size_t i = 0; i < ahci_count; i++) {
        struct storage_ahci_owner *owner = &ahci_devices[i];
        if (!owner->dying) {
            if (!block_registry_unpublish_begin(owner->handle)) return false;
            owner->dying = true;
        }
    }

    for (size_t i = 0; i < virtio_count; i++)
        if (!block_registry_unpublish_drained(virtio_devices[i].handle))
            return false;
    for (size_t i = 0; i < ahci_count; i++)
        if (!block_registry_unpublish_drained(ahci_devices[i].handle))
            return false;

    return storage_rollback();
}

bool storage_selftest(void) {
    static struct block_publication_info entries[BLOCK_REGISTRY_CAPACITY];
    if (!storage_active) return false;
    size_t expected = virtio_count + ahci_count;
    size_t count = block_registry_snapshot(entries, ARRAY_LEN(entries));
    if (count != expected || block_registry_live_count() != expected)
        return false;

    for (size_t i = 0; i < virtio_count; i++) {
        struct block_reference reference = {0};
        if (!block_registry_open(virtio_devices[i].handle, &reference))
            return false;
        bool matches = reference.device ==
            virtio_blk_block_device(&virtio_devices[i].device);
        bool closed = block_registry_close(&reference);
        if (!matches || !closed) return false;
    }
    for (size_t i = 0; i < ahci_count; i++) {
        struct block_reference reference = {0};
        if (!block_registry_open(ahci_devices[i].handle, &reference))
            return false;
        bool matches = reference.device ==
            ahci_disk_block_device(&ahci_devices[i].device);
        bool closed = block_registry_close(&reference);
        if (!matches || !closed) return false;
    }

    size_t seen_virtio = 0;
    size_t seen_ahci = 0;
    for (size_t i = 0; i < count; i++) {
        const struct block_publication_info *entry = &entries[i];
        if (!entry->handle.generation ||
            entry->identity.topology.type != BLOCK_TOPOLOGY_PCI ||
            entry->identity.topology.device >= 32U ||
            entry->identity.topology.function >= 8U ||
            !entry->capacity_blocks || !entry->logical_block_size)
            return false;
        if (entry->identity.backend == BLOCK_BACKEND_VIRTIO) seen_virtio++;
        else if (entry->identity.backend == BLOCK_BACKEND_AHCI) seen_ahci++;
        else return false;
    }
    if (seen_virtio != virtio_count || seen_ahci != ahci_count)
        return false;

    static struct volume_info volume_entries[VOLUME_REGISTRY_CAPACITY];
    size_t volumes_seen = volume_snapshot(
        volume_entries, ARRAY_LEN(volume_entries));
    if (whole_volume_count != expected ||
        volume_count != whole_volume_count + gpt_volume_count ||
        volumes_seen != volume_count || volume_live_count() != volume_count)
        return false;
    size_t whole_seen = 0;
    size_t gpt_seen = 0;
    for (size_t i = 0; i < volumes_seen; i++) {
        const struct volume_info *volume = &volume_entries[i];
        if (!volume->block_count || !volume->handle.generation ||
            !volume->parent.generation)
            return false;
        if (volume->kind == VOLUME_WHOLE_DISK) {
            if (volume->first_lba) return false;
            whole_seen++;
        } else if (volume->kind == VOLUME_GPT_PARTITION) {
            if (!volume->first_lba) return false;
            gpt_seen++;
        } else {
            return false;
        }
        struct volume_reference reference = {0};
        if (!volume_open(volume->handle, &reference)) return false;
        bool matches = reference.device->capacity_blocks ==
                       volume->block_count;
        bool closed = volume_close(&reference);
        if (!matches || !closed) return false;
    }
    if (whole_seen != whole_volume_count || gpt_seen != gpt_volume_count)
        return false;

    kprintf("TEST-DIAG block.publication live=%llu virtio=%llu ahci=%llu "
            "handles=stable pins=drained volumes=%llu whole=%llu gpt=%llu\n",
            (unsigned long long)count,
            (unsigned long long)seen_virtio,
            (unsigned long long)seen_ahci,
            (unsigned long long)volumes_seen,
            (unsigned long long)whole_seen,
            (unsigned long long)gpt_seen);
    return true;
}

void storage_print_devices(void) {
    static struct block_publication_info entries[BLOCK_REGISTRY_CAPACITY];
    size_t count = block_registry_snapshot(entries, ARRAY_LEN(entries));
    kprintf("published block devices: %llu\n", (unsigned long long)count);
    for (size_t i = 0; i < count; i++) {
        const struct block_publication_info *entry = &entries[i];
        kprintf("block%u:%llu backend=%s capacity=%llu sector=%u %s "
                "flush=%s",
                entry->handle.index,
                (unsigned long long)entry->handle.generation,
                block_backend_name(entry->identity.backend),
                (unsigned long long)entry->capacity_blocks,
                entry->logical_block_size,
                entry->read_only ? "ro" : "rw",
                entry->flush_supported ? "yes" : "no");
        if (entry->identity.topology.type == BLOCK_TOPOLOGY_PCI) {
            kprintf(" pci=%04x:%02x:%02x.%u",
                    entry->identity.topology.segment,
                    entry->identity.topology.bus,
                    entry->identity.topology.device,
                    entry->identity.topology.function);
            if (entry->identity.topology.target != BLOCK_TOPOLOGY_NO_TARGET)
                kprintf(" target=%u", entry->identity.topology.target);
        }
        kprintf("\n");
    }
}

void storage_print_volumes(void) {
    volume_print_all();
}
