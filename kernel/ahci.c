/* SPDX-License-Identifier: Unlicense */
#include "ahci.h"
#include "limine_requests.h"
#include "page_table.h"
#include "physical_memory.h"

#define AHCI_PXCMD_ST   (1U << 0)
#define AHCI_PXCMD_FRE  (1U << 4)
#define AHCI_PXCMD_FR   (1U << 14)
#define AHCI_PXCMD_CR   (1U << 15)

#define AHCI_PXIS_TFES  (1U << 30)
#define AHCI_PXTFD_ERR  (1U << 0)
#define AHCI_PXTFD_DRQ  (1U << 3)
#define AHCI_PXTFD_BSY  (1U << 7)

#define AHCI_CMD_LIST_OFFSET  0x000U
#define AHCI_FIS_OFFSET       0x400U
#define AHCI_CMD_TABLE_OFFSET 0x800U

#define AHCI_DMA_PAGES           16U /* 64 KiB = 128 sectors */
#define AHCI_MAX_SECTORS_PER_CMD ((AHCI_DMA_PAGES * 4096U) / 512U)
#define AHCI_MAX_MAPPED_PORTS    30U /* Ports 0..29 fit in the first 4 KiB MMIO page */
#define AHCI_CMD_POLL_LIMIT      5000000U
#define AHCI_PORT_POLL_LIMIT     1000000U

static struct ahci_hba_memory *hba_mem = NULL;
static struct ahci_device ahci_devices[AHCI_MAX_PORTS];
static size_t active_ahci_device_count = 0;
static bool ahci_initialized = false;

static void mem_zero(void *ptr, size_t len) {
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0U;
}

static void mem_copy(void *dst, const void *src, size_t len) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < len; i++) d[i] = s[i];
}

static inline void str_copy(char *dest, const char *src, size_t max_len) {
    size_t i = 0;
    while (src[i] != '\0' && i + 1U < max_len) {
        dest[i] = src[i];
        i++;
    }
    dest[i] = '\0';
}

static void ata_copy_string(char *dest, const uint16_t *words, size_t word_count, size_t dest_size) {
    size_t pos = 0;
    for (size_t i = 0; i < word_count && pos + 2U < dest_size; i++) {
        dest[pos++] = (char)((words[i] >> 8) & 0xFFU);
        dest[pos++] = (char)(words[i] & 0xFFU);
    }
    while (pos > 0U && (dest[pos - 1U] == ' ' || dest[pos - 1U] == '\0')) {
        pos--;
    }
    dest[pos] = '\0';
}

static inline void str_format_port_name(char *dest, uint32_t port_idx) {
    dest[0] = 's';
    dest[1] = 'd';
    dest[2] = (char)('a' + (port_idx % 26U));
    dest[3] = '\0';
}

static bool ahci_stop_cmd(struct ahci_port_registers *port) {
    /* AHCI 1.3.1 Section 10.1.2: clear ST and wait for CR=0 before clearing FRE. */
    port->cmd &= ~AHCI_PXCMD_ST;
    __asm__ volatile ("mfence" : : : "memory");
    bool cr_cleared = false;
    for (uint32_t i = 0; i < AHCI_PORT_POLL_LIMIT; i++) {
        if ((port->cmd & AHCI_PXCMD_CR) == 0U) {
            cr_cleared = true;
            break;
        }
        __asm__ volatile ("pause");
    }
    if (!cr_cleared) return false;

    port->cmd &= ~AHCI_PXCMD_FRE;
    __asm__ volatile ("mfence" : : : "memory");
    for (uint32_t i = 0; i < AHCI_PORT_POLL_LIMIT; i++) {
        if ((port->cmd & AHCI_PXCMD_FR) == 0U) {
            return true;
        }
        __asm__ volatile ("pause");
    }
    return false;
}

static bool ahci_start_cmd(struct ahci_port_registers *port) {
    for (uint32_t i = 0; i < AHCI_PORT_POLL_LIMIT; i++) {
        if ((port->cmd & AHCI_PXCMD_CR) == 0U) {
            port->cmd |= AHCI_PXCMD_FRE;
            __asm__ volatile ("mfence" : : : "memory");
            port->cmd |= AHCI_PXCMD_ST;
            __asm__ volatile ("mfence" : : : "memory");
            return true;
        }
        __asm__ volatile ("pause");
    }
    return false;
}

static bool ahci_wait_port_ready(struct ahci_port_registers *port) {
    for (uint32_t i = 0; i < AHCI_CMD_POLL_LIMIT; i++) {
        if ((port->tfd & (AHCI_PXTFD_BSY | AHCI_PXTFD_DRQ)) == 0U) {
            return true;
        }
        __asm__ volatile ("pause");
    }
    return false;
}

static bool ahci_issue_cmd0(struct ahci_port_registers *port,
                            struct ahci_device *dev,
                            uint8_t ata_cmd,
                            uint64_t lba,
                            uint32_t sector_count,
                            bool use_lba) {
    if (!ahci_wait_port_ready(port)) return false;

    const uint32_t byte_count = sector_count * 512U;
    if (byte_count == 0U || sector_count > AHCI_MAX_SECTORS_PER_CMD) return false;

    struct ahci_cmd_header *cmd_hdr = (struct ahci_cmd_header *)(uintptr_t)(dev->meta_virt + AHCI_CMD_LIST_OFFSET);
    struct ahci_cmd_table *cmd_tbl = (struct ahci_cmd_table *)(uintptr_t)(dev->meta_virt + AHCI_CMD_TABLE_OFFSET);

    mem_zero(cmd_tbl, 256U);
    cmd_hdr[0].flags0 = (uint8_t)(sizeof(struct fis_reg_h2d) / sizeof(uint32_t)); /* CFL=5, read (W=0) */
    cmd_hdr[0].flags1 = 0U;
    cmd_hdr[0].prdtl = 1U;
    cmd_hdr[0].prdbc = 0U;

    const uint64_t tbl_phys = dev->meta_phys + AHCI_CMD_TABLE_OFFSET;
    cmd_hdr[0].ctba = (uint32_t)(tbl_phys & 0xFFFFFFFFULL);
    cmd_hdr[0].ctbau = (uint32_t)(tbl_phys >> 32);

    cmd_tbl->prdt[0].dba = (uint32_t)(dev->dma_phys & 0xFFFFFFFFULL);
    cmd_tbl->prdt[0].dbau = (uint32_t)(dev->dma_phys >> 32);
    cmd_tbl->prdt[0].reserved = 0U;
    cmd_tbl->prdt[0].dbc = byte_count - 1U; /* 0-indexed byte count */

    struct fis_reg_h2d *fis = (struct fis_reg_h2d *)(uintptr_t)cmd_tbl->cfis;
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->pmport_c = 0x80U; /* Command bit */
    fis->command = ata_cmd;
    fis->device = use_lba ? (uint8_t)(1U << 6) : 0U;
    fis->lba0 = (uint8_t)(lba & 0xFFULL);
    fis->lba1 = (uint8_t)((lba >> 8) & 0xFFULL);
    fis->lba2 = (uint8_t)((lba >> 16) & 0xFFULL);
    fis->lba3 = (uint8_t)((lba >> 24) & 0xFFULL);
    fis->lba4 = (uint8_t)((lba >> 32) & 0xFFULL);
    fis->lba5 = (uint8_t)((lba >> 40) & 0xFFULL);
    if (use_lba) {
        fis->count_low = (uint8_t)(sector_count & 0xFFU);
        fis->count_high = (uint8_t)((sector_count >> 8) & 0xFFU);
    } else {
        fis->count_low = 0U;
        fis->count_high = 0U;
    }

    port->serr = 0xFFFFFFFFU;
    port->is = 0xFFFFFFFFU;
    __asm__ volatile ("mfence" : : : "memory");
    port->ci = 1U;
    __asm__ volatile ("mfence" : : : "memory");

    for (uint32_t poll = 0; poll < AHCI_CMD_POLL_LIMIT; poll++) {
        if ((port->ci & 1U) == 0U) {
            if ((port->is & AHCI_PXIS_TFES) != 0U) return false;
            if ((port->tfd & AHCI_PXTFD_ERR) != 0U) return false;
            __asm__ volatile ("lfence" : : : "memory");
            return true;
        }
        if ((port->is & AHCI_PXIS_TFES) != 0U) return false;
        __asm__ volatile ("pause");
    }
    return false;
}

static int ahci_block_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buffer) {
    if (dev == NULL || dev->driver_data == NULL) return -1;
    struct ahci_device *ahci_dev = (struct ahci_device *)dev->driver_data;
    return ahci_read_sectors(ahci_dev, lba, count, buffer);
}

static int ahci_block_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buffer) {
    if (dev == NULL || dev->driver_data == NULL) return -1;
    struct ahci_device *ahci_dev = (struct ahci_device *)dev->driver_data;
    return ahci_write_sectors(ahci_dev, lba, count, buffer);
}

static int ahci_block_flush(struct block_device *dev) {
    (void)dev;
    return 0;
}

int ahci_read_sectors(struct ahci_device *dev, uint64_t lba, uint32_t count, void *buf) {
    if (dev == NULL || !dev->active || !dev->dma_ready || buf == NULL || count == 0U) return -1;
    if (hba_mem == NULL || dev->port_number >= AHCI_MAX_MAPPED_PORTS) return -1;
    if (dev->signature != SATA_SIG_ATA) return -1;

    /* Overflow-safe capacity bounds check */
    if (lba >= dev->sector_count || (uint64_t)count > dev->sector_count - lba) {
        return -1;
    }

    struct ahci_port_registers *port = &hba_mem->ports[dev->port_number];
    uint8_t *out = (uint8_t *)buf;
    uint32_t remaining = count;
    uint64_t current_lba = lba;

    while (remaining > 0U) {
        const uint32_t chunk = (remaining > AHCI_MAX_SECTORS_PER_CMD) ? AHCI_MAX_SECTORS_PER_CMD : remaining;
        mem_zero(dev->dma_virt, (size_t)chunk * 512U);
        if (!ahci_issue_cmd0(port, dev, ATA_CMD_READ_DMA_EXT, current_lba, chunk, true)) {
            return -1;
        }
        mem_copy(out, dev->dma_virt, (size_t)chunk * 512U);
        out += (size_t)chunk * 512U;
        current_lba += (uint64_t)chunk;
        remaining -= chunk;
    }
    return 0;
}

int ahci_write_sectors(struct ahci_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    (void)dev;
    (void)lba;
    (void)count;
    (void)buf;
    /* Read-only milestone: reject writes instead of returning fake success. */
    return -1;
}

static bool ahci_identify_device(struct ahci_port_registers *port, struct ahci_device *dev) {
    mem_zero(dev->dma_virt, 512U);
    if (!ahci_issue_cmd0(port, dev, ATA_CMD_IDENTIFY, 0ULL, 1U, false)) {
        return false;
    }

    const uint16_t *id = (const uint16_t *)(uintptr_t)dev->dma_virt;
    ata_copy_string(dev->serial, &id[10], 10U, sizeof(dev->serial));
    ata_copy_string(dev->model, &id[27], 20U, sizeof(dev->model));

    /* Word 83 bit 10 indicates 48-bit LBA support */
    if ((id[83] & (1U << 10)) != 0U) {
        dev->sector_count = ((uint64_t)id[100]) |
                            ((uint64_t)id[101] << 16) |
                            ((uint64_t)id[102] << 32) |
                            ((uint64_t)id[103] << 48);
    } else {
        dev->sector_count = ((uint64_t)id[60]) | ((uint64_t)id[61] << 16);
    }

    return dev->sector_count > 0ULL;
}

static void ahci_free_device_dma(struct ahci_device *dev) {
    if (dev->dma_phys != 0ULL) {
        for (size_t i = 0; i < AHCI_DMA_PAGES; i++) {
            (void)physical_allocator_free(dev->dma_phys + (uint64_t)i * 4096ULL);
        }
        dev->dma_phys = 0ULL;
        dev->dma_virt = NULL;
    }
    if (dev->meta_phys != 0ULL) {
        (void)physical_allocator_free(dev->meta_phys);
        dev->meta_phys = 0ULL;
        dev->meta_virt = NULL;
    }
    dev->dma_ready = false;
}

static void probe_port(uint32_t port_no) {
    if (hba_mem == NULL || port_no >= AHCI_MAX_MAPPED_PORTS) return;
    if (active_ahci_device_count >= AHCI_MAX_PORTS) return;
    if (limine_hhdm_request.response == NULL) return;

    struct ahci_port_registers *port = &hba_mem->ports[port_no];
    const uint32_t ssts = port->ssts;
    const uint8_t det = (uint8_t)(ssts & 0x0FU);
    const uint8_t ipm = (uint8_t)((ssts >> 8) & 0x0FU);
    if (det != 3U || ipm != 1U) return; /* No active device link */

    const uint32_t sig = port->sig;
    if (sig != SATA_SIG_ATA) return; /* Only real ATA DMA disks in this increment */

    struct ahci_device *dev = &ahci_devices[active_ahci_device_count];
    *dev = (struct ahci_device){0};
    dev->port_number = port_no;
    dev->signature = sig;

    const uint64_t hhdm = limine_hhdm_request.response->offset;
    if (!physical_allocator_allocate(&dev->meta_phys)) return;
    if (!physical_allocator_allocate_contiguous(AHCI_DMA_PAGES, &dev->dma_phys)) {
        ahci_free_device_dma(dev);
        return;
    }

    dev->meta_virt = (uint8_t *)(uintptr_t)(hhdm + dev->meta_phys);
    dev->dma_virt = (uint8_t *)(uintptr_t)(hhdm + dev->dma_phys);
    mem_zero(dev->meta_virt, 4096U);
    mem_zero(dev->dma_virt, AHCI_DMA_PAGES * 4096U);

    if (!ahci_stop_cmd(port)) {
        ahci_free_device_dma(dev);
        return;
    }

    /* Make sure AHCI port DMA buffers are coherent before IDENTIFY */
    const uint64_t clb_phys = dev->meta_phys + AHCI_CMD_LIST_OFFSET;
    const uint64_t fb_phys = dev->meta_phys + AHCI_FIS_OFFSET;
    port->clb = (uint32_t)(clb_phys & 0xFFFFFFFFULL);
    port->clbu = (uint32_t)(clb_phys >> 32);
    port->fb = (uint32_t)(fb_phys & 0xFFFFFFFFULL);
    port->fbu = (uint32_t)(fb_phys >> 32);
    port->serr = 0xFFFFFFFFU;
    port->is = 0xFFFFFFFFU;
    port->ie = 0U; /* Polling mode: disable port IRQ generation */
    __asm__ volatile ("mfence" : : : "memory");

    if (!ahci_start_cmd(port)) {
        ahci_free_device_dma(dev);
        return;
    }

    dev->dma_ready = true;
    if (!ahci_identify_device(port, dev)) {
        (void)ahci_stop_cmd(port);
        ahci_free_device_dma(dev);
        return;
    }
    dev->active = true;

    /* Initialize and register read-only block device */
    char dev_name[BLOCK_DEV_NAME_MAX];
    str_format_port_name(dev_name, (uint32_t)active_ahci_device_count);
    str_copy(dev->block_dev.name, dev_name, BLOCK_DEV_NAME_MAX);
    dev->block_dev.type = BLOCK_DEV_TYPE_SATA;
    dev->block_dev.block_size = 512U;
    dev->block_dev.total_blocks = dev->sector_count;
    dev->block_dev.capacity_bytes = dev->sector_count * 512ULL;
    dev->block_dev.read_only = true;
    dev->block_dev.driver_data = dev;
    dev->block_dev.ops.read_blocks = ahci_block_read;
    dev->block_dev.ops.write_blocks = ahci_block_write;
    dev->block_dev.ops.flush = ahci_block_flush;

    if (block_dev_register(&dev->block_dev) < 0) {
        (void)ahci_stop_cmd(port);
        ahci_free_device_dma(dev);
        dev->active = false;
        return;
    }
    active_ahci_device_count++;
}

bool ahci_initialize(void) {
    if (ahci_initialized) return true;
    for (size_t i = 0; i < AHCI_MAX_PORTS; i++) {
        ahci_devices[i] = (struct ahci_device){0};
    }
    active_ahci_device_count = 0;

    struct pci_device controllers[4];
    size_t count = pci_find_by_class(PCI_CLASS_MASS_STORAGE, PCI_SUBCLASS_STORAGE_SATA, PCI_PROGIF_SATA_AHCI, controllers, 4);
    if (count > 0U) {
        const uint32_t bar5 = controllers[0].bar[5];
        if (bar5 != 0U && (bar5 & 1U) == 0U) {
            /* Enable Memory Space (bit 1) and Bus Master (bit 2) for real DMA */
            uint16_t cmd = pci_read_config_u16(controllers[0].bus, controllers[0].slot, controllers[0].func, 0x04U);
            cmd |= 0x0006U;
            pci_write_config_u16(controllers[0].bus, controllers[0].slot, controllers[0].func, 0x04U, cmd);

            const uint64_t phys_addr = (uint64_t)(bar5 & ~0x0FU);
            uint64_t virt_addr = 0ULL;
            if (vm_map_mmio_page(phys_addr, &virt_addr)) {
                hba_mem = (struct ahci_hba_memory *)(uintptr_t)virt_addr;
                hba_mem->ghc |= (1U << 31); /* Enable AHCI mode */
                __asm__ volatile ("mfence" : : : "memory");

                const uint32_t pi = hba_mem->pi;
                for (uint32_t p = 0; p < AHCI_MAX_MAPPED_PORTS; p++) {
                    if ((pi & (1U << p)) != 0U) {
                        probe_port(p);
                    }
                }
            }
        }
    }

    ahci_initialized = true;
    return true;
}

size_t ahci_get_port_count(void) {
    return active_ahci_device_count;
}

struct ahci_device *ahci_get_device(uint32_t index) {
    if (index >= active_ahci_device_count) return NULL;
    return &ahci_devices[index];
}

#ifdef DAWN_KERNEL_TEST
static uint8_t ahci_test_buf[1024];

static bool str_starts_with(const uint8_t *buf, size_t buf_len, const char *prefix) {
    for (size_t i = 0; prefix[i] != '\0'; i++) {
        if (i >= buf_len || buf[i] != (uint8_t)prefix[i]) return false;
    }
    return true;
}

/* Self-test */
bool ahci_self_test(void) {
    /* 1. Verify FIS Reg H2D construction and structure sizes */
    struct fis_reg_h2d fis = {0};
    fis.fis_type = FIS_TYPE_REG_H2D;
    fis.pmport_c = 0x80U;
    fis.command = ATA_CMD_READ_DMA_EXT;
    fis.device = 1U << 6;
    fis.lba0 = 0x10U;
    fis.lba1 = 0x20U;
    fis.lba2 = 0x30U;
    fis.count_low = 8U;

    if (fis.fis_type != 0x27U || fis.command != 0x25U || (fis.device & (1U << 6)) == 0U) {
        return false;
    }
    if (sizeof(struct ahci_cmd_header) != 32U) return false;
    if (sizeof(struct ahci_prdt_entry) != 16U) return false;

    /* 2. Verify synthetic block registration API */
    struct ahci_device synth_dev = {0};
    synth_dev.port_number = 0U;
    synth_dev.signature = SATA_SIG_ATA;
    synth_dev.sector_count = 1048576ULL;
    synth_dev.active = true;
    str_copy(synth_dev.model, "Test SATA SSD", sizeof(synth_dev.model));
    str_copy(synth_dev.serial, "DAWN0001", sizeof(synth_dev.serial));

    str_copy(synth_dev.block_dev.name, "test_sda", BLOCK_DEV_NAME_MAX);
    synth_dev.block_dev.type = BLOCK_DEV_TYPE_SATA;
    synth_dev.block_dev.block_size = 512U;
    synth_dev.block_dev.total_blocks = synth_dev.sector_count;
    synth_dev.block_dev.capacity_bytes = synth_dev.sector_count * 512ULL;
    synth_dev.block_dev.read_only = true;
    synth_dev.block_dev.driver_data = &synth_dev;
    synth_dev.block_dev.ops.read_blocks = ahci_block_read;
    synth_dev.block_dev.ops.write_blocks = ahci_block_write;
    synth_dev.block_dev.ops.flush = ahci_block_flush;

    int dev_id = block_dev_register(&synth_dev.block_dev);
    if (dev_id < 0) return false;

    struct block_device *lookup_dev = block_dev_lookup("test_sda");
    if (lookup_dev == NULL || lookup_dev->id != (uint32_t)dev_id) {
        block_dev_unregister((uint32_t)dev_id);
        return false;
    }
    if (lookup_dev->capacity_bytes != 536870912ULL) {
        block_dev_unregister((uint32_t)dev_id);
        return false;
    }
    block_dev_unregister((uint32_t)dev_id);

    /* 3. Mandatory live QEMU ICH9 AHCI DMA read + IDENTIFY verification */
    struct block_device *sda = block_dev_lookup("sda");
    if (sda == NULL || !sda->read_only || sda->total_blocks != 2048ULL) {
        return false;
    }

    /* Single-sector DMA read: Sector 0 */
    mem_zero(ahci_test_buf, sizeof(ahci_test_buf));
    if (sda->ops.read_blocks(sda, 0ULL, 1U, ahci_test_buf) != 0) return false;
    if (!str_starts_with(ahci_test_buf, 512U, "DAWN-OS AHCI DMA VERIFIED\n")) return false;

    /* Single-sector DMA read: Sector 1 */
    mem_zero(ahci_test_buf, sizeof(ahci_test_buf));
    if (sda->ops.read_blocks(sda, 1ULL, 1U, ahci_test_buf) != 0) return false;
    if (!str_starts_with(ahci_test_buf, 512U, "SECTOR1-PATTERN-0123456789ABCDEF\n")) return false;

    /* Multi-sector DMA read: Sectors 0..1 */
    mem_zero(ahci_test_buf, sizeof(ahci_test_buf));
    if (sda->ops.read_blocks(sda, 0ULL, 2U, ahci_test_buf) != 0) return false;
    if (!str_starts_with(ahci_test_buf, 512U, "DAWN-OS AHCI DMA VERIFIED\n")) return false;
    if (!str_starts_with(ahci_test_buf + 512U, 512U, "SECTOR1-PATTERN-0123456789ABCDEF\n")) return false;

    /* Negative tests: bounds, overflow, invalid args, read-only write rejection */
    if (sda->ops.read_blocks(sda, 2048ULL, 1U, ahci_test_buf) == 0) return false;
    if (sda->ops.read_blocks(sda, 2047ULL, 2U, ahci_test_buf) == 0) return false;
    if (sda->ops.read_blocks(sda, UINT64_MAX, 2U, ahci_test_buf) == 0) return false;
    if (sda->ops.read_blocks(sda, 0ULL, 0U, ahci_test_buf) == 0) return false;
    if (sda->ops.read_blocks(sda, 0ULL, 1U, NULL) == 0) return false;
    if (sda->ops.write_blocks(sda, 0ULL, 1U, ahci_test_buf) == 0) return false;

    return true;
}
#endif
