#ifndef MANSON_AHCI_H
#define MANSON_AHCI_H

#include <manson/types.h>
#include <manson/pci.h>
#include <manson/mmio.h>
#include <manson/dma.h>
#include <manson/msi.h>
#include <manson/completion.h>
#include <manson/block.h>

#define AHCI_MAX_PORTS 32U

struct ahci_irq;

struct ahci_port {
    uint32_t command;
    uint32_t sata_status;
    uint32_t signature;
    uint32_t task_file_data;
    uint8_t index;
    bool implemented;
    bool link_active;
    bool sata_device;
};

/*
 * The controller object owns the PCI claim and ABAR mapping while active.
 * Per-port DMA/engine ownership lives in ahci_port_dma; controller close
 * rejects surviving children. BIOS/OS ownership, once requested, deliberately
 * remains with the OS until
 * platform reset as required by AHCI 1.3.1 section 10.6.
 */
struct ahci_controller {
    struct pci_device_claim claim;
    struct pci_bar abar_resource;
    struct mmio_region abar;
    const struct pci_device *device;
    struct ahci_irq *irq_owner;
    struct ahci_port ports[AHCI_MAX_PORTS];
    uint32_t capability;
    uint32_t global_control;
    uint32_t ports_implemented;
    uint32_t version;
    uint32_t capability2;
    uint32_t active_dma_ports;
    uint16_t original_pci_command;
    uint8_t reported_port_count;
    uint8_t command_slot_count;
    uint8_t implemented_port_count;
    uint8_t active_link_count;
    uint8_t sata_device_count;
    bool supports_64bit_dma;
    bool supports_msi;
    bool supports_msix;
    bool bios_handoff_supported;
    bool bios_handoff_forced;
    bool reset_attempted;
    bool reset_completed;
    bool command_saved;
    bool active;
};

struct ahci_irq {
    struct ahci_controller *controller;
    struct pci_msi msi;
    struct pci_msi_vector vector;
    _Atomic uint32_t hits;
    _Atomic uint32_t global_status;
    _Atomic uint32_t port_status[AHCI_MAX_PORTS];
    struct completion port_completion[AHCI_MAX_PORTS];
    uint32_t enabled_ports;
    bool active;
};

struct ahci_port_dma {
    struct ahci_controller *controller;
    struct dma_allocation command_list;
    struct dma_allocation received_fis;
    struct dma_allocation command_table;
    uint8_t port;
    uint8_t command_slot;
    uint8_t received_fis_type;
    bool command_engine_started;
    /*
     * PxSIG can be absent after an HBA reset until receive-FIS ownership is
     * established.  An unclassified active link may issue IDENTIFY only;
     * ordinary I/O remains disabled until ATA class is proven by PxSIG or
     * validated IDENTIFY data.
     */
    bool ata_classified;
    bool active;
};

enum ahci_request_state {
    AHCI_REQUEST_IDLE = 0,
    AHCI_REQUEST_QUEUED,
    AHCI_REQUEST_IN_FLIGHT,
};

enum ahci_request_result {
    AHCI_REQUEST_OK = 0,
    AHCI_REQUEST_IOERR,
    AHCI_REQUEST_TRANSPORT,
};

enum ahci_request_completion_state {
    AHCI_REQUEST_COMPLETION_ERROR = -1,
    AHCI_REQUEST_COMPLETION_EMPTY = 0,
    AHCI_REQUEST_COMPLETION_READY = 1,
};

struct ahci_request_completion {
    void *token;
    enum ahci_request_result result;
    uint32_t bytes;
};

struct ahci_request_engine {
    struct ahci_port_dma *dma;
    struct ahci_irq *irq;
    void *token;
    uint64_t lba;
    uint64_t payload_device_address;
    uint32_t payload_bytes;
    enum ahci_request_state state;
    bool active;
};

struct ahci_block_device {
    struct block_device block;
    struct ahci_request_engine engine;
    uint64_t capacity_sectors;
    bool active;
};

enum ahci_disk_open_result {
    AHCI_DISK_OPEN_ERROR = -1,
    AHCI_DISK_OPEN_NO_DEVICE = 0,
    AHCI_DISK_OPEN_READY = 1,
};

/*
 * Production ownership aggregate for the current single-disk-per-HBA v1
 * driver.  Device discovery is based on PCI class + SATA link + IDENTIFY;
 * the destructive selftest fixture tag is intentionally not part of it.
 */
struct ahci_disk_device {
    struct ahci_controller controller;
    struct ahci_port_dma dma;
    struct ahci_irq irq;
    struct ahci_block_device block;
    const struct pci_device *pci_device;
    uint8_t port;
    bool active;
};

bool ahci_pci_device_supported(const struct pci_device *device);
bool ahci_controller_open(const struct pci_device *device,
                          struct ahci_controller *controller);
bool ahci_controller_refresh(struct ahci_controller *controller);

bool ahci_irq_open(struct ahci_controller *controller, uint32_t target_cpu,
                   struct ahci_irq *irq);
bool ahci_irq_enable_port(struct ahci_irq *irq, uint8_t port,
                          uint32_t interrupt_mask);
uint32_t ahci_irq_hits(const struct ahci_irq *irq);
uint32_t ahci_irq_take_port_status(struct ahci_irq *irq, uint8_t port);
bool ahci_irq_close(struct ahci_irq *irq);

bool ahci_port_dma_open(struct ahci_controller *controller, uint8_t port,
                        struct ahci_port_dma *dma);
bool ahci_port_dma_close(struct ahci_port_dma *dma);

bool ahci_request_engine_init(struct ahci_request_engine *engine,
                              struct ahci_port_dma *dma,
                              struct ahci_irq *irq);
bool ahci_request_add_read(struct ahci_request_engine *engine,
                           uint64_t lba,
                           uint64_t payload_device_address,
                           uint32_t payload_bytes,
                           void *token);
bool ahci_request_add_write(struct ahci_request_engine *engine,
                            uint64_t lba,
                            uint64_t payload_device_address,
                            uint32_t payload_bytes,
                            void *token);
bool ahci_request_add_flush(struct ahci_request_engine *engine,
                            void *token);
bool ahci_request_kick(struct ahci_request_engine *engine);
enum ahci_request_completion_state ahci_request_poll(
    struct ahci_request_engine *engine,
    struct ahci_request_completion *completion);
enum ahci_request_completion_state ahci_request_wait(
    struct ahci_request_engine *engine, uint64_t timeout_ns,
    struct ahci_request_completion *completion);
bool ahci_request_engine_close(struct ahci_request_engine *engine);

bool ahci_block_init(struct ahci_block_device *device,
                     struct ahci_port_dma *dma,
                     struct ahci_irq *irq,
                     uint64_t capacity_sectors,
                     uint32_t logical_sector_bytes,
                     bool flush_supported);
bool ahci_block_close(struct ahci_block_device *device);
struct block_device *ahci_block_device(
    struct ahci_block_device *device);

enum ahci_disk_open_result ahci_disk_open(
    const struct pci_device *pci_device, uint32_t target_cpu,
    struct ahci_disk_device *device);
bool ahci_disk_close(struct ahci_disk_device *device);
struct block_device *ahci_disk_block_device(
    struct ahci_disk_device *device);

bool ahci_controller_close(struct ahci_controller *controller);
enum selftest_result ahci_selftest(void);
enum selftest_result ahci_block_selftest(void);

#endif
