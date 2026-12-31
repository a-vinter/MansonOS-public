#include <manson/ahci.h>
#include <manson/cpu.h>
#include <manson/msi.h>
#include <manson/interrupt.h>
#include <manson/string.h>
#include <manson/time.h>
#include <manson/io.h>
#include <manson/print.h>
#include <manson/log.h>

#define PCI_CLASS_MASS_STORAGE 0x01U
#define PCI_SUBCLASS_SATA 0x06U
#define PCI_PROGIF_AHCI 0x01U
#define PCI_BAR_ABAR 5U
#define PCI_CAP_ID_MSI 0x05U
#define PCI_CAP_ID_MSIX 0x11U

#define AHCI_REG_CAP 0x00U
#define AHCI_REG_GHC 0x04U
#define AHCI_REG_IS 0x08U
#define AHCI_REG_PI 0x0cU
#define AHCI_REG_VS 0x10U
#define AHCI_REG_CAP2 0x24U
#define AHCI_REG_BOHC 0x28U
#define AHCI_GLOBAL_BYTES 0x2cU

#define AHCI_PORT_BASE 0x100U
#define AHCI_PORT_STRIDE 0x80U
#define AHCI_PORT_CLB 0x00U
#define AHCI_PORT_CLBU 0x04U
#define AHCI_PORT_FB 0x08U
#define AHCI_PORT_FBU 0x0cU
#define AHCI_PORT_IS 0x10U
#define AHCI_PORT_IE 0x14U
#define AHCI_PORT_CMD 0x18U
#define AHCI_PORT_TFD 0x20U
#define AHCI_PORT_SIG 0x24U
#define AHCI_PORT_SSTS 0x28U
#define AHCI_PORT_SERR 0x30U
#define AHCI_PORT_SACT 0x34U
#define AHCI_PORT_CI 0x38U

#define AHCI_CAP_NP_MASK 0x1fU
#define AHCI_CAP_NCS_SHIFT 8U
#define AHCI_CAP_NCS_MASK 0x1fU
#define AHCI_CAP_SSS BIT(27)
#define AHCI_CAP_S64A BIT(31)

#define AHCI_GHC_HR BIT(0)
#define AHCI_GHC_IE BIT(1)
#define AHCI_GHC_AE BIT(31)

#define AHCI_CAP2_BOH BIT(0)
#define AHCI_BOHC_BOS BIT(0)
#define AHCI_BOHC_OOS BIT(1)
#define AHCI_BOHC_SOOE BIT(2)
#define AHCI_BOHC_OOC BIT(3)
#define AHCI_BOHC_BB BIT(4)

#define AHCI_PXCMD_ST BIT(0)
#define AHCI_PXCMD_SUD BIT(1)
#define AHCI_PXCMD_FRE BIT(4)
#define AHCI_PXCMD_FR BIT(14)
#define AHCI_PXCMD_CR BIT(15)
#define AHCI_PXCMD_ENGINE_MASK \
    (AHCI_PXCMD_ST | AHCI_PXCMD_FRE | AHCI_PXCMD_FR | AHCI_PXCMD_CR)

#define AHCI_SSTS_DET_MASK 0x0fU
#define AHCI_SSTS_DET_PRESENT 0x03U
#define AHCI_SSTS_IPM_SHIFT 8U
#define AHCI_SSTS_IPM_MASK 0x0fU
#define AHCI_SSTS_IPM_ACTIVE 0x01U
#define AHCI_SIG_ATA 0x00000101U
#define AHCI_SIG_ATAPI 0xeb140101U
#define AHCI_SIG_SEMB 0xc33c0101U
#define AHCI_SIG_PORT_MULTIPLIER 0x96690101U

#define AHCI_HANDOFF_FAST_NS 25000000ULL
#define AHCI_HANDOFF_BUSY_NS 2000000000ULL
#define AHCI_RESET_TIMEOUT_NS 1000000000ULL
#define AHCI_LINK_TIMEOUT_NS 1000000000ULL
#define AHCI_ENGINE_TIMEOUT_NS 1000000000ULL

#define AHCI_COMMAND_LIST_BYTES 1024U
#define AHCI_COMMAND_LIST_ALIGNMENT 1024U
#define AHCI_COMMAND_HEADER_BYTES 32U
#define AHCI_COMMAND_SLOT_COUNT 32U

#define AHCI_RECEIVED_FIS_BYTES 256U
#define AHCI_RECEIVED_FIS_ALIGNMENT 256U
#define AHCI_RECEIVED_FIS_RFIS_OFFSET 0x40U

#define AHCI_COMMAND_TABLE_BYTES 256U
#define AHCI_COMMAND_TABLE_ALIGNMENT 128U
#define AHCI_CMD_HEADER_CFL_DWORDS 5U
#define AHCI_CMD_HEADER_WRITE BIT(6)

#define SATA_FIS_TYPE_REGISTER_H2D 0x27U
#define SATA_FIS_TYPE_REGISTER_D2H 0x34U

#define ATA_COMMAND_READ_DMA_EXT    0x25U
#define ATA_COMMAND_WRITE_DMA_EXT   0x35U
#define ATA_COMMAND_FLUSH_CACHE_EXT 0xeaU
#define ATA_COMMAND_IDENTIFY_DEVICE 0xecU

#define AHCI_PRDT_DBC_MASK 0x003fffffU
#define AHCI_PRDT_MAX_BYTES (AHCI_PRDT_DBC_MASK + 1U)
#define AHCI_LOGICAL_SECTOR_BYTES 512U
#define AHCI_LBA48_LIMIT (1ULL << 48)

#define ATA_STATUS_ERR  BIT(0)
#define ATA_STATUS_DRQ  BIT(3)
#define ATA_STATUS_DRDY BIT(6)
#define ATA_STATUS_BSY  BIT(7)

#define AHCI_PXIS_DHRS BIT(0)
#define AHCI_PXIS_TFES BIT(30)

#define AHCI_PXIE_DHRE BIT(0)
#define AHCI_PXIE_TFEE BIT(30)
#define AHCI_IO_IRQ_MASK (AHCI_PXIE_DHRE | AHCI_PXIE_TFEE)

#define AHCI_IDENTIFY_BYTES 512U
#define AHCI_IDENTIFY_ALIGNMENT 512U

#define AHCI_FIXTURE_TAG_LBA 1ULL
#define AHCI_FIXTURE_TAG_VERSION 1U
#define AHCI_FIXTURE_TAG_HEADER_BYTES 120U
#define AHCI_FIXTURE_TAG_WRITE_ALLOWED BIT(0)
#define AHCI_FIXTURE_TAG_CHECKSUM_OFFSET 112U

static const uint8_t ahci_fixture_tag_magic[32] =
    "MANSONOS-AHCI-DISPOSABLE-V1";
static const uint8_t ahci_fixture_tag_identity[16] = {
    0x71, 0x4f, 0x85, 0x2c, 0x9a, 0x31, 0x4e, 0xd8,
    0xb6, 0x0d, 0xc7, 0x42, 0xe1, 0x93, 0x5a, 0x68,
};

struct ahci_command_header {
    uint16_t flags;
    uint16_t prdt_length;
    uint32_t prdbc;
    uint32_t ctba;
    uint32_t ctbau;
    uint32_t reserved[4];
};

struct ahci_prdt_entry {
    uint32_t dba;
    uint32_t dbau;
    uint32_t reserved;
    uint32_t dbc_i;
};

struct ahci_command_table_one {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t reserved[48];
    struct ahci_prdt_entry prdt[1];
};

_Static_assert(sizeof(struct ahci_command_header) ==
               AHCI_COMMAND_HEADER_BYTES,
               "AHCI command header layout");
_Static_assert(sizeof(struct ahci_prdt_entry) == 16U,
               "AHCI PRDT layout");
_Static_assert(sizeof(struct ahci_command_table_one) == 144U,
               "AHCI command table layout");
_Static_assert(sizeof(struct ahci_command_table_one) <=
               AHCI_COMMAND_TABLE_BYTES,
               "AHCI command table allocation");

struct ahci_command_witness {
    uint32_t prdbc;
    uint32_t port_status;
    uint32_t serr;
    uint8_t status;
};

struct ahci_identify_witness {
    uint64_t sectors;
    uint32_t logical_sector_bytes;
    uint32_t prdbc;
    uint16_t general_config;
    uint8_t status;
    bool lba48;
    bool flush_ext;
};

struct ahci_read_witness {
    uint64_t first_lba;
    uint64_t second_lba;
    uint32_t prdbc;
    uint32_t reads;
    uint32_t irq_deliveries;
    uint8_t status;
    bool witnesses_ok;
};

enum ahci_fixture_tag_result {
    AHCI_FIXTURE_TAG_UNREADABLE,
    AHCI_FIXTURE_TAG_ABSENT,
    AHCI_FIXTURE_TAG_MALFORMED,
    AHCI_FIXTURE_TAG_VALID,
};

enum ahci_fixture_probe_stage {
    AHCI_FIXTURE_STAGE_NONE = 0,
    AHCI_FIXTURE_STAGE_CONTROLLER_OPEN,
    AHCI_FIXTURE_STAGE_LINK,
    AHCI_FIXTURE_STAGE_PORT_DMA_OPEN,
    AHCI_FIXTURE_STAGE_IRQ_OPEN,
    AHCI_FIXTURE_STAGE_IRQ_ENABLE,
    AHCI_FIXTURE_STAGE_IDENTIFY_ALLOC,
    AHCI_FIXTURE_STAGE_IDENTIFY_COMMAND,
    AHCI_FIXTURE_STAGE_IDENTIFY_DATA,
    AHCI_FIXTURE_STAGE_IDENTIFY_IRQ,
    AHCI_FIXTURE_STAGE_IDENTIFY_CAPABILITY,
    AHCI_FIXTURE_STAGE_TAG_ALLOC,
    AHCI_FIXTURE_STAGE_TAG_COMMAND,
    AHCI_FIXTURE_STAGE_TAG_IRQ,
    AHCI_FIXTURE_STAGE_TAG_RESULT,
    AHCI_FIXTURE_STAGE_TAG_PARSE,
};

enum ahci_identify_failure {
    AHCI_IDENTIFY_FAILURE_NONE = 0,
    AHCI_IDENTIFY_FAILURE_ALLOC,
    AHCI_IDENTIFY_FAILURE_COMMAND,
    AHCI_IDENTIFY_FAILURE_DATA,
};

struct ahci_fixture_tag {
    uint64_t capacity_sectors;
    uint64_t scratch_lba;
    uint32_t scratch_sectors;
    uint32_t version;
};

struct ahci_fixture_location {
    const struct pci_device *device;
    struct ahci_fixture_tag tag;
    uint8_t port;
};

struct ahci_fixture_probe_diagnostic {
    enum ahci_fixture_probe_stage stage;
    uint64_t identify_sectors;
    uint32_t ghc;
    uint32_t command;
    uint32_t sata_status;
    uint32_t signature;
    uint32_t task_file_data;
    uint32_t interrupt_status;
    uint32_t serr;
    uint32_t ci;
    uint32_t irq_hits;
    uint32_t identify_prdbc;
    uint32_t identify_sector_bytes;
    uint16_t segment;
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    uint8_t port;
    uint8_t received_fis_type;
    bool identify_lba48;
    bool has_device;
};

static bool duration_elapsed(uint64_t start, uint64_t duration) {
    return monotonic_ns() - start >= duration;
}

static uint32_t port_offset(uint32_t port, uint32_t reg) {
    return AHCI_PORT_BASE + port * AHCI_PORT_STRIDE + reg;
}

static const char *fixture_stage_name(enum ahci_fixture_probe_stage stage) {
    switch (stage) {
        case AHCI_FIXTURE_STAGE_CONTROLLER_OPEN: return "controller-open";
        case AHCI_FIXTURE_STAGE_LINK: return "link";
        case AHCI_FIXTURE_STAGE_PORT_DMA_OPEN: return "port-dma-open";
        case AHCI_FIXTURE_STAGE_IRQ_OPEN: return "irq-open";
        case AHCI_FIXTURE_STAGE_IRQ_ENABLE: return "irq-enable";
        case AHCI_FIXTURE_STAGE_IDENTIFY_ALLOC: return "identify-alloc";
        case AHCI_FIXTURE_STAGE_IDENTIFY_COMMAND: return "identify-command";
        case AHCI_FIXTURE_STAGE_IDENTIFY_DATA: return "identify-data";
        case AHCI_FIXTURE_STAGE_IDENTIFY_IRQ: return "identify-irq";
        case AHCI_FIXTURE_STAGE_IDENTIFY_CAPABILITY:
            return "identify-capability";
        case AHCI_FIXTURE_STAGE_TAG_ALLOC: return "tag-alloc";
        case AHCI_FIXTURE_STAGE_TAG_COMMAND: return "tag-command";
        case AHCI_FIXTURE_STAGE_TAG_IRQ: return "tag-irq";
        case AHCI_FIXTURE_STAGE_TAG_RESULT: return "tag-result";
        case AHCI_FIXTURE_STAGE_TAG_PARSE: return "tag-parse";
        case AHCI_FIXTURE_STAGE_NONE: return "none";
    }
    return "invalid";
}

static volatile void *ahci_register(const struct ahci_controller *controller,
                                    uint32_t offset) {
    return mmio_region_ptr(&controller->abar, offset, sizeof(uint32_t));
}

static bool ahci_read(const struct ahci_controller *controller,
                      uint32_t offset, uint32_t *value) {
    volatile void *reg = ahci_register(controller, offset);
    if (!reg || !value) return false;
    *value = mmio_read32(reg);
    return true;
}

static void fixture_diagnostic_capture(
        struct ahci_fixture_probe_diagnostic *diagnostic,
        enum ahci_fixture_probe_stage stage,
        const struct pci_device *device,
        const struct ahci_controller *controller,
        uint8_t port,
        const struct ahci_port_dma *dma,
        const struct ahci_irq *irq,
        const struct ahci_identify_witness *identify) {
    if (!diagnostic || !device || stage == AHCI_FIXTURE_STAGE_NONE ||
        diagnostic->stage >= stage)
        return;

    *diagnostic = (struct ahci_fixture_probe_diagnostic) {
        .stage = stage,
        .ghc = UINT32_MAX,
        .command = UINT32_MAX,
        .sata_status = UINT32_MAX,
        .signature = UINT32_MAX,
        .task_file_data = UINT32_MAX,
        .interrupt_status = UINT32_MAX,
        .serr = UINT32_MAX,
        .ci = UINT32_MAX,
        .segment = device->segment,
        .bus = device->bus,
        .device = device->device,
        .function = device->function,
        .port = port,
        .received_fis_type = UINT8_MAX,
        .has_device = true,
    };

    if (identify) {
        diagnostic->identify_sectors = identify->sectors;
        diagnostic->identify_prdbc = identify->prdbc;
        diagnostic->identify_sector_bytes = identify->logical_sector_bytes;
        diagnostic->identify_lba48 = identify->lba48;
    }

    if (irq && irq->active)
        diagnostic->irq_hits = ahci_irq_hits(irq);

    if (!controller || !controller->abar.active)
        return;

    (void)ahci_read(controller, AHCI_REG_GHC, &diagnostic->ghc);
    if (port >= controller->reported_port_count ||
        !(controller->ports_implemented & BIT(port)))
        return;

    (void)ahci_read(controller, port_offset(port, AHCI_PORT_CMD),
                    &diagnostic->command);
    (void)ahci_read(controller, port_offset(port, AHCI_PORT_SSTS),
                    &diagnostic->sata_status);
    (void)ahci_read(controller, port_offset(port, AHCI_PORT_SIG),
                    &diagnostic->signature);
    (void)ahci_read(controller, port_offset(port, AHCI_PORT_TFD),
                    &diagnostic->task_file_data);
    (void)ahci_read(controller, port_offset(port, AHCI_PORT_IS),
                    &diagnostic->interrupt_status);
    (void)ahci_read(controller, port_offset(port, AHCI_PORT_SERR),
                    &diagnostic->serr);
    (void)ahci_read(controller, port_offset(port, AHCI_PORT_CI),
                    &diagnostic->ci);

    if (dma && dma->received_fis.active) {
        dma_rmb();
        const uint8_t *fis = dma->received_fis.cpu_addr;
        diagnostic->received_fis_type =
            fis[AHCI_RECEIVED_FIS_RFIS_OFFSET];
    }
}

static bool ahci_write_readback(const struct ahci_controller *controller,
                                uint32_t offset, uint32_t value,
                                uint32_t must_set, uint32_t must_clear) {
    volatile void *reg = ahci_register(controller, offset);
    if (!reg || (must_set & must_clear)) return false;
    mmio_write32(reg, value);
    uint32_t readback = mmio_read32(reg);
    return (readback & must_set) == must_set && !(readback & must_clear);
}

static bool ahci_write_exact(const struct ahci_controller *controller,
                             uint32_t offset, uint32_t value) {
    volatile void *reg = ahci_register(controller, offset);
    if (!reg) return false;
    mmio_write32(reg, value);
    return mmio_read32(reg) == value;
}

static void ahci_msi_handler(void *context) {
    struct ahci_irq *irq = context;
    if (!irq || !irq->controller)
        return;

    struct ahci_controller *controller = irq->controller;
    volatile void *global_is = ahci_register(controller, AHCI_REG_IS);
    if (!global_is)
        return;

    uint32_t global = mmio_read32(global_is) &
                      controller->ports_implemented;
    if (!global)
        return;

    bool handled = false;

    for (uint32_t port = 0; port < controller->reported_port_count; port++) {
        if (!(global & BIT(port)))
            continue;

        volatile void *port_is =
            ahci_register(controller, port_offset(port, AHCI_PORT_IS));
        if (!port_is)
            continue;

        uint32_t status = mmio_read32(port_is);
        if (!status)
            continue;

        atomic_fetch_or_explicit(&irq->port_status[port], status,
                                 memory_order_release);

        /*
         * One pending wake token is enough. PxIE is currently restricted to
         * command completion/error sources and each port is single-owner.
         */
        if (atomic_load_explicit(&irq->port_completion[port].tokens,
                                 memory_order_relaxed) == 0)
            (void)completion_complete(&irq->port_completion[port]);

        /*
         * PxIS is RWC. Ack the exact status observed by this invocation.
         * The global port bit is acknowledged after all PxIS snapshots.
         */
        mmio_write32(port_is, status);
        handled = true;
    }

    atomic_fetch_or_explicit(&irq->global_status, global,
                             memory_order_release);

    /* HBA IS is also RWC. */
    mmio_write32(global_is, global);

    if (handled)
        atomic_fetch_add_explicit(&irq->hits, 1,
                                  memory_order_release);
}

uint32_t ahci_irq_hits(const struct ahci_irq *irq) {
    if (!irq)
        return 0;

    return atomic_load_explicit(&irq->hits, memory_order_acquire);
}

uint32_t ahci_irq_take_port_status(struct ahci_irq *irq, uint8_t port) {
    if (!irq || port >= AHCI_MAX_PORTS)
        return 0;

    return atomic_exchange_explicit(&irq->port_status[port], 0,
                                    memory_order_acq_rel);
}

bool ahci_irq_open(struct ahci_controller *controller, uint32_t target_cpu,
                   struct ahci_irq *irq) {
    if (!controller || !controller->active || !controller->supports_msi ||
        controller->irq_owner || !irq || irq->active ||
        irq->msi.active || irq->vector.active)
        return false;

    uint32_t ghc;
    if (!ahci_read(controller, AHCI_REG_GHC, &ghc) ||
        (ghc & AHCI_GHC_IE))
        return false;

    memset(irq, 0, sizeof(*irq));
    irq->controller = controller;

    for (uint32_t port = 0; port < AHCI_MAX_PORTS; port++)
        completion_init(&irq->port_completion[port]);

    if (!pci_msi_open(&controller->claim, &irq->msi))
        goto fail_zero;

    if (!pci_msi_vector_enable(&irq->msi, target_cpu,
                               ahci_msi_handler, irq,
                               &irq->vector))
        goto fail_msi;

    irq->active = true;
    controller->irq_owner = irq;
    return true;

fail_msi:
    if (!pci_msi_close(&irq->msi))
        panic("AHCI MSI open rollback lost MSI ownership");

fail_zero:
    memset(irq, 0, sizeof(*irq));
    return false;
}

bool ahci_irq_enable_port(struct ahci_irq *irq, uint8_t port,
                          uint32_t interrupt_mask) {
    if (!irq || !irq->active || !irq->controller || !interrupt_mask)
        return false;

    struct ahci_controller *controller = irq->controller;

    if (controller->irq_owner != irq ||
        port >= controller->reported_port_count ||
        !(controller->ports_implemented & BIT(port)) ||
        (irq->enabled_ports & BIT(port)))
        return false;

    volatile void *port_is =
        ahci_register(controller, port_offset(port, AHCI_PORT_IS));
    volatile void *global_is =
        ahci_register(controller, AHCI_REG_IS);

    if (!port_is || !global_is)
        return false;

    /*
     * Device source is still quiesced. Drain stale software/hardware state
     * before PxIE and finally GHC.IE make the source live.
     */
    (void)ahci_irq_take_port_status(irq, port);
    mmio_write32(port_is, UINT32_MAX);
    mmio_write32(global_is, BIT(port));
    (void)mmio_read32(port_is);
    (void)mmio_read32(global_is);

    if (!ahci_write_exact(controller,
                          port_offset(port, AHCI_PORT_IE),
                          interrupt_mask))
        return false;

    uint32_t ghc;
    if (!ahci_read(controller, AHCI_REG_GHC, &ghc) ||
        !ahci_write_readback(controller, AHCI_REG_GHC,
                             ghc | AHCI_GHC_AE | AHCI_GHC_IE,
                             AHCI_GHC_AE | AHCI_GHC_IE,
                             AHCI_GHC_HR)) {
        if (!ahci_write_exact(controller,
                              port_offset(port, AHCI_PORT_IE), 0))
            panic("AHCI IRQ enable rollback failed PxIE quiesce");
        return false;
    }

    irq->enabled_ports |= BIT(port);
    return true;
}

bool ahci_irq_close(struct ahci_irq *irq) {
    if (!irq || !irq->active || !irq->controller)
        return false;

    struct ahci_controller *controller = irq->controller;
    if (controller->irq_owner != irq)
        return false;

    /*
     * Quiesce the AHCI source before touching generic MSI lifetime.
     * This ordering is required by pci_msi_vector_disable().
     */
    uint32_t ghc;
    if (!ahci_read(controller, AHCI_REG_GHC, &ghc))
        return false;

    if (ghc & AHCI_GHC_IE) {
        if (!ahci_write_readback(controller, AHCI_REG_GHC,
                                 (ghc | AHCI_GHC_AE) & ~AHCI_GHC_IE,
                                 AHCI_GHC_AE,
                                 AHCI_GHC_IE | AHCI_GHC_HR))
            return false;
    }

    for (uint32_t port = 0;
         port < controller->reported_port_count; port++) {
        if (!(irq->enabled_ports & BIT(port)))
            continue;

        if (!ahci_write_exact(controller,
                              port_offset(port, AHCI_PORT_IE), 0))
            return false;
    }

    volatile void *global_is = ahci_register(controller, AHCI_REG_IS);
    if (!global_is)
        return false;

    for (uint32_t port = 0;
         port < controller->reported_port_count; port++) {
        if (!(irq->enabled_ports & BIT(port)))
            continue;

        volatile void *port_is =
            ahci_register(controller, port_offset(port, AHCI_PORT_IS));
        if (!port_is)
            return false;

        mmio_write32(port_is, UINT32_MAX);
        (void)ahci_irq_take_port_status(irq, (uint8_t)port);
    }

    mmio_write32(global_is, irq->enabled_ports);

    bool vector_ok = pci_msi_vector_disable(&irq->vector);

    /*
     * vector_disable can finish synchronous IRQ teardown and still report a
     * PCI-config restore failure. pci_msi_close() retries the disabled config
     * restore, so only abort here if the vector is actually still live.
     */
    if (!vector_ok && irq->vector.active)
        return false;

    if (irq->msi.active && !pci_msi_close(&irq->msi))
        return false;

    controller->irq_owner = NULL;
    memset(irq, 0, sizeof(*irq));
    return true;
}

static bool wait_irq_advance(const struct ahci_irq *irq, uint32_t before) {
    uint64_t start = monotonic_ns();

    for (;;) {
        if (ahci_irq_hits(irq) != before)
            return true;

        if (duration_elapsed(start, AHCI_ENGINE_TIMEOUT_NS))
            return false;

        cpu_pause();
    }
}

static uint8_t popcount32(uint32_t value) {
    uint8_t count = 0;
    while (value) {
        value &= value - 1U;
        count++;
    }
    return count;
}

static bool ahci_version_supported(uint32_t version) {
    if ((version >> 16) != 1U) return false;
    switch (version & 0xffffU) {
        case 0x0000U:
        case 0x0100U:
        case 0x0200U:
        case 0x0300U:
        case 0x0301U:
            return true;
        default:
            return false;
    }
}

static bool ahci_layout_valid(uint32_t capability, uint32_t pi,
                              uint64_t bar_size, size_t *mapping_length) {
    uint32_t reported = (capability & AHCI_CAP_NP_MASK) + 1U;
    uint32_t allowed = reported == AHCI_MAX_PORTS
        ? UINT32_MAX : (uint32_t)(BIT(reported) - 1U);
    uint64_t required = AHCI_PORT_BASE +
                        (uint64_t)reported * AHCI_PORT_STRIDE;
    if (!pi || (pi & ~allowed) || popcount32(pi) > reported ||
        required > SIZE_MAX || required > bar_size)
        return false;
    if (mapping_length) *mapping_length = (size_t)required;
    return true;
}

bool ahci_pci_device_supported(const struct pci_device *device) {
    return device && (device->header_type & 0x7fU) == 0 &&
           device->class_code == PCI_CLASS_MASS_STORAGE &&
           device->subclass == PCI_SUBCLASS_SATA &&
           device->prog_if == PCI_PROGIF_AHCI;
}

static bool abar_candidate(const struct pci_device *device,
                           uint64_t *base) {
    if (!ahci_pci_device_supported(device) || !base) return false;
    const struct pci_bar *bar = &device->bars[PCI_BAR_ABAR];
    uint32_t live;
    if (bar->kind != PCI_BAR_MMIO32 || bar->prefetchable || !bar->base ||
        !pci_config_read32(device, 0x24, &live) || (live & 1U) ||
        ((live >> 1) & 3U) != 0 || (live & BIT(3)) ||
        (uint64_t)(live & ~0x0fU) != bar->base)
        return false;
    *base = bar->base;
    return true;
}

static bool inspect_interrupt_capabilities(
        struct ahci_controller *controller) {
    struct pci_cap_iterator iterator;
    if (!pci_capabilities_begin(controller->claim.device, &iterator))
        return false;
    for (;;) {
        struct pci_capability capability;
        enum pci_cap_result result = pci_capability_next(
            controller->claim.device, &iterator, &capability);
        if (result == PCI_CAP_END) return true;
        if (result == PCI_CAP_INVALID) return false;
        if (capability.id == PCI_CAP_ID_MSI) {
            if (controller->supports_msi) return false;
            controller->supports_msi = true;
        } else if (capability.id == PCI_CAP_ID_MSIX) {
            if (controller->supports_msix) return false;
            controller->supports_msix = true;
        }
    }
}

static bool enable_dma_bus_master(struct ahci_controller *controller) {
    if (!controller || !controller->active || !controller->claim.active ||
        !controller->command_saved)
        return false;

    uint16_t command;
    return pci_command_update(controller->claim.device,
                              PCI_COMMAND_BUS_MASTER, 0,
                              &command) &&
           (command & PCI_COMMAND_MEMORY) &&
           (command & PCI_COMMAND_BUS_MASTER);
}

/*
 * Keep BME live while any AHCI port owns DMA memory.  When the last child
 * disappears, restore only the original BME state; PCI memory decoding
 * remains owned by the still-open controller until controller_close().
 */
static bool restore_idle_bus_master(struct ahci_controller *controller,
                                    uint32_t remaining_dma_ports) {
    if (!controller || !controller->active || !controller->claim.active ||
        !controller->command_saved)
        return false;

    if (remaining_dma_ports)
        return true;

    bool originally_enabled =
        (controller->original_pci_command &
         PCI_COMMAND_BUS_MASTER) != 0;

    uint16_t command;
    if (!pci_command_update(
            controller->claim.device,
            originally_enabled ? PCI_COMMAND_BUS_MASTER : 0,
            originally_enabled ? 0 : PCI_COMMAND_BUS_MASTER,
            &command))
        return false;

    return (command & PCI_COMMAND_MEMORY) &&
           ((command & PCI_COMMAND_BUS_MASTER) != 0) ==
               originally_enabled;
}

static bool restore_pci_command(struct ahci_controller *controller) {
    if (!controller->command_saved || !controller->claim.active) return true;
    uint16_t readback;
    return pci_config_write16(controller->claim.device, 0x04,
                              controller->original_pci_command) &&
           pci_config_read16(controller->claim.device, 0x04, &readback) &&
           readback == controller->original_pci_command;
}

static bool hba_reset(struct ahci_controller *controller);

static void open_rollback(struct ahci_controller *controller) {
    /* If open touched HR or any post-reset port state, establish the same
     * ownership barrier as close before dropping the mapping and PCI claim. */
    if (controller->reset_attempted && controller->abar.active &&
        !hba_reset(controller))
        panic("AHCI open rollback failed reset barrier");
    if (controller->abar.active && !mmio_unmap(&controller->abar))
        panic("AHCI open rollback lost ABAR mapping");
    if (!restore_pci_command(controller))
        panic("AHCI open rollback failed PCI command restore");
    if (controller->claim.active &&
        !pci_device_claim_release(&controller->claim))
        panic("AHCI open rollback lost PCI claim");
    memset(controller, 0, sizeof(*controller));
}

/* AHCI 1.3.1 section 10.6.  OOS is never cleared by this driver. */
static bool bios_handoff(struct ahci_controller *controller) {
    controller->bios_handoff_supported =
        (controller->capability2 & AHCI_CAP2_BOH) != 0;
    if (!controller->bios_handoff_supported) return true;

    uint32_t bohc;
    if (!ahci_read(controller, AHCI_REG_BOHC, &bohc)) return false;
    /* Preserve implementation/reserved bits.  OOC is W1C, so write it as
     * zero unless deliberately acknowledging an ownership-change event. */
    uint32_t request = bohc | AHCI_BOHC_OOS;
    request &= ~AHCI_BOHC_OOC;
    if (!ahci_write_readback(controller, AHCI_REG_BOHC, request,
                             AHCI_BOHC_OOS, 0))
        return false;

    uint64_t start = monotonic_ns();
    for (;;) {
        if (!ahci_read(controller, AHCI_REG_BOHC, &bohc)) return false;
        if (!(bohc & (AHCI_BOHC_BOS | AHCI_BOHC_BB))) return true;
        if (bohc & AHCI_BOHC_BB) break;
        if (duration_elapsed(start, AHCI_HANDOFF_FAST_NS)) {
            /* No BIOS busy indication arrived within the specified 25 ms. */
            controller->bios_handoff_forced = true;
            return true;
        }
        cpu_pause();
    }

    start = monotonic_ns();
    while (!duration_elapsed(start, AHCI_HANDOFF_BUSY_NS)) {
        if (!ahci_read(controller, AHCI_REG_BOHC, &bohc)) return false;
        if (!(bohc & (AHCI_BOHC_BOS | AHCI_BOHC_BB))) return true;
        cpu_pause();
    }
    return false;
}

/* AHCI 1.3.1 section 10.4.3 bounds HR completion at one second. */
static bool hba_reset(struct ahci_controller *controller) {
    controller->reset_attempted = true;
    controller->reset_completed = false;
    if (!ahci_write_readback(controller, AHCI_REG_GHC, AHCI_GHC_AE,
                             AHCI_GHC_AE, AHCI_GHC_IE | AHCI_GHC_HR))
        return false;
    volatile void *ghc = ahci_register(controller, AHCI_REG_GHC);
    if (!ghc) return false;
    mmio_write32(ghc, AHCI_GHC_AE | AHCI_GHC_HR);

    uint64_t start = monotonic_ns();
    uint32_t value;
    for (;;) {
        value = mmio_read32(ghc);
        if (!(value & AHCI_GHC_HR)) break;
        if (duration_elapsed(start, AHCI_RESET_TIMEOUT_NS)) return false;
        cpu_pause();
    }

    /* CAP.SAM may make AE read-only one; other implementations clear it. */
    mmio_write32(ghc, AHCI_GHC_AE);
    value = mmio_read32(ghc);
    if (!(value & AHCI_GHC_AE) || (value & (AHCI_GHC_IE | AHCI_GHC_HR)))
        return false;
    controller->global_control = value;
    controller->reset_completed = true;
    return true;
}

static bool prepare_ports(struct ahci_controller *controller) {
    for (uint32_t port = 0; port < controller->reported_port_count; port++) {
        if (!(controller->ports_implemented & BIT(port))) continue;
        if (!ahci_write_readback(controller, port_offset(port, AHCI_PORT_IE),
                                 0, 0, UINT32_MAX))
            return false;
        if (controller->capability & AHCI_CAP_SSS) {
            uint32_t command;
            if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD),
                           &command) ||
                !ahci_write_readback(
                    controller, port_offset(port, AHCI_PORT_CMD),
                    command | AHCI_PXCMD_SUD, AHCI_PXCMD_SUD,
                    AHCI_PXCMD_ENGINE_MASK))
                return false;
        }
    }
    /* IS is RWC; only implemented-port bits are defined here. */
    volatile void *interrupt_status = ahci_register(controller, AHCI_REG_IS);
    if (!interrupt_status) return false;
    mmio_write32(interrupt_status, controller->ports_implemented);
    /* Link initialization may immediately post fresh status; GHC.IE remains 0. */
    (void)mmio_read32(interrupt_status);
    return true;
}

bool ahci_controller_refresh(struct ahci_controller *controller) {
    if (!controller || !controller->abar.active ||
        !controller->reported_port_count || !controller->ports_implemented)
        return false;

    controller->implemented_port_count = 0;
    controller->active_link_count = 0;
    controller->sata_device_count = 0;
    for (uint32_t port = 0; port < AHCI_MAX_PORTS; port++) {
        struct ahci_port *state = &controller->ports[port];
        *state = (struct ahci_port){ .index = (uint8_t)port };
        if (!(controller->ports_implemented & BIT(port))) continue;

        state->implemented = true;
        if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD),
                       &state->command) ||
            !ahci_read(controller, port_offset(port, AHCI_PORT_SSTS),
                       &state->sata_status) ||
            !ahci_read(controller, port_offset(port, AHCI_PORT_SIG),
                       &state->signature) ||
            !ahci_read(controller, port_offset(port, AHCI_PORT_TFD),
                       &state->task_file_data) ||
            (state->command & AHCI_PXCMD_ENGINE_MASK))
            return false;

        uint32_t det = state->sata_status & AHCI_SSTS_DET_MASK;
        uint32_t ipm = (state->sata_status >> AHCI_SSTS_IPM_SHIFT) &
                       AHCI_SSTS_IPM_MASK;
        state->link_active = det == AHCI_SSTS_DET_PRESENT &&
                             ipm == AHCI_SSTS_IPM_ACTIVE;
        state->sata_device = state->link_active &&
                             state->signature == AHCI_SIG_ATA;
        controller->implemented_port_count++;
        if (state->link_active) controller->active_link_count++;
        if (state->sata_device) controller->sata_device_count++;
    }
    return controller->implemented_port_count ==
           popcount32(controller->ports_implemented);
}

bool ahci_controller_open(const struct pci_device *device,
                          struct ahci_controller *controller) {
    if (!device || !controller || controller->active ||
        controller->claim.active || controller->abar.active ||
        !ahci_pci_device_supported(device))
        return false;
    memset(controller, 0, sizeof(*controller));

    uint64_t candidate_base;
    if (!pci_device_claim_acquire(device, &controller->claim)) return false;
    controller->device = device;
    if (!pci_config_read16(device, 0x04, &controller->original_pci_command))
        goto fail;
    controller->command_saved = true;
    if (!abar_candidate(device, &candidate_base) ||
        !inspect_interrupt_capabilities(controller))
        goto fail;

    uint16_t command;
    if (!pci_command_update(device, PCI_COMMAND_MEMORY, 0, &command) ||
        !(command & PCI_COMMAND_MEMORY))
        goto fail;
    if (!mmio_map(candidate_base, AHCI_GLOBAL_BYTES, &controller->abar))
        goto fail;

    if (!ahci_read(controller, AHCI_REG_CAP, &controller->capability) ||
        !ahci_read(controller, AHCI_REG_VS, &controller->version) ||
        !ahci_read(controller, AHCI_REG_CAP2, &controller->capability2) ||
        !ahci_read(controller, AHCI_REG_PI, &controller->ports_implemented) ||
        !ahci_version_supported(controller->version) ||
        !bios_handoff(controller))
        goto fail;

    uint32_t initial_capability = controller->capability;
    uint32_t initial_version = controller->version;
    uint32_t initial_capability2 = controller->capability2;
    uint32_t initial_pi = controller->ports_implemented;
    if (!mmio_unmap(&controller->abar))
        panic("AHCI lost preflight ABAR mapping");

    if (!pci_bar_probe(&controller->claim, PCI_BAR_ABAR,
                       &controller->abar_resource) ||
        controller->abar_resource.kind != PCI_BAR_MMIO32 ||
        controller->abar_resource.prefetchable ||
        controller->abar_resource.base != candidate_base)
        goto fail;

    size_t required_mapping;
    if (!ahci_layout_valid(initial_capability, initial_pi,
                           controller->abar_resource.size,
                           &required_mapping))
        goto fail;
    if (!mmio_map(controller->abar_resource.base,
                  required_mapping,
                  &controller->abar))
        goto fail;
    if (!ahci_read(controller, AHCI_REG_CAP, &controller->capability) ||
        !ahci_read(controller, AHCI_REG_VS, &controller->version) ||
        !ahci_read(controller, AHCI_REG_CAP2, &controller->capability2) ||
        !ahci_read(controller, AHCI_REG_PI, &controller->ports_implemented) ||
        controller->capability != initial_capability ||
        controller->version != initial_version ||
        controller->capability2 != initial_capability2 ||
        controller->ports_implemented != initial_pi)
        goto fail;

    if (!ahci_layout_valid(controller->capability,
                           controller->ports_implemented,
                           controller->abar_resource.size,
                           &required_mapping) ||
        required_mapping > controller->abar.length)
        goto fail;
    controller->reported_port_count =
        (uint8_t)((controller->capability & AHCI_CAP_NP_MASK) + 1U);
    controller->command_slot_count = (uint8_t)(
        ((controller->capability >> AHCI_CAP_NCS_SHIFT) &
         AHCI_CAP_NCS_MASK) + 1U);
    controller->supports_64bit_dma =
        (controller->capability & AHCI_CAP_S64A) != 0;

    if (!hba_reset(controller)) goto fail;

    uint32_t capability, version, capability2, pi;
    if (!ahci_read(controller, AHCI_REG_CAP, &capability) ||
        !ahci_read(controller, AHCI_REG_VS, &version) ||
        !ahci_read(controller, AHCI_REG_CAP2, &capability2) ||
        !ahci_read(controller, AHCI_REG_PI, &pi) ||
        capability != controller->capability || version != controller->version ||
        capability2 != controller->capability2 ||
        pi != controller->ports_implemented ||
        !prepare_ports(controller) || !ahci_controller_refresh(controller))
        goto fail;

    controller->active = true;
    return true;

fail:
    open_rollback(controller);
    return false;
}

static bool wait_port_command(const struct ahci_controller *controller,
                              uint8_t port, uint32_t must_set,
                              uint32_t must_clear) {
    uint64_t start = monotonic_ns();
    uint32_t command;

    for (;;) {
        if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD),
                       &command))
            return false;

        if ((command & must_set) == must_set &&
            !(command & must_clear))
            return true;

        if (duration_elapsed(start, AHCI_ENGINE_TIMEOUT_NS))
            return false;

        cpu_pause();
    }
}

static bool stop_port_engines(struct ahci_controller *controller,
                              uint8_t port) {
    uint32_t command;

    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD), &command))
        return false;

    if (command & AHCI_PXCMD_ST) {
        uint32_t stopped = command & ~AHCI_PXCMD_ST;
        stopped &= ~(AHCI_PXCMD_FR | AHCI_PXCMD_CR);

        if (!ahci_write_readback(controller,
                                 port_offset(port, AHCI_PORT_CMD),
                                 stopped, 0, AHCI_PXCMD_ST) ||
            !wait_port_command(controller, port, 0,
                               AHCI_PXCMD_ST | AHCI_PXCMD_CR))
            return false;
    }

    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD), &command))
        return false;

    if (command & AHCI_PXCMD_FRE) {
        uint32_t stopped = command & ~AHCI_PXCMD_FRE;
        stopped &= ~(AHCI_PXCMD_FR | AHCI_PXCMD_CR);

        if (!ahci_write_readback(controller,
                                 port_offset(port, AHCI_PORT_CMD),
                                 stopped, 0, AHCI_PXCMD_FRE) ||
            !wait_port_command(controller, port, 0,
                               AHCI_PXCMD_FRE | AHCI_PXCMD_FR |
                               AHCI_PXCMD_ST | AHCI_PXCMD_CR))
            return false;
    }

    return true;
}

static bool clear_port_dma_addresses(struct ahci_controller *controller,
                                     uint8_t port) {
    return ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_CLB), 0) &&
           ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_CLBU), 0) &&
           ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_FB), 0) &&
           ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_FBU), 0);
}

static bool program_port_dma_addresses(struct ahci_controller *controller,
                                       uint8_t port,
                                       const struct ahci_port_dma *dma) {
    uint64_t clb = dma->command_list.device_addr;
    uint64_t fb = dma->received_fis.device_addr;

    if (!controller->supports_64bit_dma &&
        ((clb >> 32) || (fb >> 32)))
        return false;

    return ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_CLB),
                            (uint32_t)clb) &&
           ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_CLBU),
                            (uint32_t)(clb >> 32)) &&
           ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_FB),
                            (uint32_t)fb) &&
           ahci_write_exact(controller,
                            port_offset(port, AHCI_PORT_FBU),
                            (uint32_t)(fb >> 32));
}

static bool prepare_command_slot(struct ahci_port_dma *dma) {
    if (!dma || !dma->controller ||
        !dma->command_list.active || !dma->command_table.active ||
        dma->command_slot >= AHCI_COMMAND_SLOT_COUNT ||
        dma->command_slot >= dma->controller->command_slot_count)
        return false;

    uint64_t ctba = dma->command_table.device_addr;
    if (!dma->controller->supports_64bit_dma && (ctba >> 32))
        return false;
    if (ctba & (AHCI_COMMAND_TABLE_ALIGNMENT - 1U))
        return false;

    struct ahci_command_header *headers =
        (struct ahci_command_header *)dma->command_list.cpu_addr;
    struct ahci_command_header *header = &headers[dma->command_slot];

    memset(header, 0, sizeof(*header));
    header->flags = AHCI_CMD_HEADER_CFL_DWORDS;
    header->prdt_length = 0;
    header->prdbc = 0;
    header->ctba = (uint32_t)ctba;
    header->ctbau = (uint32_t)(ctba >> 32);

    dma_wmb();
    return true;
}

static bool start_command_engine(struct ahci_port_dma *dma) {
    if (!dma || !dma->controller || !dma->received_fis.active ||
        !dma->command_table.active)
        return false;

    struct ahci_controller *controller = dma->controller;
    uint8_t port = dma->port;
    uint32_t command;

    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD), &command))
        return false;

    /*
     * FIS receive must already be running; command-list DMA must still be
     * stopped before ST transitions to one.
     */
    if (!(command & AHCI_PXCMD_FRE) ||
        !(command & AHCI_PXCMD_FR) ||
        (command & (AHCI_PXCMD_ST | AHCI_PXCMD_CR)))
        return false;

    dma_wmb();

    command &= ~(AHCI_PXCMD_FR | AHCI_PXCMD_CR);
    command |= AHCI_PXCMD_FRE | AHCI_PXCMD_ST;

    if (!ahci_write_readback(controller,
                             port_offset(port, AHCI_PORT_CMD),
                             command,
                             AHCI_PXCMD_FRE | AHCI_PXCMD_ST,
                             0))
        return false;

    if (!wait_port_command(controller, port,
                           AHCI_PXCMD_FRE | AHCI_PXCMD_FR |
                           AHCI_PXCMD_ST | AHCI_PXCMD_CR,
                           0))
        return false;

    dma->command_engine_started = true;
    return true;
}

static bool command_substrate_witness(
        const struct ahci_port_dma *dma,
        uint32_t *command_out,
        uint32_t *ci_out,
        uint32_t *sact_out) {
    if (!dma || !dma->active || !dma->controller ||
        !dma->command_engine_started ||
        !dma->command_list.active || !dma->command_table.active ||
        !command_out || !ci_out || !sact_out)
        return false;

    const struct ahci_command_header *headers =
        (const struct ahci_command_header *)dma->command_list.cpu_addr;
    const struct ahci_command_header *header =
        &headers[dma->command_slot];

    uint64_t ctba =
        (uint64_t)header->ctba |
        ((uint64_t)header->ctbau << 32);

    if ((header->flags & 0x1fU) != AHCI_CMD_HEADER_CFL_DWORDS ||
        (header->flags & ~0x1fU) != 0 ||
        header->prdt_length != 0 ||
        header->prdbc != 0 ||
        ctba != dma->command_table.device_addr)
        return false;

    struct ahci_command_header zero_header = {0};
    for (uint32_t slot = 0; slot < AHCI_COMMAND_SLOT_COUNT; slot++) {
        if (slot == dma->command_slot) continue;
        if (memcmp(&headers[slot], &zero_header,
                   sizeof(zero_header)) != 0)
            return false;
    }

    const uint8_t *table = dma->command_table.cpu_addr;
    for (size_t i = 0; i < AHCI_COMMAND_TABLE_BYTES; i++)
        if (table[i] != 0)
            return false;

    uint32_t command, ci, sact;
    if (!ahci_read(dma->controller,
                   port_offset(dma->port, AHCI_PORT_CMD),
                   &command) ||
        !ahci_read(dma->controller,
                   port_offset(dma->port, AHCI_PORT_CI),
                   &ci) ||
        !ahci_read(dma->controller,
                   port_offset(dma->port, AHCI_PORT_SACT),
                   &sact))
        return false;

    if ((command & AHCI_PXCMD_ENGINE_MASK) !=
            AHCI_PXCMD_ENGINE_MASK ||
        ci != 0 || sact != 0)
        return false;

    *command_out = command;
    *ci_out = ci;
    *sact_out = sact;
    return true;
}


static uint16_t identify_word(const uint8_t *data, uint32_t word) {
    size_t offset = (size_t)word * 2U;
    return (uint16_t)data[offset] |
           ((uint16_t)data[offset + 1U] << 8);
}

static uint32_t identify_u32(const uint8_t *data, uint32_t word) {
    return (uint32_t)identify_word(data, word) |
           ((uint32_t)identify_word(data, word + 1U) << 16);
}

static uint64_t identify_u64(const uint8_t *data, uint32_t word) {
    return (uint64_t)identify_word(data, word) |
           ((uint64_t)identify_word(data, word + 1U) << 16) |
           ((uint64_t)identify_word(data, word + 2U) << 32) |
           ((uint64_t)identify_word(data, word + 3U) << 48);
}

static bool identify_text_nonblank(const uint8_t *data,
                                   uint32_t first_word,
                                   uint32_t word_count) {
    size_t start = (size_t)first_word * 2U;
    size_t bytes = (size_t)word_count * 2U;

    for (size_t i = 0; i < bytes; i++) {
        uint8_t c = data[start + i];
        if (c != 0 && c != ' ')
            return true;
    }

    return false;
}

static bool wait_port_tfd_ready(const struct ahci_controller *controller,
                                uint8_t port) {
    uint64_t start = monotonic_ns();

    for (;;) {
        uint32_t tfd;
        if (!ahci_read(controller, port_offset(port, AHCI_PORT_TFD), &tfd))
            return false;

        uint8_t status = (uint8_t)tfd;
        if (!(status & (ATA_STATUS_BSY | ATA_STATUS_DRQ)))
            return true;

        if (duration_elapsed(start, AHCI_ENGINE_TIMEOUT_NS))
            return false;

        cpu_pause();
    }
}

static bool port_start_ready_values(uint32_t sata_status,
                                    uint32_t signature,
                                    uint32_t task_file_data,
                                    bool require_ata_signature) {
    uint32_t det = sata_status & AHCI_SSTS_DET_MASK;
    uint32_t ipm = (sata_status >> AHCI_SSTS_IPM_SHIFT) &
                   AHCI_SSTS_IPM_MASK;
    uint8_t status = (uint8_t)task_file_data;

    return det == AHCI_SSTS_DET_PRESENT &&
           ipm == AHCI_SSTS_IPM_ACTIVE &&
           (!require_ata_signature || signature == AHCI_SIG_ATA) &&
           !(status & (ATA_STATUS_BSY | ATA_STATUS_DRQ));
}

static bool wait_port_start_ready(const struct ahci_controller *controller,
                                  uint8_t port,
                                  bool require_ata_signature) {
    uint64_t start = monotonic_ns();

    for (;;) {
        uint32_t sata_status, signature, task_file_data;
        if (!ahci_read(controller, port_offset(port, AHCI_PORT_SSTS),
                       &sata_status) ||
            !ahci_read(controller, port_offset(port, AHCI_PORT_SIG),
                       &signature) ||
            !ahci_read(controller, port_offset(port, AHCI_PORT_TFD),
                       &task_file_data))
            return false;

        if (port_start_ready_values(sata_status, signature,
                                    task_file_data,
                                    require_ata_signature))
            return true;

        if (duration_elapsed(start, AHCI_LINK_TIMEOUT_NS))
            return false;

        cpu_pause();
    }
}

static bool ahci_signature_unsupported(uint32_t signature) {
    return signature == AHCI_SIG_ATAPI ||
           signature == AHCI_SIG_SEMB ||
           signature == AHCI_SIG_PORT_MULTIPLIER;
}

enum ahci_post_dma_signature_action {
    AHCI_POST_DMA_IDENTIFY_PROBE = 0,
    AHCI_POST_DMA_ATA,
    AHCI_POST_DMA_NO_DEVICE,
};

static enum ahci_post_dma_signature_action post_dma_signature_action(
        uint32_t signature) {
    if (signature == AHCI_SIG_ATA) return AHCI_POST_DMA_ATA;
    if (ahci_signature_unsupported(signature))
        return AHCI_POST_DMA_NO_DEVICE;
    return AHCI_POST_DMA_IDENTIFY_PROBE;
}

static bool request_device_class_ready(
        const struct ahci_port_dma *dma, uint32_t signature,
        const uint8_t cfis[20], uint32_t payload_bytes,
        bool data_out, bool has_data) {
    bool identify_probe =
        dma && !dma->ata_classified &&
        !ahci_signature_unsupported(signature) &&
        has_data && !data_out && payload_bytes == AHCI_IDENTIFY_BYTES &&
        cfis && cfis[2] == ATA_COMMAND_IDENTIFY_DEVICE;

    return signature == AHCI_SIG_ATA ||
           (dma && dma->ata_classified) || identify_probe;
}

static void command_abort_barrier(struct ahci_port_dma *dma) {
    if (!dma || !dma->controller)
        panic("AHCI command abort lost DMA owner");

    if (!stop_port_engines(dma->controller, dma->port)) {
        if (!hba_reset(dma->controller))
            panic("AHCI command abort failed DMA barrier");
    }

    dma->command_engine_started = false;
}

static bool prepare_request_slot(
        struct ahci_port_dma *dma,
        const uint8_t cfis[20],
        uint64_t payload_device_addr,
        uint32_t payload_bytes,
        bool data_out,
        bool has_data) {
    if (!dma || !dma->active || !dma->controller ||
        !dma->command_engine_started ||
        !dma->command_list.active || !dma->command_table.active ||
        !cfis ||
        dma->command_slot >= dma->controller->command_slot_count)
        return false;

    if (has_data) {
        if (!payload_bytes ||
            payload_bytes > AHCI_PRDT_MAX_BYTES ||
            payload_device_addr >
                UINT64_MAX - (payload_bytes - 1U))
            return false;
    } else if (payload_device_addr || payload_bytes || data_out) {
        return false;
    }

    struct ahci_controller *controller = dma->controller;
    uint8_t port = dma->port;

    if (has_data && !controller->supports_64bit_dma &&
        (payload_device_addr >> 32 ||
         payload_device_addr + payload_bytes - 1U > UINT32_MAX))
        return false;

    uint32_t command, ci, sact, signature;
    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD), &command) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_CI), &ci) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_SACT), &sact) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_SIG), &signature))
        return false;

    if ((command & AHCI_PXCMD_ENGINE_MASK) != AHCI_PXCMD_ENGINE_MASK ||
        ci != 0 || sact != 0 ||
        !request_device_class_ready(
            dma, signature, cfis, payload_bytes, data_out, has_data))
        return false;

    struct ahci_command_header *headers =
        (struct ahci_command_header *)dma->command_list.cpu_addr;
    struct ahci_command_header *header =
        &headers[dma->command_slot];
    struct ahci_command_table_one *table =
        (struct ahci_command_table_one *)dma->command_table.cpu_addr;

    memset(table, 0, AHCI_COMMAND_TABLE_BYTES);
    memset(header, 0, sizeof(*header));

    uint64_t ctba = dma->command_table.device_addr;
    if ((!controller->supports_64bit_dma && (ctba >> 32)) ||
        (ctba & (AHCI_COMMAND_TABLE_ALIGNMENT - 1U)))
        goto fail;

    header->flags =
        AHCI_CMD_HEADER_CFL_DWORDS |
        (data_out ? AHCI_CMD_HEADER_WRITE : 0);
    header->prdt_length = has_data ? 1U : 0U;
    header->prdbc = 0;
    header->ctba = (uint32_t)ctba;
    header->ctbau = (uint32_t)(ctba >> 32);

    memcpy(table->cfis, cfis, 20U);

    if (has_data) {
        table->prdt[0].dba = (uint32_t)payload_device_addr;
        table->prdt[0].dbau =
            (uint32_t)(payload_device_addr >> 32);
        table->prdt[0].reserved = 0;
        table->prdt[0].dbc_i =
            (payload_bytes - 1U) & AHCI_PRDT_DBC_MASK;
    }

    return true;

fail:
    memset(table, 0, AHCI_COMMAND_TABLE_BYTES);
    (void)prepare_command_slot(dma);
    return false;
}

static bool prepare_data_in_slot(
        struct ahci_port_dma *dma,
        const uint8_t cfis[20],
        uint64_t payload_device_addr,
        uint32_t payload_bytes) {
    return prepare_request_slot(
        dma, cfis,
        payload_device_addr, payload_bytes,
        false, true);
}

static void scrub_command_slot(struct ahci_port_dma *dma) {
    if (!dma || !dma->command_table.active)
        return;

    memset(dma->command_table.cpu_addr, 0, AHCI_COMMAND_TABLE_BYTES);
    if (!prepare_command_slot(dma))
        panic("AHCI failed to restore pristine command slot");
}

static bool ahci_execute_data_in(
        struct ahci_port_dma *dma,
        const uint8_t cfis[20],
        uint64_t payload_device_addr,
        uint32_t payload_bytes,
        struct ahci_command_witness *witness) {
    if (!witness ||
        !prepare_data_in_slot(dma, cfis,
                              payload_device_addr, payload_bytes))
        return false;

    struct ahci_controller *controller = dma->controller;
    uint8_t port = dma->port;
    uint32_t slot_bit = (uint32_t)BIT(dma->command_slot);
    uint32_t ci = 0;

    struct ahci_command_header *headers =
        (struct ahci_command_header *)dma->command_list.cpu_addr;
    struct ahci_command_header *header = &headers[dma->command_slot];

    volatile void *port_is =
        ahci_register(controller, port_offset(port, AHCI_PORT_IS));
    volatile void *serr_reg =
        ahci_register(controller, port_offset(port, AHCI_PORT_SERR));
    volatile void *ci_reg =
        ahci_register(controller, port_offset(port, AHCI_PORT_CI));

    if (!port_is || !serr_reg || !ci_reg)
        goto fail_pristine;

    /*
     * PxIS/PxSERR are RWC. Completion belongs exclusively to this command,
     * so stale link/FIS state must not be allowed to satisfy its witnesses.
     * Drain the software latch too when interrupt delivery is active.
     */
    if (controller->irq_owner)
        (void)ahci_irq_take_port_status(controller->irq_owner, port);

    mmio_write32(port_is, UINT32_MAX);
    mmio_write32(serr_reg, UINT32_MAX);
    (void)mmio_read32(port_is);
    (void)mmio_read32(serr_reg);

    if (!wait_port_tfd_ready(controller, port))
        goto fail_pristine;

    dma_wmb();

    mmio_write32(ci_reg, slot_bit);
    (void)mmio_read32(ci_reg);

    bool completed = false;
    uint32_t port_status = 0;
    uint64_t start = monotonic_ns();

    for (;;) {
        if (!ahci_read(controller, port_offset(port, AHCI_PORT_CI), &ci) ||
            !ahci_read(controller, port_offset(port, AHCI_PORT_IS),
                       &port_status))
            break;

        uint32_t observed_status = port_status;
        if (controller->irq_owner)
            observed_status |= atomic_load_explicit(
                &controller->irq_owner->port_status[port],
                memory_order_acquire);

        if (!(ci & slot_bit)) {
            completed = true;
            break;
        }

        if (observed_status & AHCI_PXIS_TFES)
            break;

        if (duration_elapsed(start, AHCI_ENGINE_TIMEOUT_NS))
            break;

        cpu_pause();
    }

    if (!completed) {
        command_abort_barrier(dma);
        goto fail_pristine;
    }

    dma_rmb();

    uint32_t tfd, serr;
    if (!ahci_read(controller, port_offset(port, AHCI_PORT_TFD), &tfd) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_IS),
                   &port_status) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_SERR), &serr))
        goto fail_pristine;

    if (controller->irq_owner)
        port_status |= ahci_irq_take_port_status(
            controller->irq_owner, port);

    uint8_t tfd_status = (uint8_t)tfd;
    uint8_t *rfis =
        (uint8_t *)dma->received_fis.cpu_addr +
        AHCI_RECEIVED_FIS_RFIS_OFFSET;

    if ((port_status & AHCI_PXIS_TFES) ||
        serr != 0 ||
        (tfd_status & (ATA_STATUS_ERR | ATA_STATUS_DRQ | ATA_STATUS_BSY)) ||
        !(tfd_status & ATA_STATUS_DRDY) ||
        rfis[0] != SATA_FIS_TYPE_REGISTER_D2H ||
        (rfis[2] & (ATA_STATUS_ERR | ATA_STATUS_DRQ | ATA_STATUS_BSY)) ||
        !(rfis[2] & ATA_STATUS_DRDY) ||
        header->prdbc != payload_bytes)
        goto fail_pristine;

    *witness = (struct ahci_command_witness) {
        .prdbc = header->prdbc,
        .port_status = port_status,
        .serr = serr,
        .status = rfis[2],
    };

    scrub_command_slot(dma);
    return true;

fail_pristine:
    /*
     * If command_abort_barrier stopped the engine, the child remains owned
     * and closable but cannot issue another command. Slot memory is still
     * scrubbed so no stale DMA descriptor survives an error path.
     */
    scrub_command_slot(dma);
    return false;
}

static bool ahci_identify_device(
        struct ahci_port_dma *dma,
        struct ahci_identify_witness *witness,
        enum ahci_identify_failure *failure) {
    if (failure) *failure = AHCI_IDENTIFY_FAILURE_NONE;
    if (!dma || !dma->controller || !witness)
        return false;

    struct ahci_controller *controller = dma->controller;
    uint64_t dma_mask = controller->supports_64bit_dma
        ? UINT64_MAX : UINT32_MAX;

    struct dma_allocation identify = {0};
    if (!dma_alloc_coherent(AHCI_IDENTIFY_BYTES,
                            AHCI_IDENTIFY_ALIGNMENT,
                            dma_mask, &identify)) {
        if (failure) *failure = AHCI_IDENTIFY_FAILURE_ALLOC;
        return false;
    }

    uint8_t cfis[20] = {0};
    cfis[0] = SATA_FIS_TYPE_REGISTER_H2D;
    cfis[1] = 0x80U;
    cfis[2] = ATA_COMMAND_IDENTIFY_DEVICE;

    struct ahci_command_witness command = {0};
    bool command_ok = ahci_execute_data_in(
        dma, cfis, identify.device_addr,
        AHCI_IDENTIFY_BYTES, &command);
    bool ok = command_ok;

    if (ok) {
        const uint8_t *data = identify.cpu_addr;
        uint16_t general_config = identify_word(data, 0);
        uint16_t capabilities = identify_word(data, 49);
        uint16_t command_sets = identify_word(data, 83);
        uint16_t sector_info = identify_word(data, 106);
        uint32_t sectors28 = identify_u32(data, 60);
        bool command_sets_valid =
            (command_sets & 0xc000U) == 0x4000U;
        bool lba48 =
            command_sets_valid &&
            (command_sets & BIT(10)) != 0;
        bool flush_ext =
            command_sets_valid &&
            (command_sets & BIT(13)) != 0;
        uint64_t sectors48 = identify_u64(data, 100);
        uint64_t sectors = lba48 ? sectors48 : sectors28;

        /*
         * ATA defaults to 256 words / 512 bytes per logical sector.
         * Word 106 bits 15:14 == 01 make the extended sector-size fields
         * valid; bit 12 then says words 117-118 contain the logical size.
         */
        uint32_t logical_sector_bytes = AHCI_LOGICAL_SECTOR_BYTES;
        bool sector_geometry_ok = true;

        if ((sector_info & 0xc000U) == 0x4000U &&
            (sector_info & BIT(12))) {
            uint32_t logical_words = identify_u32(data, 117);
            if (logical_words < 256U ||
                logical_words > UINT32_MAX / 2U) {
                sector_geometry_ok = false;
            } else {
                logical_sector_bytes = logical_words * 2U;
            }
        }

        ok = sector_geometry_ok &&
             !(general_config & BIT(15)) &&
             (capabilities & BIT(9)) && /* LBA */
             (capabilities & BIT(8)) && /* DMA */
             sectors &&
             identify_text_nonblank(data, 10, 10) &&
             identify_text_nonblank(data, 27, 20);

        if (ok) {
            *witness = (struct ahci_identify_witness) {
                .sectors = sectors,
                .logical_sector_bytes = logical_sector_bytes,
                .prdbc = command.prdbc,
                .general_config = general_config,
                .status = command.status,
                .lba48 = lba48,
                .flush_ext = flush_ext,
            };
            /* IDENTIFY is the authoritative ATA-class witness. */
            dma->ata_classified = true;
        }
    }

    if (!ok && failure) {
        *failure = command_ok ? AHCI_IDENTIFY_FAILURE_DATA
                              : AHCI_IDENTIFY_FAILURE_COMMAND;
    }

    if (!dma_free_coherent(&identify))
        panic("AHCI IDENTIFY lost payload DMA allocation");

    return ok;
}

static bool ahci_read_dma_ext(struct ahci_port_dma *dma,
                              uint64_t lba,
                              uint16_t sectors,
                              struct dma_allocation *payload,
                              struct ahci_command_witness *witness) {
    if (!dma || !payload || !payload->active || !witness ||
        !sectors || lba >= AHCI_LBA48_LIMIT ||
        (uint64_t)sectors > AHCI_LBA48_LIMIT - lba)
        return false;

    uint32_t bytes = (uint32_t)sectors * AHCI_LOGICAL_SECTOR_BYTES;
    if (bytes > AHCI_PRDT_MAX_BYTES || payload->length < bytes)
        return false;

    uint8_t cfis[20] = {0};
    cfis[0] = SATA_FIS_TYPE_REGISTER_H2D;
    cfis[1] = 0x80U;
    cfis[2] = ATA_COMMAND_READ_DMA_EXT;

    cfis[4] = (uint8_t)lba;
    cfis[5] = (uint8_t)(lba >> 8);
    cfis[6] = (uint8_t)(lba >> 16);
    cfis[7] = 0x40U; /* LBA mode */
    cfis[8] = (uint8_t)(lba >> 24);
    cfis[9] = (uint8_t)(lba >> 32);
    cfis[10] = (uint8_t)(lba >> 40);

    cfis[12] = (uint8_t)sectors;
    cfis[13] = (uint8_t)(sectors >> 8);

    return ahci_execute_data_in(
        dma, cfis, payload->device_addr, bytes, witness);
}

static uint32_t read_le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static uint64_t read_le64(const uint8_t *bytes) {
    return (uint64_t)read_le32(bytes) |
           ((uint64_t)read_le32(bytes + 4) << 32);
}

static uint64_t fixture_tag_checksum(const uint8_t *bytes, size_t length) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < length; i++) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static bool ranges_overlap(uint64_t first, uint64_t first_count,
                           uint64_t second, uint64_t second_count) {
    if (!first_count || !second_count) return false;
    return first <= second ? second - first < first_count
                           : first - second < second_count;
}

static enum ahci_fixture_tag_result parse_fixture_tag(
        const uint8_t *data, uint64_t identify_sectors,
        uint32_t logical_sector_bytes, struct ahci_fixture_tag *tag) {
    enum {
        MAGIC_OFFSET = 0,
        IDENTITY_OFFSET = 32,
        VERSION_OFFSET = 48,
        HEADER_BYTES_OFFSET = 52,
        FLAGS_OFFSET = 56,
        SECTOR_BYTES_OFFSET = 60,
        CAPACITY_OFFSET = 64,
        SCRATCH_LBA_OFFSET = 72,
        SCRATCH_COUNT_OFFSET = 80,
        WITNESS_COUNT_OFFSET = 84,
        FIRST_WITNESS_LBA_OFFSET = 88,
        SECOND_WITNESS_LBA_OFFSET = 96,
        FIRST_WITNESS_SEED_OFFSET = 104,
        SECOND_WITNESS_SEED_OFFSET = 105,
        RESERVED_OFFSET = 106,
    };

    if (!data || !tag) return AHCI_FIXTURE_TAG_MALFORMED;
    if (memcmp(data + MAGIC_OFFSET, ahci_fixture_tag_magic,
               sizeof(ahci_fixture_tag_magic)) != 0)
        return AHCI_FIXTURE_TAG_ABSENT;
    if (memcmp(data + IDENTITY_OFFSET, ahci_fixture_tag_identity,
               sizeof(ahci_fixture_tag_identity)) != 0)
        return AHCI_FIXTURE_TAG_MALFORMED;

    uint32_t version = read_le32(data + VERSION_OFFSET);
    uint32_t header_bytes = read_le32(data + HEADER_BYTES_OFFSET);
    uint32_t flags = read_le32(data + FLAGS_OFFSET);
    uint32_t sector_bytes = read_le32(data + SECTOR_BYTES_OFFSET);
    uint64_t capacity = read_le64(data + CAPACITY_OFFSET);
    uint64_t scratch_lba = read_le64(data + SCRATCH_LBA_OFFSET);
    uint32_t scratch_sectors = read_le32(data + SCRATCH_COUNT_OFFSET);
    uint32_t witness_count = read_le32(data + WITNESS_COUNT_OFFSET);
    uint64_t first_witness = read_le64(data + FIRST_WITNESS_LBA_OFFSET);
    uint64_t second_witness = read_le64(data + SECOND_WITNESS_LBA_OFFSET);
    uint64_t checksum = read_le64(data + AHCI_FIXTURE_TAG_CHECKSUM_OFFSET);

    bool reserved_zero = true;
    for (uint32_t i = RESERVED_OFFSET;
         i < AHCI_FIXTURE_TAG_CHECKSUM_OFFSET; i++)
        reserved_zero = reserved_zero && data[i] == 0;
    for (uint32_t i = AHCI_FIXTURE_TAG_HEADER_BYTES;
         i < AHCI_LOGICAL_SECTOR_BYTES; i++)
        reserved_zero = reserved_zero && data[i] == 0;

    bool scratch_in_range = scratch_sectors != 0 &&
        scratch_lba < capacity &&
        scratch_sectors <= capacity - scratch_lba;
    bool layout_safe = scratch_in_range &&
        !ranges_overlap(scratch_lba, scratch_sectors,
                        AHCI_FIXTURE_TAG_LBA, 1) &&
        !ranges_overlap(scratch_lba, scratch_sectors, first_witness, 1) &&
        !ranges_overlap(scratch_lba, scratch_sectors, second_witness, 1);

    if (version != AHCI_FIXTURE_TAG_VERSION ||
        header_bytes != AHCI_FIXTURE_TAG_HEADER_BYTES ||
        flags != AHCI_FIXTURE_TAG_WRITE_ALLOWED ||
        sector_bytes != AHCI_LOGICAL_SECTOR_BYTES ||
        logical_sector_bytes != sector_bytes ||
        capacity != identify_sectors ||
        capacity <= AHCI_FIXTURE_TAG_LBA ||
        witness_count != 2U || first_witness != 8U ||
        second_witness != 9U ||
        data[FIRST_WITNESS_SEED_OFFSET] != 0x51U ||
        data[SECOND_WITNESS_SEED_OFFSET] != 0xa6U ||
        first_witness >= capacity || second_witness >= capacity ||
        first_witness == second_witness || !layout_safe || !reserved_zero ||
        checksum != fixture_tag_checksum(
            data, AHCI_FIXTURE_TAG_CHECKSUM_OFFSET))
        return AHCI_FIXTURE_TAG_MALFORMED;

    *tag = (struct ahci_fixture_tag) {
        .capacity_sectors = capacity,
        .scratch_lba = scratch_lba,
        .scratch_sectors = scratch_sectors,
        .version = version,
    };
    return AHCI_FIXTURE_TAG_VALID;
}

static enum ahci_fixture_tag_result ahci_read_fixture_tag(
        struct ahci_port_dma *dma, struct ahci_irq *irq,
        uint64_t identify_sectors, uint32_t logical_sector_bytes,
        struct ahci_fixture_tag *tag,
        enum ahci_fixture_probe_stage *failure_stage) {
    if (failure_stage) *failure_stage = AHCI_FIXTURE_STAGE_NONE;
    if (!dma || !dma->controller || !irq || !irq->active || !tag) {
        if (failure_stage) *failure_stage = AHCI_FIXTURE_STAGE_TAG_COMMAND;
        return AHCI_FIXTURE_TAG_UNREADABLE;
    }

    uint64_t dma_mask = dma->controller->supports_64bit_dma
        ? UINT64_MAX : UINT32_MAX;
    struct dma_allocation payload = {0};
    if (!dma_alloc_coherent(AHCI_LOGICAL_SECTOR_BYTES,
                            AHCI_LOGICAL_SECTOR_BYTES,
                            dma_mask, &payload)) {
        if (failure_stage) *failure_stage = AHCI_FIXTURE_STAGE_TAG_ALLOC;
        return AHCI_FIXTURE_TAG_UNREADABLE;
    }

    uint32_t before = ahci_irq_hits(irq);
    struct ahci_command_witness command = {0};
    bool command_ok = ahci_read_dma_ext(
        dma, AHCI_FIXTURE_TAG_LBA, 1, &payload, &command);
    bool irq_ok = command_ok && wait_irq_advance(irq, before);
    bool result_ok = irq_ok &&
        command.prdbc == AHCI_LOGICAL_SECTOR_BYTES &&
        command.serr == 0;
    enum ahci_fixture_tag_result result = AHCI_FIXTURE_TAG_UNREADABLE;
    if (result_ok) {
        if (failure_stage) *failure_stage = AHCI_FIXTURE_STAGE_TAG_PARSE;
        result = parse_fixture_tag(payload.cpu_addr, identify_sectors,
                                   logical_sector_bytes, tag);
    } else if (failure_stage) {
        *failure_stage = !command_ok ? AHCI_FIXTURE_STAGE_TAG_COMMAND :
                         !irq_ok ? AHCI_FIXTURE_STAGE_TAG_IRQ :
                         AHCI_FIXTURE_STAGE_TAG_RESULT;
    }

    if (!dma_free_coherent(&payload))
        panic("AHCI fixture tag lost payload DMA allocation");
    return result;
}

static bool ahci_fixture_sector_matches(const uint8_t *data,
                                        uint8_t seed);

static bool drain_port_completion(struct ahci_irq *irq, uint8_t port) {
    if (!irq || port >= AHCI_MAX_PORTS)
        return false;

    for (;;) {
        int result = completion_wait_timeout(
            &irq->port_completion[port], 0);

        if (result == COMPLETION_OK)
            continue;
        return result == COMPLETION_TIMEOUT;
    }
}

static void request_engine_clear(struct ahci_request_engine *engine) {
    engine->token = NULL;
    engine->lba = 0;
    engine->payload_device_address = 0;
    engine->payload_bytes = 0;
    engine->state = AHCI_REQUEST_IDLE;
}

bool ahci_request_engine_init(struct ahci_request_engine *engine,
                              struct ahci_port_dma *dma,
                              struct ahci_irq *irq) {
    if (!engine || engine->active || !dma || !dma->active ||
        !dma->controller || !dma->command_engine_started ||
        !irq || !irq->active ||
        irq->controller != dma->controller ||
        !(irq->enabled_ports & BIT(dma->port)))
        return false;

    memset(engine, 0, sizeof(*engine));
    engine->dma = dma;
    engine->irq = irq;
    engine->state = AHCI_REQUEST_IDLE;
    engine->active = true;
    return true;
}

static bool ahci_request_add_rw(
        struct ahci_request_engine *engine,
        uint8_t ata_command,
        bool data_out,
        uint64_t lba,
        uint64_t payload_device_address,
        uint32_t payload_bytes,
        void *token) {
    if (!engine || !engine->active ||
        engine->state != AHCI_REQUEST_IDLE ||
        !engine->dma || !engine->dma->active ||
        !engine->irq || !engine->irq->active ||
        !token || !payload_bytes ||
        payload_bytes % AHCI_LOGICAL_SECTOR_BYTES)
        return false;

    uint64_t sectors =
        payload_bytes / AHCI_LOGICAL_SECTOR_BYTES;

    if (!sectors || sectors > UINT16_MAX ||
        lba >= AHCI_LBA48_LIMIT ||
        sectors > AHCI_LBA48_LIMIT - lba)
        return false;

    uint8_t cfis[20] = {0};
    cfis[0] = SATA_FIS_TYPE_REGISTER_H2D;
    cfis[1] = 0x80U;
    cfis[2] = ata_command;

    cfis[4] = (uint8_t)lba;
    cfis[5] = (uint8_t)(lba >> 8);
    cfis[6] = (uint8_t)(lba >> 16);
    cfis[7] = 0x40U;
    cfis[8] = (uint8_t)(lba >> 24);
    cfis[9] = (uint8_t)(lba >> 32);
    cfis[10] = (uint8_t)(lba >> 40);

    uint16_t count = (uint16_t)sectors;
    cfis[12] = (uint8_t)count;
    cfis[13] = (uint8_t)(count >> 8);

    if (!prepare_request_slot(
            engine->dma, cfis,
            payload_device_address,
            payload_bytes,
            data_out, true))
        return false;

    engine->token = token;
    engine->lba = lba;
    engine->payload_device_address =
        payload_device_address;
    engine->payload_bytes = payload_bytes;
    engine->state = AHCI_REQUEST_QUEUED;
    return true;
}

bool ahci_request_add_read(struct ahci_request_engine *engine,
                           uint64_t lba,
                           uint64_t payload_device_address,
                           uint32_t payload_bytes,
                           void *token) {
    return ahci_request_add_rw(
        engine,
        ATA_COMMAND_READ_DMA_EXT,
        false,
        lba,
        payload_device_address,
        payload_bytes,
        token);
}

bool ahci_request_add_write(struct ahci_request_engine *engine,
                            uint64_t lba,
                            uint64_t payload_device_address,
                            uint32_t payload_bytes,
                            void *token) {
    return ahci_request_add_rw(
        engine,
        ATA_COMMAND_WRITE_DMA_EXT,
        true,
        lba,
        payload_device_address,
        payload_bytes,
        token);
}

bool ahci_request_add_flush(struct ahci_request_engine *engine,
                            void *token) {
    if (!engine || !engine->active ||
        engine->state != AHCI_REQUEST_IDLE ||
        !engine->dma || !engine->dma->active ||
        !engine->irq || !engine->irq->active ||
        !token)
        return false;

    uint8_t cfis[20] = {0};
    cfis[0] = SATA_FIS_TYPE_REGISTER_H2D;
    cfis[1] = 0x80U;
    cfis[2] = ATA_COMMAND_FLUSH_CACHE_EXT;

    if (!prepare_request_slot(
            engine->dma, cfis,
            0, 0, false, false))
        return false;

    engine->token = token;
    engine->lba = 0;
    engine->payload_device_address = 0;
    engine->payload_bytes = 0;
    engine->state = AHCI_REQUEST_QUEUED;
    return true;
}

bool ahci_request_kick(struct ahci_request_engine *engine) {
    if (!engine || !engine->active ||
        engine->state != AHCI_REQUEST_QUEUED ||
        !engine->dma || !engine->dma->active ||
        !engine->irq || !engine->irq->active)
        return false;

    struct ahci_port_dma *dma = engine->dma;
    struct ahci_controller *controller = dma->controller;
    uint8_t port = dma->port;

    if (engine->irq->controller != controller ||
        !(engine->irq->enabled_ports & BIT(port)))
        return false;

    /*
     * Every completion token after this point belongs to this command.
     * Synchronous setup/selftests may have left already-consumed IRQ hints.
     */
    if (!drain_port_completion(engine->irq, port))
        return false;

    (void)ahci_irq_take_port_status(engine->irq, port);

    volatile void *port_is =
        ahci_register(controller, port_offset(port, AHCI_PORT_IS));
    volatile void *serr =
        ahci_register(controller, port_offset(port, AHCI_PORT_SERR));
    volatile void *ci =
        ahci_register(controller, port_offset(port, AHCI_PORT_CI));

    if (!port_is || !serr || !ci ||
        !wait_port_tfd_ready(controller, port))
        return false;

    mmio_write32(port_is, UINT32_MAX);
    mmio_write32(serr, UINT32_MAX);
    (void)mmio_read32(port_is);
    (void)mmio_read32(serr);

    dma_wmb();

    /*
     * Publish software ownership before PxCI. QEMU can complete a 512-byte
     * READ quickly enough for the interrupt to race the following instruction.
     */
    engine->state = AHCI_REQUEST_IN_FLIGHT;

    mmio_write32(ci, (uint32_t)BIT(dma->command_slot));
    (void)mmio_read32(ci);
    return true;
}

static enum ahci_request_completion_state request_finish(
        struct ahci_request_engine *engine,
        bool irq_token_consumed,
        struct ahci_request_completion *completion) {
    if (!engine || !engine->active ||
        engine->state != AHCI_REQUEST_IN_FLIGHT ||
        !completion)
        return AHCI_REQUEST_COMPLETION_ERROR;

    struct ahci_port_dma *dma = engine->dma;
    struct ahci_controller *controller = dma->controller;
    uint8_t port = dma->port;
    uint32_t slot_bit = (uint32_t)BIT(dma->command_slot);

    uint32_t ci;
    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CI), &ci))
        return AHCI_REQUEST_COMPLETION_ERROR;

    if (ci & slot_bit)
        return AHCI_REQUEST_COMPLETION_EMPTY;

    if (!irq_token_consumed) {
        int result = completion_wait_timeout(
            &engine->irq->port_completion[port], 0);
        if (result == COMPLETION_TIMEOUT)
            return AHCI_REQUEST_COMPLETION_EMPTY;
        if (result != COMPLETION_OK)
            return AHCI_REQUEST_COMPLETION_ERROR;
    }

    dma_rmb();

    uint32_t tfd, port_status, serr;
    if (!ahci_read(controller, port_offset(port, AHCI_PORT_TFD), &tfd) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_IS),
                   &port_status) ||
        !ahci_read(controller, port_offset(port, AHCI_PORT_SERR),
                   &serr))
        return AHCI_REQUEST_COMPLETION_ERROR;

    port_status |= ahci_irq_take_port_status(engine->irq, port);

    struct ahci_command_header *headers =
        (struct ahci_command_header *)dma->command_list.cpu_addr;
    struct ahci_command_header *header =
        &headers[dma->command_slot];

    uint8_t *rfis =
        (uint8_t *)dma->received_fis.cpu_addr +
        AHCI_RECEIVED_FIS_RFIS_OFFSET;

    uint8_t tfd_status = (uint8_t)tfd;
    uint8_t fis_status = rfis[2];

    enum ahci_request_result result;

    if ((port_status & AHCI_PXIS_TFES) ||
        (tfd_status & ATA_STATUS_ERR) ||
        (fis_status & ATA_STATUS_ERR)) {
        result = AHCI_REQUEST_IOERR;
    } else if (serr != 0 ||
               !(port_status & AHCI_PXIS_DHRS) ||
               (tfd_status & (ATA_STATUS_BSY | ATA_STATUS_DRQ)) ||
               !(tfd_status & ATA_STATUS_DRDY) ||
               rfis[0] != SATA_FIS_TYPE_REGISTER_D2H ||
               (fis_status & (ATA_STATUS_BSY | ATA_STATUS_DRQ)) ||
               !(fis_status & ATA_STATUS_DRDY) ||
               header->prdbc != engine->payload_bytes) {
        result = AHCI_REQUEST_TRANSPORT;
    } else {
        result = AHCI_REQUEST_OK;
    }

    *completion = (struct ahci_request_completion) {
        .token = engine->token,
        .result = result,
        .bytes = result == AHCI_REQUEST_OK
            ? engine->payload_bytes : 0,
    };

    scrub_command_slot(dma);
    request_engine_clear(engine);
    return AHCI_REQUEST_COMPLETION_READY;
}

enum ahci_request_completion_state ahci_request_poll(
        struct ahci_request_engine *engine,
        struct ahci_request_completion *completion) {
    if (!engine || !engine->active || !completion)
        return AHCI_REQUEST_COMPLETION_ERROR;

    if (engine->state == AHCI_REQUEST_IDLE ||
        engine->state == AHCI_REQUEST_QUEUED)
        return AHCI_REQUEST_COMPLETION_EMPTY;

    return request_finish(engine, false, completion);
}

enum ahci_request_completion_state ahci_request_wait(
        struct ahci_request_engine *engine,
        uint64_t timeout_ns,
        struct ahci_request_completion *completion) {
    if (!engine || !engine->active || !completion || !timeout_ns)
        return AHCI_REQUEST_COMPLETION_ERROR;

    enum ahci_request_completion_state state =
        ahci_request_poll(engine, completion);
    if (state != AHCI_REQUEST_COMPLETION_EMPTY)
        return state;

    if (engine->state != AHCI_REQUEST_IN_FLIGHT)
        return AHCI_REQUEST_COMPLETION_EMPTY;

    uint64_t start = monotonic_ns();

    int waited = completion_wait_timeout(
        &engine->irq->port_completion[engine->dma->port],
        timeout_ns);

    if (waited == COMPLETION_TIMEOUT)
        return AHCI_REQUEST_COMPLETION_EMPTY;
    if (waited != COMPLETION_OK)
        return AHCI_REQUEST_COMPLETION_ERROR;

    /*
     * MSI can become visible before a following CPU load observes PxCI clear.
     * The token is already consumed, so finish only after hardware ownership
     * has definitely returned.
     */
    uint32_t slot_bit = (uint32_t)BIT(engine->dma->command_slot);

    for (;;) {
        uint32_t ci;
        if (!ahci_read(engine->dma->controller,
                       port_offset(engine->dma->port, AHCI_PORT_CI),
                       &ci))
            return AHCI_REQUEST_COMPLETION_ERROR;

        if (!(ci & slot_bit))
            break;

        if (duration_elapsed(start, timeout_ns)) {
            /*
             * Preserve caller DMA ownership semantics even on lost/stuck
             * hardware: stop/reset is the DMA barrier before reporting fault.
             */
            void *token = engine->token;
            command_abort_barrier(engine->dma);
            scrub_command_slot(engine->dma);
            request_engine_clear(engine);
            engine->active = false;

            *completion = (struct ahci_request_completion) {
                .token = token,
                .result = AHCI_REQUEST_TRANSPORT,
                .bytes = 0,
            };
            return AHCI_REQUEST_COMPLETION_READY;
        }

        cpu_pause();
    }

    return request_finish(engine, true, completion);
}

bool ahci_request_engine_close(struct ahci_request_engine *engine) {
    if (!engine || !engine->active ||
        engine->state != AHCI_REQUEST_IDLE)
        return false;

    memset(engine, 0, sizeof(*engine));
    return true;
}

static bool ahci_block_add(
        void *context, const struct block_request *request) {
    struct ahci_block_device *device = context;

    if (!device || !device->active || !request ||
        request->payload_bytes > UINT32_MAX)
        return false;

    if (request->operation == BLOCK_READ)
        return ahci_request_add_read(
            &device->engine,
            request->lba,
            request->payload_device_address,
            (uint32_t)request->payload_bytes,
            request->token);

    if (request->operation == BLOCK_WRITE)
        return ahci_request_add_write(
            &device->engine,
            request->lba,
            request->payload_device_address,
            (uint32_t)request->payload_bytes,
            request->token);

    if (request->operation == BLOCK_FLUSH)
        return ahci_request_add_flush(
            &device->engine,
            request->token);

    return false;
}

static bool ahci_block_kick(void *context) {
    struct ahci_block_device *device = context;
    return device && device->active &&
           ahci_request_kick(&device->engine);
}

static enum block_result ahci_block_result_from_request(
        enum ahci_request_result result) {
    if (result == AHCI_REQUEST_OK)
        return BLOCK_RESULT_OK;
    if (result == AHCI_REQUEST_IOERR)
        return BLOCK_RESULT_IOERR;
    return BLOCK_RESULT_TRANSPORT;
}

static enum block_completion_state ahci_block_completion_from_request(
        enum ahci_request_completion_state state,
        const struct ahci_request_completion *source,
        struct block_completion *completion) {
    if (state == AHCI_REQUEST_COMPLETION_ERROR)
        return BLOCK_COMPLETION_ERROR;

    if (state == AHCI_REQUEST_COMPLETION_EMPTY)
        return BLOCK_COMPLETION_EMPTY;

    *completion = (struct block_completion) {
        .token = source->token,
        .result = ahci_block_result_from_request(source->result),
        .bytes = source->bytes,
    };

    return BLOCK_COMPLETION_READY;
}

static enum block_completion_state ahci_block_poll(
        void *context, struct block_completion *completion) {
    struct ahci_block_device *device = context;
    struct ahci_request_completion source = {0};

    if (!device || !device->active)
        return BLOCK_COMPLETION_ERROR;

    enum ahci_request_completion_state state =
        ahci_request_poll(&device->engine, &source);

    return ahci_block_completion_from_request(
        state, &source, completion);
}

static enum block_completion_state ahci_block_wait(
        void *context, uint64_t timeout_ns,
        struct block_completion *completion) {
    struct ahci_block_device *device = context;
    struct ahci_request_completion source = {0};

    if (!device || !device->active)
        return BLOCK_COMPLETION_ERROR;

    enum ahci_request_completion_state state =
        ahci_request_wait(
            &device->engine, timeout_ns, &source);

    return ahci_block_completion_from_request(
        state, &source, completion);
}

static const struct block_device_ops ahci_block_ops = {
    .add = ahci_block_add,
    .kick = ahci_block_kick,
    .poll = ahci_block_poll,
    .wait = ahci_block_wait,
};

bool ahci_block_init(struct ahci_block_device *device,
                     struct ahci_port_dma *dma,
                     struct ahci_irq *irq,
                     uint64_t capacity_sectors,
                     uint32_t logical_sector_bytes,
                     bool flush_supported) {
    if (!device || device->active || device->block.active ||
        device->engine.active ||
        !dma || !dma->active ||
        !irq || !irq->active ||
        !capacity_sectors ||
        capacity_sectors > AHCI_LBA48_LIMIT ||
        logical_sector_bytes != AHCI_LOGICAL_SECTOR_BYTES)
        return false;

    memset(device, 0, sizeof(*device));

    if (!ahci_request_engine_init(
            &device->engine, dma, irq))
        return false;

    /*
     * WRITE DMA EXT is part of this backend now. FLUSH is advertised only
     * when IDENTIFY DEVICE reports FLUSH CACHE EXT support.
     */
    if (!block_device_init(
            &device->block,
            &ahci_block_ops,
            device,
            capacity_sectors,
            logical_sector_bytes,
            false,
            flush_supported)) {
        if (!ahci_request_engine_close(&device->engine))
            panic("AHCI block init lost idle request engine");
        return false;
    }

    device->capacity_sectors = capacity_sectors;
    device->active = true;
    return true;
}

bool ahci_block_close(struct ahci_block_device *device) {
    if (!device || !device->active ||
        !device->block.active ||
        !device->engine.active ||
        device->engine.state != AHCI_REQUEST_IDLE)
        return false;

    /*
     * Single-owner milestone: no request may be outstanding at adapter
     * teardown. The lower AHCI DMA/controller close remains the forceful
     * DMA ownership barrier.
     */
    if (!block_device_deactivate(&device->block))
        return false;

    if (!ahci_request_engine_close(&device->engine))
        panic("AHCI block close lost idle request engine");

    device->capacity_sectors = 0;
    device->active = false;
    return true;
}

struct block_device *ahci_block_device(
        struct ahci_block_device *device) {
    return device && device->active && device->block.active
        ? &device->block : NULL;
}

struct ahci_async_witness {
    uint32_t reads;
    uint32_t irq_deliveries;
    bool wait_path;
    bool poll_path;
    bool reuse;
};

static bool ahci_async_fixture_selftest(
        struct ahci_port_dma *dma,
        struct ahci_irq *irq,
        struct ahci_request_engine *engine,
        struct ahci_async_witness *witness) {
    if (!dma || !irq || !engine || !witness)
        return false;

    enum {
        FIRST_LBA = 8,
        SECOND_LBA = 9,
        FIRST_SEED = 0x51,
        SECOND_SEED = 0xa6,
    };

    uint64_t dma_mask = dma->controller->supports_64bit_dma
        ? UINT64_MAX : UINT32_MAX;

    struct dma_allocation payload = {0};
    if (!dma_alloc_coherent(AHCI_LOGICAL_SECTOR_BYTES,
                            AHCI_LOGICAL_SECTOR_BYTES,
                            dma_mask, &payload))
        return false;

    uint8_t tokens[2] = {0x31, 0x72};
    struct ahci_request_completion completion = {0};

    bool initialized =
        ahci_request_engine_init(engine, dma, irq);

    bool first_added =
        initialized &&
        ahci_request_add_read(
            engine, FIRST_LBA, payload.device_addr,
            AHCI_LOGICAL_SECTOR_BYTES, &tokens[0]);

    uint32_t ci_after_add = UINT32_MAX;
    bool queued_without_issue =
        first_added &&
        ahci_read(dma->controller,
                  port_offset(dma->port, AHCI_PORT_CI),
                  &ci_after_add) &&
        ci_after_add == 0 &&
        engine->state == AHCI_REQUEST_QUEUED &&
        ahci_request_poll(engine, &completion) ==
            AHCI_REQUEST_COMPLETION_EMPTY;

    bool first_kicked =
        queued_without_issue && ahci_request_kick(engine);

    bool first_completed =
        first_kicked &&
        ahci_request_wait(engine, AHCI_ENGINE_TIMEOUT_NS,
                          &completion) ==
            AHCI_REQUEST_COMPLETION_READY &&
        completion.token == &tokens[0] &&
        completion.result == AHCI_REQUEST_OK &&
        completion.bytes == AHCI_LOGICAL_SECTOR_BYTES &&
        ahci_fixture_sector_matches(payload.cpu_addr,
                                    FIRST_SEED) &&
        engine->state == AHCI_REQUEST_IDLE;

    memset(payload.cpu_addr, 0xcc, AHCI_LOGICAL_SECTOR_BYTES);

    bool second_added =
        first_completed &&
        ahci_request_add_read(
            engine, SECOND_LBA, payload.device_addr,
            AHCI_LOGICAL_SECTOR_BYTES, &tokens[1]);

    bool second_kicked =
        second_added && ahci_request_kick(engine);

    bool second_completed = false;
    uint64_t start = monotonic_ns();

    while (second_kicked &&
           !duration_elapsed(start, AHCI_ENGINE_TIMEOUT_NS)) {
        enum ahci_request_completion_state state =
            ahci_request_poll(engine, &completion);

        if (state == AHCI_REQUEST_COMPLETION_READY) {
            second_completed =
                completion.token == &tokens[1] &&
                completion.result == AHCI_REQUEST_OK &&
                completion.bytes ==
                    AHCI_LOGICAL_SECTOR_BYTES;
            break;
        }

        if (state == AHCI_REQUEST_COMPLETION_ERROR)
            break;

        cpu_pause();
    }

    bool second_witness =
        second_completed &&
        ahci_fixture_sector_matches(payload.cpu_addr,
                                    SECOND_SEED) &&
        engine->state == AHCI_REQUEST_IDLE;

    bool closed =
        second_witness &&
        ahci_request_engine_close(engine);

    if (closed) {
        *witness = (struct ahci_async_witness) {
            .reads = 2,
            .irq_deliveries = 2,
            .wait_path = true,
            .poll_path = true,
            .reuse = true,
        };
    }

    if (!dma_free_coherent(&payload))
        panic("AHCI async selftest lost payload DMA allocation");

    return closed;
}

static uint8_t ahci_fixture_byte(uint8_t seed, uint32_t offset) {
    return (uint8_t)(seed + offset * 37U);
}

static bool ahci_fixture_sector_matches(const uint8_t *data,
                                        uint8_t seed) {
    if (!data) return false;

    for (uint32_t i = 0; i < AHCI_LOGICAL_SECTOR_BYTES; i++)
        if (data[i] != ahci_fixture_byte(seed, i))
            return false;

    return true;
}

static bool ahci_read_fixture_selftest(struct ahci_port_dma *dma,
                                       struct ahci_irq *irq,
                                       struct ahci_read_witness *witness) {
    if (!dma || !dma->controller || !irq || !irq->active || !witness)
        return false;

    enum {
        FIRST_LBA = 8,
        SECOND_LBA = 9,
        FIRST_SEED = 0x51,
        SECOND_SEED = 0xa6,
    };

    uint64_t dma_mask = dma->controller->supports_64bit_dma
        ? UINT64_MAX : UINT32_MAX;

    struct dma_allocation payload = {0};
    if (!dma_alloc_coherent(AHCI_LOGICAL_SECTOR_BYTES,
                            AHCI_LOGICAL_SECTOR_BYTES,
                            dma_mask, &payload))
        return false;

    struct ahci_command_witness first = {0};
    struct ahci_command_witness second = {0};

    uint32_t before = ahci_irq_hits(irq);

    bool first_ok =
        ahci_read_dma_ext(dma, FIRST_LBA, 1, &payload, &first) &&
        wait_irq_advance(irq, before) &&
        first.prdbc == AHCI_LOGICAL_SECTOR_BYTES &&
        first.serr == 0 &&
        ahci_fixture_sector_matches(payload.cpu_addr, FIRST_SEED);

    memset(payload.cpu_addr, 0xcc, AHCI_LOGICAL_SECTOR_BYTES);
    dma_wmb();

    before = ahci_irq_hits(irq);

    bool second_ok =
        first_ok &&
        ahci_read_dma_ext(dma, SECOND_LBA, 1, &payload, &second) &&
        wait_irq_advance(irq, before) &&
        second.prdbc == AHCI_LOGICAL_SECTOR_BYTES &&
        second.serr == 0 &&
        ahci_fixture_sector_matches(payload.cpu_addr, SECOND_SEED);

    uint32_t command = 0, ci = UINT32_MAX, sact = UINT32_MAX;
    bool recycled =
        second_ok &&
        command_substrate_witness(dma, &command, &ci, &sact) &&
        ci == 0 && sact == 0;
    (void)command;

    if (recycled) {
        *witness = (struct ahci_read_witness) {
            .first_lba = FIRST_LBA,
            .second_lba = SECOND_LBA,
            .prdbc = second.prdbc,
            .reads = 2,
            .irq_deliveries = 2,
            .status = second.status,
            .witnesses_ok = true,
        };
    }

    if (!dma_free_coherent(&payload))
        panic("AHCI READ lost payload DMA allocation");

    return recycled;
}

static void free_port_dma(struct ahci_port_dma *dma) {
    if (dma->command_table.active &&
        !dma_free_coherent(&dma->command_table))
        panic("AHCI lost command-table DMA allocation");

    if (dma->received_fis.active &&
        !dma_free_coherent(&dma->received_fis))
        panic("AHCI lost received-FIS DMA allocation");

    if (dma->command_list.active &&
        !dma_free_coherent(&dma->command_list))
        panic("AHCI lost command-list DMA allocation");
}

static bool ahci_port_dma_open_internal(
        struct ahci_controller *controller, uint8_t port,
        struct ahci_port_dma *dma, bool allow_unclassified_link) {
    if (!controller || !controller->active || !controller->abar.active ||
        !dma || dma->active || dma->command_list.active ||
        dma->received_fis.active || dma->command_table.active ||
        port >= controller->reported_port_count ||
        !(controller->ports_implemented & BIT(port)) ||
        !controller->ports[port].link_active ||
        (controller->active_dma_ports & BIT(port)))
        return false;

    uint32_t command;
    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD), &command) ||
        (command & AHCI_PXCMD_ENGINE_MASK))
        return false;

    memset(dma, 0, sizeof(*dma));
    dma->controller = controller;
    dma->port = port;
    dma->command_slot = 0;
    dma->ata_classified = controller->ports[port].sata_device;
    bool bus_master_armed = false;

    uint64_t dma_mask = controller->supports_64bit_dma
        ? UINT64_MAX : UINT32_MAX;

    if (!dma_alloc_coherent(AHCI_COMMAND_LIST_BYTES,
                            AHCI_COMMAND_LIST_ALIGNMENT,
                            dma_mask, &dma->command_list))
        goto fail;

    if (!dma_alloc_coherent(AHCI_RECEIVED_FIS_BYTES,
                            AHCI_RECEIVED_FIS_ALIGNMENT,
                            dma_mask, &dma->received_fis))
        goto fail;

    if (!dma_alloc_coherent(AHCI_COMMAND_TABLE_BYTES,
                            AHCI_COMMAND_TABLE_ALIGNMENT,
                            dma_mask, &dma->command_table))
        goto fail;

    if ((dma->command_list.device_addr &
         (AHCI_COMMAND_LIST_ALIGNMENT - 1U)) ||
        (dma->received_fis.device_addr &
         (AHCI_RECEIVED_FIS_ALIGNMENT - 1U)) ||
        (dma->command_table.device_addr &
         (AHCI_COMMAND_TABLE_ALIGNMENT - 1U)))
        goto fail;

    if (!prepare_command_slot(dma))
        goto fail;

    if (!enable_dma_bus_master(controller))
        goto fail;
    bus_master_armed = true;

    if (!program_port_dma_addresses(controller, port, dma))
        goto fail;

    volatile void *port_is =
        ahci_register(controller, port_offset(port, AHCI_PORT_IS));
    volatile void *serr =
        ahci_register(controller, port_offset(port, AHCI_PORT_SERR));

    if (!port_is || !serr)
        goto fail;

    /* Both registers are RWC. Clear stale reset/link state before ownership. */
    mmio_write32(port_is, UINT32_MAX);
    mmio_write32(serr, UINT32_MAX);
    (void)mmio_read32(port_is);
    (void)mmio_read32(serr);

    dma_wmb();

    if (!ahci_read(controller, port_offset(port, AHCI_PORT_CMD), &command))
        goto fail;

    command &= ~(AHCI_PXCMD_ST | AHCI_PXCMD_FR | AHCI_PXCMD_CR);
    command |= AHCI_PXCMD_FRE;

    if (!ahci_write_readback(controller,
                             port_offset(port, AHCI_PORT_CMD),
                             command, AHCI_PXCMD_FRE,
                             AHCI_PXCMD_ST | AHCI_PXCMD_CR))
        goto fail_started;

    if (!wait_port_command(controller, port,
                           AHCI_PXCMD_FRE | AHCI_PXCMD_FR,
                           AHCI_PXCMD_ST | AHCI_PXCMD_CR))
        goto fail_started;

    /*
     * AHCI 1.3.1 permits ST once FRE is running, the link is active, and
     * PxTFD.BSY/DRQ are clear. A signature Register D2H FIS may have been
     * processed before software installed PxFB; an implementation need not
     * replay that old FIS into a newly enabled receive area. PxSIG is the
     * architectural device-class witness. Keep the RFIS byte diagnostic;
     * every actual command still validates its own D2H FIS.
     */
    if (!wait_port_start_ready(controller, port,
                               !allow_unclassified_link))
        goto fail_started;
    if (!allow_unclassified_link)
        dma->ata_classified = true;

    dma_rmb();
    const uint8_t *fis = dma->received_fis.cpu_addr;
    dma->received_fis_type = fis[AHCI_RECEIVED_FIS_RFIS_OFFSET];

    if (!start_command_engine(dma))
        goto fail_started;

    dma->active = true;
    controller->active_dma_ports |= BIT(port);
    return true;

fail_started:
    if (!stop_port_engines(controller, port)) {
        if (!hba_reset(controller))
            panic("AHCI FIS-start rollback failed DMA barrier");
    }

fail:
    if (!clear_port_dma_addresses(controller, port))
        panic("AHCI failed to clear DMA addresses during rollback");

    if (bus_master_armed &&
        !restore_idle_bus_master(controller,
                                 controller->active_dma_ports))
        panic("AHCI failed to restore PCI bus mastering during rollback");

    free_port_dma(dma);
    memset(dma, 0, sizeof(*dma));
    return false;
}

bool ahci_port_dma_open(struct ahci_controller *controller, uint8_t port,
                        struct ahci_port_dma *dma) {
    return ahci_port_dma_open_internal(controller, port, dma, false);
}

bool ahci_port_dma_close(struct ahci_port_dma *dma) {
    if (!dma || !dma->active || !dma->controller)
        return false;

    struct ahci_controller *controller = dma->controller;
    uint8_t port = dma->port;

    if (!controller->active ||
        !(controller->active_dma_ports & BIT(port)))
        return false;

    bool stopped = stop_port_engines(controller, port);

    if (!stopped) {
        if (!hba_reset(controller))
            panic("AHCI port DMA close failed reset barrier");
    }

    if (!clear_port_dma_addresses(controller, port))
        panic("AHCI port DMA close failed address teardown");

    uint32_t remaining_dma_ports =
        controller->active_dma_ports & ~BIT(port);

    /*
     * This is the PCI-level DMA ownership barrier.  Keep all coherent memory
     * alive until the HBA engines are stopped, addresses are zero and BME has
     * returned to its pre-DMA state.
     */
    if (!restore_idle_bus_master(controller, remaining_dma_ports))
        return false;

    free_port_dma(dma);
    controller->active_dma_ports = remaining_dma_ports;
    memset(dma, 0, sizeof(*dma));

    return stopped;
}

bool ahci_controller_close(struct ahci_controller *controller) {
    if (!controller || !controller->active || !controller->claim.active ||
        !controller->abar.active || controller->active_dma_ports ||
        controller->irq_owner)
        return false;

    /* This is the future DMA ownership barrier: no child may survive it. */
    if (!hba_reset(controller) || !ahci_controller_refresh(controller))
        return false;
    if (!mmio_unmap(&controller->abar))
        panic("AHCI close lost ABAR mapping");
    if (!restore_pci_command(controller))
        panic("AHCI close failed PCI command restore");
    if (!pci_device_claim_release(&controller->claim))
        panic("AHCI close lost PCI claim");
    memset(controller, 0, sizeof(*controller));
    return true;
}

static bool ahci_geometry_selftest(void) {
    size_t length = 0;
    const uint8_t identify_cfis[20] = {
        [2] = ATA_COMMAND_IDENTIFY_DEVICE,
    };
    const uint8_t read_cfis[20] = {
        [2] = ATA_COMMAND_READ_DMA_EXT,
    };
    const struct ahci_port_dma unclassified = {0};
    const struct ahci_port_dma classified = {
        .ata_classified = true,
    };
    return ahci_layout_valid(5U, BIT(0) | BIT(5), PAGE_SIZE, &length) &&
           length == AHCI_PORT_BASE + 6U * AHCI_PORT_STRIDE &&
           ahci_layout_valid(31U, UINT32_MAX, 0x2000U, &length) &&
           length == 0x1100U &&
           !ahci_layout_valid(0, 0, PAGE_SIZE, NULL) &&
           !ahci_layout_valid(1, BIT(2), PAGE_SIZE, NULL) &&
           !ahci_layout_valid(31U, UINT32_MAX, PAGE_SIZE, NULL) &&
           port_start_ready_values(0x00000113U, AHCI_SIG_ATA, 0x50U,
                                   true) &&
           port_start_ready_values(0x00000113U, 0, 0x50U, false) &&
           !port_start_ready_values(0x00000112U, AHCI_SIG_ATA, 0x50U,
                                    false) &&
           !port_start_ready_values(0x00000213U, AHCI_SIG_ATA, 0x50U,
                                    false) &&
           !port_start_ready_values(0x00000113U, UINT32_MAX, 0x50U,
                                    true) &&
           !port_start_ready_values(0x00000113U, AHCI_SIG_ATA,
                                    ATA_STATUS_BSY, false) &&
           !port_start_ready_values(0x00000113U, AHCI_SIG_ATA,
                                    ATA_STATUS_DRQ, false) &&
           request_device_class_ready(
               &unclassified, 0, identify_cfis,
               AHCI_IDENTIFY_BYTES, false, true) &&
           !request_device_class_ready(
               &unclassified, AHCI_SIG_ATAPI, identify_cfis,
               AHCI_IDENTIFY_BYTES, false, true) &&
           !request_device_class_ready(
               &unclassified, 0, read_cfis,
               AHCI_LOGICAL_SECTOR_BYTES, false, true) &&
           request_device_class_ready(
               &classified, 0, read_cfis,
               AHCI_LOGICAL_SECTOR_BYTES, false, true) &&
           post_dma_signature_action(0) ==
               AHCI_POST_DMA_IDENTIFY_PROBE &&
           post_dma_signature_action(AHCI_SIG_ATA) ==
               AHCI_POST_DMA_ATA &&
           post_dma_signature_action(AHCI_SIG_ATAPI) ==
               AHCI_POST_DMA_NO_DEVICE &&
           post_dma_signature_action(AHCI_SIG_SEMB) ==
               AHCI_POST_DMA_NO_DEVICE &&
           post_dma_signature_action(AHCI_SIG_PORT_MULTIPLIER) ==
               AHCI_POST_DMA_NO_DEVICE;
}

static bool wait_for_link(struct ahci_controller *controller) {
    uint64_t start = monotonic_ns();
    do {
        if (!ahci_controller_refresh(controller)) return false;
        if (controller->active_link_count) return true;
        cpu_pause();
    } while (!duration_elapsed(start, AHCI_LINK_TIMEOUT_NS));
    return false;
}

enum ahci_sata_wait_result {
    AHCI_SATA_WAIT_ERROR = -1,
    AHCI_SATA_WAIT_NONE = 0,
    AHCI_SATA_WAIT_FOUND = 1,
    AHCI_SATA_WAIT_UNCLASSIFIED = 2,
    AHCI_SATA_WAIT_UNSUPPORTED = 3,
};

static enum ahci_sata_wait_result wait_for_sata_candidate(
        struct ahci_controller *controller, uint8_t *port_out) {
    if (!controller || !port_out) return AHCI_SATA_WAIT_ERROR;
    *port_out = UINT8_MAX;
    bool unclassified_seen = false;
    bool unsupported_seen = false;
    uint8_t unclassified_port = UINT8_MAX;
    uint8_t unsupported_port = UINT8_MAX;
    uint64_t start = monotonic_ns();
    do {
        if (!ahci_controller_refresh(controller)) return AHCI_SATA_WAIT_ERROR;
        unclassified_seen = false;
        unsupported_seen = false;
        unclassified_port = UINT8_MAX;
        unsupported_port = UINT8_MAX;
        for (uint32_t port = 0;
             port < controller->reported_port_count; port++) {
            if (controller->ports[port].sata_device) {
                *port_out = (uint8_t)port;
                return AHCI_SATA_WAIT_FOUND;
            }
            if (!controller->ports[port].link_active) continue;
            if (ahci_signature_unsupported(
                    controller->ports[port].signature)) {
                if (!unsupported_seen)
                    unsupported_port = (uint8_t)port;
                unsupported_seen = true;
                continue;
            }
            if (!unclassified_seen)
                unclassified_port = (uint8_t)port;
            unclassified_seen = true;
        }
        cpu_pause();
    } while (!duration_elapsed(start, AHCI_LINK_TIMEOUT_NS));

    /*
     * Prefer an architectural ATA signature whenever it appears.  Some HBAs
     * do not replay PxSIG after reset until software owns receive-FIS memory;
     * an otherwise ready active link is therefore a bounded IDENTIFY probe
     * candidate, not proof that no device exists.
     */
    if (unclassified_seen) {
        *port_out = unclassified_port;
        return AHCI_SATA_WAIT_UNCLASSIFIED;
    }
    if (unsupported_seen) {
        *port_out = unsupported_port;
        return AHCI_SATA_WAIT_UNSUPPORTED;
    }
    return AHCI_SATA_WAIT_NONE;
}

static const char *identify_failure_name(
        enum ahci_identify_failure failure) {
    switch (failure) {
        case AHCI_IDENTIFY_FAILURE_NONE: return "none";
        case AHCI_IDENTIFY_FAILURE_ALLOC: return "alloc";
        case AHCI_IDENTIFY_FAILURE_COMMAND: return "command";
        case AHCI_IDENTIFY_FAILURE_DATA: return "data";
    }
    return "unknown";
}

static void ahci_disk_open_diagnostic(
        const struct ahci_controller *controller, uint8_t port,
        const char *stage, const char *result,
        enum ahci_identify_failure identify_failure) {
    if (!controller || !controller->device || !stage || !result) return;

    const struct pci_device *device = controller->device;
    uint32_t sata_status = UINT32_MAX;
    uint32_t signature = UINT32_MAX;
    uint32_t task_file_data = UINT32_MAX;
    if (port < controller->reported_port_count &&
        (controller->ports_implemented & BIT(port))) {
        (void)ahci_read(controller, port_offset(port, AHCI_PORT_SSTS),
                        &sata_status);
        (void)ahci_read(controller, port_offset(port, AHCI_PORT_SIG),
                        &signature);
        (void)ahci_read(controller, port_offset(port, AHCI_PORT_TFD),
                        &task_file_data);
    }

    KINFO("ahci",
          "production device=%04x:%02x:%02x.%u stage=%s result=%s "
          "port=%u ssts=%08x sig=%08x tfd=%08x identify=%s",
          device->segment, device->bus, device->device, device->function,
          stage, result, port, sata_status, signature, task_file_data,
          identify_failure_name(identify_failure));
}

static void ahci_disk_open_rollback(struct ahci_disk_device *device) {
    if (device->block.active && !ahci_block_close(&device->block))
        panic("AHCI disk open rollback lost block backend");
    if (device->irq.active && !ahci_irq_close(&device->irq) &&
        device->irq.active)
        panic("AHCI disk open rollback lost IRQ ownership");
    if (device->dma.active && !ahci_port_dma_close(&device->dma) &&
        device->dma.active)
        panic("AHCI disk open rollback lost DMA ownership");
    if (device->controller.active &&
        !ahci_controller_close(&device->controller))
        panic("AHCI disk open rollback lost controller ownership");
    memset(device, 0, sizeof(*device));
}

enum ahci_disk_open_result ahci_disk_open(
        const struct pci_device *pci_device, uint32_t target_cpu,
        struct ahci_disk_device *device) {
    if (!pci_device || !device || device->active ||
        device->controller.active || device->controller.claim.active ||
        device->controller.abar.active ||
        device->dma.active || device->dma.command_list.active ||
        device->dma.received_fis.active || device->dma.command_table.active ||
        device->irq.active || device->irq.msi.active ||
        device->irq.vector.active || device->block.active ||
        device->block.block.active || device->block.engine.active ||
        !ahci_pci_device_supported(pci_device))
        return AHCI_DISK_OPEN_ERROR;

    memset(device, 0, sizeof(*device));
    if (!ahci_controller_open(pci_device, &device->controller))
        return AHCI_DISK_OPEN_ERROR;

    uint8_t port = UINT8_MAX;
    enum ahci_sata_wait_result sata =
        wait_for_sata_candidate(&device->controller, &port);
    if (sata == AHCI_SATA_WAIT_NONE ||
        sata == AHCI_SATA_WAIT_UNSUPPORTED) {
        /* An empty/unsupported HBA is not a driver failure. */
        ahci_disk_open_diagnostic(
            &device->controller, port,
            sata == AHCI_SATA_WAIT_NONE
                ? "no-link" : "unsupported-signature",
            "no-device", AHCI_IDENTIFY_FAILURE_NONE);
        if (!ahci_controller_close(&device->controller))
            panic("AHCI empty controller close failed");
        memset(device, 0, sizeof(*device));
        return AHCI_DISK_OPEN_NO_DEVICE;
    }
    if (sata != AHCI_SATA_WAIT_FOUND &&
        sata != AHCI_SATA_WAIT_UNCLASSIFIED) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "scan", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }

    bool allow_unclassified = sata == AHCI_SATA_WAIT_UNCLASSIFIED;
    if (!ahci_port_dma_open_internal(
            &device->controller, port, &device->dma,
            allow_unclassified)) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "dma-open", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }
    if (allow_unclassified) {
        uint32_t signature;
        if (!ahci_read(&device->controller,
                       port_offset(port, AHCI_PORT_SIG), &signature)) {
            ahci_disk_open_diagnostic(
                &device->controller, port, "post-dma-signature", "error",
                AHCI_IDENTIFY_FAILURE_NONE);
            goto fail;
        }

        enum ahci_post_dma_signature_action action =
            post_dma_signature_action(signature);
        if (action == AHCI_POST_DMA_NO_DEVICE) {
            ahci_disk_open_diagnostic(
                &device->controller, port, "unsupported-signature",
                "no-device", AHCI_IDENTIFY_FAILURE_NONE);
            ahci_disk_open_rollback(device);
            return AHCI_DISK_OPEN_NO_DEVICE;
        }
        if (action == AHCI_POST_DMA_ATA)
            device->dma.ata_classified = true;
    }
    if (!ahci_irq_open(&device->controller, target_cpu, &device->irq)) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "irq-open", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }
    if (!ahci_irq_enable_port(&device->irq, port, AHCI_IO_IRQ_MASK)) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "irq-enable", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }

    uint32_t irq_before = ahci_irq_hits(&device->irq);
    struct ahci_identify_witness identify = {0};
    enum ahci_identify_failure identify_failure =
        AHCI_IDENTIFY_FAILURE_NONE;
    if (!ahci_identify_device(
            &device->dma, &identify, &identify_failure)) {
        uint32_t signature;
        if (allow_unclassified &&
            ahci_read(&device->controller,
                      port_offset(port, AHCI_PORT_SIG), &signature) &&
            post_dma_signature_action(signature) ==
                AHCI_POST_DMA_NO_DEVICE) {
            ahci_disk_open_diagnostic(
                &device->controller, port, "unsupported-signature",
                "no-device", identify_failure);
            ahci_disk_open_rollback(device);
            return AHCI_DISK_OPEN_NO_DEVICE;
        }
        ahci_disk_open_diagnostic(
            &device->controller, port, "identify-command", "error",
            identify_failure);
        goto fail;
    }
    if (!wait_irq_advance(&device->irq, irq_before)) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "identify-irq", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }
    if (!identify.lba48 ||
        identify.logical_sector_bytes != AHCI_LOGICAL_SECTOR_BYTES) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "identify-capability", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }
    if (!ahci_block_init(&device->block, &device->dma, &device->irq,
                         identify.sectors, identify.logical_sector_bytes,
                         identify.flush_ext)) {
        ahci_disk_open_diagnostic(
            &device->controller, port, "block-init", "error",
            AHCI_IDENTIFY_FAILURE_NONE);
        goto fail;
    }

    device->pci_device = pci_device;
    device->port = port;
    device->active = true;
    ahci_disk_open_diagnostic(
        &device->controller, port, "ready", "ready",
        AHCI_IDENTIFY_FAILURE_NONE);
    return AHCI_DISK_OPEN_READY;

fail:
    ahci_disk_open_rollback(device);
    return AHCI_DISK_OPEN_ERROR;
}

bool ahci_disk_close(struct ahci_disk_device *device) {
    if (!device || !device->active) return false;

    /*
     * The publication slot remains DYING and pins are already drained while
     * this aggregate is closed.  Preserve completed teardown stages so a
     * transient failure in a later hardware/config-space stage can be retried
     * without treating the earlier successful close as corruption.
     */
    if (device->block.active && !ahci_block_close(&device->block))
        return false;
    if (device->irq.active && !ahci_irq_close(&device->irq))
        return false;
    if (device->dma.active && !ahci_port_dma_close(&device->dma))
        return false;
    if (device->controller.active &&
        !ahci_controller_close(&device->controller))
        return false;

    memset(device, 0, sizeof(*device));
    return true;
}

struct block_device *ahci_disk_block_device(
        struct ahci_disk_device *device) {
    return device && device->active
        ? ahci_block_device(&device->block) : NULL;
}

static enum ahci_fixture_probe_stage identify_failure_stage(
        enum ahci_identify_failure failure) {
    switch (failure) {
        case AHCI_IDENTIFY_FAILURE_ALLOC:
            return AHCI_FIXTURE_STAGE_IDENTIFY_ALLOC;
        case AHCI_IDENTIFY_FAILURE_COMMAND:
            return AHCI_FIXTURE_STAGE_IDENTIFY_COMMAND;
        case AHCI_IDENTIFY_FAILURE_DATA:
            return AHCI_FIXTURE_STAGE_IDENTIFY_DATA;
        case AHCI_IDENTIFY_FAILURE_NONE:
            return AHCI_FIXTURE_STAGE_IDENTIFY_COMMAND;
    }
    return AHCI_FIXTURE_STAGE_IDENTIFY_COMMAND;
}

static void print_fixture_skip(
        const char *reason, uint32_t controllers, uint32_t ports,
        const struct ahci_fixture_probe_diagnostic *diagnostic) {
    struct ahci_fixture_probe_diagnostic empty = {
        .ghc = UINT32_MAX,
        .command = UINT32_MAX,
        .sata_status = UINT32_MAX,
        .signature = UINT32_MAX,
        .task_file_data = UINT32_MAX,
        .interrupt_status = UINT32_MAX,
        .serr = UINT32_MAX,
        .ci = UINT32_MAX,
        .segment = UINT16_MAX,
        .bus = UINT8_MAX,
        .device = UINT8_MAX,
        .function = 7,
        .port = UINT8_MAX,
        .received_fis_type = UINT8_MAX,
    };
    if (!diagnostic || !diagnostic->has_device)
        diagnostic = &empty;

    kprintf(
        "TEST-DIAG ahci.fixture discovery=skip reason=%s stage=%s "
        "controllers=%u ports=%u device=%04x:%02x:%02x.%u port=%u "
        "ghc=%08x cmd=%08x ssts=%08x sig=%08x tfd=%08x "
        "is=%08x serr=%08x ci=%08x rfis=%02x irq_hits=%u "
        "identify_prdbc=%u sectors=%llu lba48=%u sector=%u\n",
        reason, fixture_stage_name(diagnostic->stage),
        controllers, ports,
        diagnostic->segment, diagnostic->bus, diagnostic->device,
        diagnostic->function, diagnostic->port,
        diagnostic->ghc, diagnostic->command,
        diagnostic->sata_status, diagnostic->signature,
        diagnostic->task_file_data, diagnostic->interrupt_status,
        diagnostic->serr, diagnostic->ci,
        diagnostic->received_fis_type, diagnostic->irq_hits,
        diagnostic->identify_prdbc,
        (unsigned long long)diagnostic->identify_sectors,
        diagnostic->identify_lba48, diagnostic->identify_sector_bytes);
}

static enum selftest_result ahci_find_tagged_fixture(
        struct ahci_fixture_location *location) {
    if (!location) return SELFTEST_FAIL;
    memset(location, 0, sizeof(*location));

    static struct ahci_controller probe_controller;
    static struct ahci_port_dma probe_dma;
    static struct ahci_irq probe_irq;
    static struct ahci_fixture_probe_diagnostic unreadable_diagnostic;
    static struct ahci_fixture_probe_diagnostic malformed_diagnostic;
    static struct ahci_fixture_probe_diagnostic absent_diagnostic;
    memset(&unreadable_diagnostic, 0, sizeof(unreadable_diagnostic));
    memset(&malformed_diagnostic, 0, sizeof(malformed_diagnostic));
    memset(&absent_diagnostic, 0, sizeof(absent_diagnostic));
    bool malformed_seen = false;
    bool unreadable_seen = false;
    uint32_t controllers = 0;
    uint32_t probed_ports = 0;

    for (size_t index = 0; index < pci_device_count(); index++) {
        const struct pci_device *device = pci_device_at(index);
        if (!ahci_pci_device_supported(device)) continue;
        controllers++;

        memset(&probe_controller, 0, sizeof(probe_controller));
        if (!ahci_controller_open(device, &probe_controller)) {
            unreadable_seen = true;
            fixture_diagnostic_capture(
                &unreadable_diagnostic,
                AHCI_FIXTURE_STAGE_CONTROLLER_OPEN, device,
                &probe_controller, UINT8_MAX, NULL, NULL, NULL);
            continue;
        }

        bool online = wait_for_link(&probe_controller);
        if (!online) {
            unreadable_seen = true;
            fixture_diagnostic_capture(
                &unreadable_diagnostic, AHCI_FIXTURE_STAGE_LINK, device,
                &probe_controller, UINT8_MAX, NULL, NULL, NULL);
        }
        for (uint32_t port = 0;
             online && port < probe_controller.reported_port_count; port++) {
            if (!probe_controller.ports[port].link_active) continue;
            probed_ports++;

            memset(&probe_dma, 0, sizeof(probe_dma));
            memset(&probe_irq, 0, sizeof(probe_irq));
            bool dma_opened = ahci_port_dma_open(
                &probe_controller, (uint8_t)port, &probe_dma);
            bool irq_opened = dma_opened &&
                ahci_irq_open(&probe_controller, cpu_id(), &probe_irq);
            bool irq_enabled = irq_opened &&
                ahci_irq_enable_port(&probe_irq, (uint8_t)port,
                                     AHCI_IO_IRQ_MASK);

            uint32_t identify_before = irq_enabled
                ? ahci_irq_hits(&probe_irq) : 0;
            struct ahci_identify_witness identify = {0};
            enum ahci_identify_failure identify_failure =
                AHCI_IDENTIFY_FAILURE_NONE;
            bool identify_command = irq_enabled &&
                ahci_identify_device(
                    &probe_dma, &identify, &identify_failure);
            bool identify_irq = identify_command &&
                wait_irq_advance(&probe_irq, identify_before);
            bool identified = identify_irq && identify.lba48 &&
                identify.logical_sector_bytes == AHCI_LOGICAL_SECTOR_BYTES;

            struct ahci_fixture_tag tag = {0};
            enum ahci_fixture_probe_stage tag_failure =
                AHCI_FIXTURE_STAGE_NONE;
            enum ahci_fixture_tag_result tag_result =
                AHCI_FIXTURE_TAG_UNREADABLE;
            enum ahci_fixture_probe_stage unreadable_stage =
                AHCI_FIXTURE_STAGE_NONE;

            if (!dma_opened) {
                unreadable_stage = AHCI_FIXTURE_STAGE_PORT_DMA_OPEN;
            } else if (!irq_opened) {
                unreadable_stage = AHCI_FIXTURE_STAGE_IRQ_OPEN;
            } else if (!irq_enabled) {
                unreadable_stage = AHCI_FIXTURE_STAGE_IRQ_ENABLE;
            } else if (!identify_command) {
                unreadable_stage = identify_failure_stage(identify_failure);
            } else if (!identify_irq) {
                unreadable_stage = AHCI_FIXTURE_STAGE_IDENTIFY_IRQ;
            } else if (!identified) {
                unreadable_stage = AHCI_FIXTURE_STAGE_IDENTIFY_CAPABILITY;
            } else {
                tag_result = ahci_read_fixture_tag(
                    &probe_dma, &probe_irq, identify.sectors,
                    identify.logical_sector_bytes, &tag, &tag_failure);
                if (tag_result == AHCI_FIXTURE_TAG_UNREADABLE)
                    unreadable_stage = tag_failure;
            }

            if (unreadable_stage != AHCI_FIXTURE_STAGE_NONE) {
                unreadable_seen = true;
                fixture_diagnostic_capture(
                    &unreadable_diagnostic, unreadable_stage, device,
                    &probe_controller, (uint8_t)port, &probe_dma,
                    &probe_irq, &identify);
            }
            malformed_seen = malformed_seen ||
                tag_result == AHCI_FIXTURE_TAG_MALFORMED;
            if (tag_result == AHCI_FIXTURE_TAG_MALFORMED)
                fixture_diagnostic_capture(
                    &malformed_diagnostic, AHCI_FIXTURE_STAGE_TAG_PARSE,
                    device, &probe_controller, (uint8_t)port,
                    &probe_dma, &probe_irq, &identify);
            if (tag_result == AHCI_FIXTURE_TAG_ABSENT)
                fixture_diagnostic_capture(
                    &absent_diagnostic, AHCI_FIXTURE_STAGE_TAG_PARSE,
                    device, &probe_controller, (uint8_t)port,
                    &probe_dma, &probe_irq, &identify);

            bool irq_closed = !probe_irq.active ||
                ahci_irq_close(&probe_irq);
            bool dma_closed = !probe_dma.active ||
                ahci_port_dma_close(&probe_dma);
            if (!irq_closed || !dma_closed) {
                (void)ahci_controller_close(&probe_controller);
                return SELFTEST_FAIL;
            }

            if (tag_result == AHCI_FIXTURE_TAG_VALID) {
                bool controller_closed =
                    ahci_controller_close(&probe_controller);
                if (!controller_closed) return SELFTEST_FAIL;
                *location = (struct ahci_fixture_location) {
                    .device = device,
                    .tag = tag,
                    .port = (uint8_t)port,
                };
                return SELFTEST_PASS;
            }
        }

        if (!ahci_controller_close(&probe_controller))
            return SELFTEST_FAIL;
    }

    const char *reason = malformed_seen ? "malformed-tag" :
                         unreadable_seen ? "unreadable" :
                         controllers ? "tag-absent" : "controller-absent";
    const struct ahci_fixture_probe_diagnostic *diagnostic =
        malformed_seen ? &malformed_diagnostic :
        unreadable_seen ? &unreadable_diagnostic :
        controllers ? &absent_diagnostic : NULL;
    print_fixture_skip(reason, controllers, probed_ports, diagnostic);
    return SELFTEST_SKIP;
}

enum selftest_result ahci_block_selftest(void) {
    enum {
        FIXTURE_LBA = 8,
        FIXTURE_SEED = 0x51,
        SCRATCH_SEED = 0x3d,

        REQUEST_READ_FIXTURE = 0,
        REQUEST_WRITE_SCRATCH,
        REQUEST_FLUSH,
        REQUEST_READBACK,
        REQUEST_OUT_OF_RANGE,
        REQUEST_MISALIGNED,
        REQUEST_COUNT,
    };

    static struct ahci_controller controller;
    static struct ahci_port_dma dma;
    static struct ahci_irq irq;
    static struct ahci_block_device block;
    static struct dma_allocation payload;
    static struct block_request requests[REQUEST_COUNT];
    static uint8_t tokens[REQUEST_COUNT];

    memset(&controller, 0, sizeof(controller));
    memset(&dma, 0, sizeof(dma));
    memset(&irq, 0, sizeof(irq));
    memset(&block, 0, sizeof(block));
    memset(&payload, 0, sizeof(payload));
    memset(requests, 0, sizeof(requests));
    memset(tokens, 0, sizeof(tokens));

    bool exercised = false;
    bool block_closed = false;
    bool irq_closed = false;
    bool dma_closed = false;
    bool controller_closed = false;
    bool payload_freed = false;

    uint64_t capacity = 0;
    uint32_t sector_bytes = 0;
    uint32_t irq_delta = 0;

    struct ahci_fixture_location location = {0};
    enum selftest_result applicability =
        ahci_find_tagged_fixture(&location);
    if (applicability != SELFTEST_PASS) return applicability;

    const struct pci_device *fixture = location.device;
    if (!ahci_controller_open(fixture, &controller) ||
        !wait_for_link(&controller))
        goto cleanup;

    uint8_t port = location.port;

    if (port >= controller.reported_port_count ||
        !controller.ports[port].link_active ||
        !ahci_port_dma_open(&controller, port, &dma) ||
        !ahci_irq_open(&controller, cpu_id(), &irq) ||
        !ahci_irq_enable_port(
            &irq, port, AHCI_IO_IRQ_MASK))
        goto cleanup;

    uint32_t identify_irq_before = ahci_irq_hits(&irq);
    struct ahci_identify_witness identify = {0};

    struct ahci_fixture_tag tag = {0};
    if (!ahci_identify_device(&dma, &identify, NULL) ||
        !wait_irq_advance(&irq, identify_irq_before) ||
        !identify.lba48 ||
        !identify.flush_ext ||
        identify.sectors != location.tag.capacity_sectors ||
        identify.logical_sector_bytes !=
            AHCI_LOGICAL_SECTOR_BYTES ||
        ahci_read_fixture_tag(&dma, &irq, identify.sectors,
                              identify.logical_sector_bytes, &tag, NULL) !=
            AHCI_FIXTURE_TAG_VALID ||
        tag.version != location.tag.version ||
        tag.capacity_sectors != location.tag.capacity_sectors ||
        tag.scratch_lba != location.tag.scratch_lba ||
        tag.scratch_sectors != location.tag.scratch_sectors ||
        !ahci_block_init(
            &block, &dma, &irq,
            identify.sectors,
            identify.logical_sector_bytes,
            identify.flush_ext))
        goto cleanup;

    struct block_device *generic =
        ahci_block_device(&block);

    if (!generic ||
        generic->capacity_blocks != identify.sectors ||
        generic->logical_block_size !=
            AHCI_LOGICAL_SECTOR_BYTES ||
        generic->read_only ||
        !generic->flush_supported)
        goto cleanup;

    capacity = generic->capacity_blocks;
    sector_bytes = generic->logical_block_size;

    uint64_t dma_mask = controller.supports_64bit_dma
        ? UINT64_MAX : UINT32_MAX;

    if (!dma_alloc_coherent(
            AHCI_LOGICAL_SECTOR_BYTES,
            AHCI_LOGICAL_SECTOR_BYTES,
            dma_mask,
            &payload))
        goto cleanup;

    for (uint32_t i = 0; i < REQUEST_COUNT; i++)
        tokens[i] = (uint8_t)(0x20U + i);

    requests[REQUEST_READ_FIXTURE] =
        (struct block_request) {
            .operation = BLOCK_READ,
            .lba = FIXTURE_LBA,
            .payload_device_address = payload.device_addr,
            .payload_bytes = AHCI_LOGICAL_SECTOR_BYTES,
            .token = &tokens[REQUEST_READ_FIXTURE],
        };

    requests[REQUEST_WRITE_SCRATCH] =
        (struct block_request) {
            .operation = BLOCK_WRITE,
            .lba = tag.scratch_lba,
            .payload_device_address = payload.device_addr,
            .payload_bytes = AHCI_LOGICAL_SECTOR_BYTES,
            .token = &tokens[REQUEST_WRITE_SCRATCH],
        };

    requests[REQUEST_FLUSH] =
        (struct block_request) {
            .operation = BLOCK_FLUSH,
            .token = &tokens[REQUEST_FLUSH],
        };

    requests[REQUEST_READBACK] =
        (struct block_request) {
            .operation = BLOCK_READ,
            .lba = tag.scratch_lba,
            .payload_device_address = payload.device_addr,
            .payload_bytes = AHCI_LOGICAL_SECTOR_BYTES,
            .token = &tokens[REQUEST_READBACK],
        };

    requests[REQUEST_OUT_OF_RANGE] =
        (struct block_request) {
            .operation = BLOCK_READ,
            .lba = capacity,
            .payload_device_address = payload.device_addr,
            .payload_bytes = AHCI_LOGICAL_SECTOR_BYTES,
            .token = &tokens[REQUEST_OUT_OF_RANGE],
        };

    requests[REQUEST_MISALIGNED] =
        (struct block_request) {
            .operation = BLOCK_READ,
            .lba = 0,
            .payload_device_address = payload.device_addr,
            .payload_bytes =
                AHCI_LOGICAL_SECTOR_BYTES - 1U,
            .token = &tokens[REQUEST_MISALIGNED],
        };

    bool rejected =
        !block_device_add(
            generic, &requests[REQUEST_OUT_OF_RANGE]) &&
        !block_device_add(
            generic, &requests[REQUEST_MISALIGNED]);

    struct block_completion completion = {0};

    memset(payload.cpu_addr, 0xa5,
           AHCI_LOGICAL_SECTOR_BYTES);

    uint32_t irq_before_io = ahci_irq_hits(&irq);

    /*
     * READ through wait(). The queued READ owns the only command slot, so a
     * valid WRITE must be rejected until completion is consumed.
     */
    bool read_added =
        rejected &&
        block_device_add(
            generic, &requests[REQUEST_READ_FIXTURE]);

    bool bounded =
        read_added &&
        !block_device_add(
            generic, &requests[REQUEST_WRITE_SCRATCH]);

    bool read_kicked =
        bounded && block_device_kick(generic);

    bool read_completed =
        read_kicked &&
        block_device_wait(
            generic,
            AHCI_ENGINE_TIMEOUT_NS,
            &completion) ==
                BLOCK_COMPLETION_READY &&
        completion.token ==
            &tokens[REQUEST_READ_FIXTURE] &&
        completion.result == BLOCK_RESULT_OK &&
        completion.bytes ==
            AHCI_LOGICAL_SECTOR_BYTES &&
        ahci_fixture_sector_matches(
            payload.cpu_addr, FIXTURE_SEED);

    /*
     * Device-bound DMA. kick() supplies the DMA write barrier before PxCI.
     */
    for (uint32_t i = 0;
         i < AHCI_LOGICAL_SECTOR_BYTES; i++)
        ((uint8_t *)payload.cpu_addr)[i] =
            ahci_fixture_byte(SCRATCH_SEED, i);

    bool write_added =
        read_completed &&
        block_device_add(
            generic, &requests[REQUEST_WRITE_SCRATCH]);

    bool write_kicked =
        write_added && block_device_kick(generic);

    bool write_completed =
        write_kicked &&
        block_device_wait(
            generic,
            AHCI_ENGINE_TIMEOUT_NS,
            &completion) ==
                BLOCK_COMPLETION_READY &&
        completion.token ==
            &tokens[REQUEST_WRITE_SCRATCH] &&
        completion.result == BLOCK_RESULT_OK &&
        completion.bytes ==
            AHCI_LOGICAL_SECTOR_BYTES;

    /*
     * FLUSH CACHE EXT has PRDTL=0 and reports a zero-byte completion.
     */
    bool flush_added =
        write_completed &&
        block_device_add(
            generic, &requests[REQUEST_FLUSH]);

    bool flush_kicked =
        flush_added && block_device_kick(generic);

    bool flush_completed =
        flush_kicked &&
        block_device_wait(
            generic,
            AHCI_ENGINE_TIMEOUT_NS,
            &completion) ==
                BLOCK_COMPLETION_READY &&
        completion.token ==
            &tokens[REQUEST_FLUSH] &&
        completion.result == BLOCK_RESULT_OK &&
        completion.bytes == 0;

    /*
     * Destroy the CPU witness, then prove the written bytes came back from
     * SATA through the generic block path. Consume this final command by poll.
     */
    memset(payload.cpu_addr, 0,
           AHCI_LOGICAL_SECTOR_BYTES);

    bool readback_added =
        flush_completed &&
        block_device_add(
            generic, &requests[REQUEST_READBACK]);

    bool readback_kicked =
        readback_added && block_device_kick(generic);

    bool readback_completed = false;
    uint64_t start = monotonic_ns();

    while (readback_kicked &&
           !duration_elapsed(
               start, AHCI_ENGINE_TIMEOUT_NS)) {
        enum block_completion_state state =
            block_device_poll(generic, &completion);

        if (state == BLOCK_COMPLETION_READY) {
            readback_completed =
                completion.token ==
                    &tokens[REQUEST_READBACK] &&
                completion.result == BLOCK_RESULT_OK &&
                completion.bytes ==
                    AHCI_LOGICAL_SECTOR_BYTES;
            break;
        }

        if (state == BLOCK_COMPLETION_ERROR)
            break;

        cpu_pause();
    }

    bool readback_witness =
        readback_completed &&
        ahci_fixture_sector_matches(
            payload.cpu_addr, SCRATCH_SEED);

    bool drained =
        readback_witness &&
        block_device_poll(generic, &completion) ==
            BLOCK_COMPLETION_EMPTY;

    irq_delta = ahci_irq_hits(&irq) - irq_before_io;

    exercised =
        drained &&
        irq_delta == 4U &&
        block.engine.state == AHCI_REQUEST_IDLE;

    block_closed =
        exercised &&
        ahci_block_close(&block);

cleanup:
    /*
     * On failure, caller DMA remains allocated until the hardware path has
     * been quiesced. IRQ teardown prevents new delivery, port close supplies
     * the ST/CR/FRE/FR + reset fallback DMA barrier, and only then do we free
     * the payload.
     */
    if (!block_closed && block.block.active)
        (void)block_device_deactivate(&block.block);

    if (irq.active)
        irq_closed = ahci_irq_close(&irq);
    else
        irq_closed = true;

    if (dma.active)
        dma_closed = ahci_port_dma_close(&dma);
    else
        dma_closed = true;

    if (controller.active)
        controller_closed =
            ahci_controller_close(&controller);
    else
        controller_closed = true;

    if (payload.active)
        payload_freed =
            dma_free_coherent(&payload);
    else
        payload_freed = true;

    bool ok =
        exercised &&
        block_closed &&
        irq_closed &&
        dma_closed &&
        controller_closed &&
        payload_freed;

    memset(&block, 0, sizeof(block));
    memset(&payload, 0, sizeof(payload));

    if (ok) {
        kprintf(
            "TEST-DIAG block.ahci capacity=%llu sector=%u "
            "read=ok reads=2 write=ok writes=1 "
            "flush=ok flushes=1 readback=ok "
            "wait=ok poll=ok depth=1 bounded=ok "
            "ro=0 flush_supported=1 "
            "witnesses=ok irq=%u fixture=tagged "
            "tag_version=%u scratch=%llu+%u close=ok\n",
            (unsigned long long)capacity,
            sector_bytes,
            irq_delta, tag.version,
            (unsigned long long)tag.scratch_lba,
            tag.scratch_sectors);
    }

    return ok ? SELFTEST_PASS : SELFTEST_FAIL;
}


enum selftest_result ahci_selftest(void) {
    if (!ahci_geometry_selftest()) return SELFTEST_FAIL;

    struct ahci_fixture_location location = {0};
    enum selftest_result applicability =
        ahci_find_tagged_fixture(&location);
    if (applicability != SELFTEST_PASS) return applicability;

    /*
     * Selftests run serially and are intentionally non-reentrant. Keep the
     * large ownership objects out of the kernel stack; STACK-CHECK enforces
     * a 1024-byte frame ceiling.
     */
    static struct ahci_controller controller;
    static struct ahci_port_dma port_dma;
    static struct ahci_irq irq;
    static struct ahci_request_engine async_engine;

    memset(&controller, 0, sizeof(controller));
    memset(&port_dma, 0, sizeof(port_dma));
    memset(&irq, 0, sizeof(irq));
    memset(&async_engine, 0, sizeof(async_engine));

    for (size_t index = 0; index < pci_device_count(); index++) {
        const struct pci_device *device = pci_device_at(index);
        if (device != location.device)
            continue;
        if (!ahci_controller_open(device, &controller)) return SELFTEST_FAIL;

        bool online = wait_for_link(&controller);
        if (!online) {
            if (!ahci_controller_close(&controller)) return SELFTEST_FAIL;
            return SELFTEST_FAIL;
        }
        uint8_t test_port = location.port;
        if (test_port >= controller.reported_port_count ||
            !controller.ports[test_port].link_active) {
            (void)ahci_controller_close(&controller);
            return SELFTEST_FAIL;
        }

        uint16_t pci_command_before_dma = 0;
        bool pci_command_before_ok =
            pci_config_read16(device, 0x04,
                              &pci_command_before_dma);

        memset(&port_dma, 0, sizeof(port_dma));
        bool fis_opened =
            pci_command_before_ok &&
            ahci_port_dma_open(&controller, test_port, &port_dma);

        uint16_t pci_command_during_dma = 0;
        bool bme_live =
            fis_opened &&
            pci_config_read16(device, 0x04,
                              &pci_command_during_dma) &&
            (pci_command_during_dma & PCI_COMMAND_MEMORY) &&
            (pci_command_during_dma & PCI_COMMAND_BUS_MASTER);
        uint8_t received_fis_type =
            fis_opened ? port_dma.received_fis_type : 0;

        uint32_t engine_command = 0;
        uint32_t engine_ci = UINT32_MAX;
        uint32_t engine_sact = UINT32_MAX;
        bool command_ready =
            fis_opened &&
            command_substrate_witness(&port_dma,
                                      &engine_command,
                                      &engine_ci,
                                      &engine_sact);
        (void)engine_command;

        memset(&irq, 0, sizeof(irq));
        bool irq_opened =
            command_ready &&
            ahci_irq_open(&controller, cpu_id(), &irq);
        uint8_t msi_vector =
            irq_opened ? irq.vector.irq.vector : 0;

        bool irq_enabled =
            irq_opened &&
            ahci_irq_enable_port(&irq, test_port,
                                 AHCI_IO_IRQ_MASK);

        uint32_t identify_irq_before =
            irq_enabled ? ahci_irq_hits(&irq) : 0;

        struct ahci_identify_witness identify = {0};
        bool identify_ok =
            irq_enabled &&
            ahci_identify_device(&port_dma, &identify, NULL);

        bool identify_irq =
            identify_ok &&
            wait_irq_advance(&irq, identify_irq_before);

        /*
         * Dedicated fixture is exactly 4 MiB = 8192 logical 512-byte sectors.
         * QEMU ide-hd also advertises LBA48 and ATA fixed-disk config 0x0040.
         */
        bool identify_fixture =
            identify_ok &&
            identify.general_config == 0x0040U &&
            identify.lba48 &&
            identify.sectors == 8192U &&
            identify.logical_sector_bytes == AHCI_LOGICAL_SECTOR_BYTES &&
            identify.prdbc == AHCI_IDENTIFY_BYTES;

        struct ahci_read_witness read = {0};
        bool read_ok =
            identify_fixture && identify_irq &&
            ahci_read_fixture_selftest(&port_dma, &irq, &read);

        memset(&async_engine, 0, sizeof(async_engine));
        struct ahci_async_witness async = {0};
        bool async_ok =
            read_ok &&
            ahci_async_fixture_selftest(
                &port_dma, &irq, &async_engine, &async);

        uint32_t irq_hits =
            irq_opened ? ahci_irq_hits(&irq) : 0;
        uint32_t irq_deliveries =
            (identify_irq ? 1U : 0U) +
            read.irq_deliveries +
            async.irq_deliveries;

        bool irq_closed =
            !irq_opened || ahci_irq_close(&irq);

        bool fis_closed =
            irq_closed && fis_opened &&
            ahci_port_dma_close(&port_dma);

        uint16_t pci_command_after_dma = 0;
        bool original_bme =
            (pci_command_before_dma &
             PCI_COMMAND_BUS_MASTER) != 0;
        bool bme_restored =
            fis_closed &&
            pci_config_read16(device, 0x04,
                              &pci_command_after_dma) &&
            (pci_command_after_dma & PCI_COMMAND_MEMORY) &&
            (((pci_command_after_dma &
               PCI_COMMAND_BUS_MASTER) != 0) == original_bme);

        bool fis_classified =
            fis_closed && ahci_controller_refresh(&controller) &&
            controller.ports[test_port].sata_device &&
            controller.ports[test_port].signature == AHCI_SIG_ATA;

        if (!fis_classified) {
            (void)ahci_controller_close(&controller);
            return SELFTEST_FAIL;
        }

        uint32_t version = controller.version;
        uint32_t pi = controller.ports_implemented;
        uint8_t reported = controller.reported_port_count;
        uint8_t implemented = controller.implemented_port_count;
        uint8_t active = controller.active_link_count;
        uint8_t sata = controller.sata_device_count;
        bool reset = controller.reset_completed;
        bool boh_supported = controller.bios_handoff_supported;
        bool boh_forced = controller.bios_handoff_forced;
        bool msi = controller.supports_msi;
        bool msix = controller.supports_msix;
        bool s64a = controller.supports_64bit_dma;
        uint32_t port_command = controller.ports[test_port].command;
        uint32_t port_ssts = controller.ports[test_port].sata_status;
        uint32_t port_signature = controller.ports[test_port].signature;
        uint32_t port_tfd = controller.ports[test_port].task_file_data;

        bool closed = ahci_controller_close(&controller);
        bool reopen_opened = closed &&
            ahci_controller_open(device, &controller);
        bool reopened = reopen_opened && wait_for_link(&controller);
        bool reclosed = reopen_opened && ahci_controller_close(&controller);
        bool ok = online && test_port != UINT8_MAX &&
                  fis_opened && command_ready &&
                  bme_live &&
                  irq_opened && irq_enabled &&
                  identify_ok && identify_fixture && identify_irq &&
                  read_ok && read.witnesses_ok &&
                  async_ok && async.reads == 2U &&
                  async.wait_path && async.poll_path && async.reuse &&
                  irq_deliveries == 5U &&
                  irq_hits >= irq_deliveries &&
                  irq_closed &&
                  fis_closed && bme_restored && fis_classified &&
                  reset && closed && reopened && reclosed;
        if (!ok) return SELFTEST_FAIL;

        uint32_t minor = version & 0xffffU;
        kprintf("TEST-DIAG driver.ahci version=%u.%u.%u pi=%08x "
                "reported=%u implemented=%u active=%u sata=%u "
                "test_port=%u device=%04x:%02x:%02x.%u "
                "fixture=tagged tag_version=%u scratch=%llu+%u "
                "cmd=%08x ssts=%08x sig=%08x tfd=%08x "
                "fis=ok rfis=%02x s64a=%u "
                "bme=ok original=%u "
                "engine=ok slot=0 prdtl=0 ci=%08x sact=%08x "
                "identify=ok prdbc=%u sectors=%llu lba48=%u status=%02x "
                "read=ok reads=%u first=%llu second=%llu "
                "prdbc=%u witnesses=ok status=%02x "
                "async=ok reads=%u wait=ok poll=ok reuse=ok "
                "msi=%u msix=%u irq=ok vector=%u hits=%u deliveries=%u "
                "boh=%s reset=ok reopen=ok close=ok\n",
                version >> 16, minor >> 8, minor & 0xffU, pi, reported,
                implemented, active, sata, test_port,
                device->segment, device->bus, device->device,
                device->function, location.tag.version,
                (unsigned long long)location.tag.scratch_lba,
                location.tag.scratch_sectors, port_command,
                port_ssts, port_signature, port_tfd,
                received_fis_type, s64a,
                original_bme,
                engine_ci, engine_sact,
                identify.prdbc,
                (unsigned long long)identify.sectors,
                identify.lba48, identify.status,
                read.reads,
                (unsigned long long)read.first_lba,
                (unsigned long long)read.second_lba,
                read.prdbc, read.status,
                async.reads,
                msi, msix, msi_vector,
                irq_hits, irq_deliveries,
                !boh_supported ? "none" : boh_forced ? "forced" : "firmware");
        return SELFTEST_PASS;
    }
    return SELFTEST_FAIL;
}
