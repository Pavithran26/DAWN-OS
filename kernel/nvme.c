/* SPDX-License-Identifier: Unlicense */
#include "nvme.h"
#include "limine_requests.h"
#include "page_table.h"
#include "physical_memory.h"

#define NVME_MAX_CONTROLLERS 2U
#define NVME_CC_EN           (1U << 0)
#define NVME_CC_IOSQES_64    (6U << 16)
#define NVME_CC_IOCQES_16    (4U << 20)
#define NVME_CSTS_RDY        (1U << 0)
#define NVME_CSTS_CFS        (1U << 1)
#define NVME_POLL_LIMIT      5000000U

static struct nvme_controller controllers[NVME_MAX_CONTROLLERS];
static size_t controller_count = 0;
static bool nvme_initialized = false;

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

static void nvme_copy_ascii(char *dest, const uint8_t *src, size_t src_len, size_t dest_size) {
    size_t max = (src_len < dest_size - 1U) ? src_len : (dest_size - 1U);
    for (size_t i = 0; i < max; i++) {
        dest[i] = (char)src[i];
    }
    while (max > 0U && (dest[max - 1U] == ' ' || dest[max - 1U] == '\0')) {
        max--;
    }
    dest[max] = '\0';
}

static void nvme_write_sq_doorbell(struct nvme_controller *ctrl, uint16_t qid, uint16_t tail) {
    const uint32_t offset = 2U * (uint32_t)qid * ctrl->doorbell_stride;
    volatile uint32_t *db = (volatile uint32_t *)(uintptr_t)(ctrl->doorbells + offset);
    *db = (uint32_t)tail;
}

static void nvme_write_cq_doorbell(struct nvme_controller *ctrl, uint16_t qid, uint16_t head) {
    const uint32_t offset = (2U * (uint32_t)qid + 1U) * ctrl->doorbell_stride;
    volatile uint32_t *db = (volatile uint32_t *)(uintptr_t)(ctrl->doorbells + offset);
    *db = (uint32_t)head;
}

static bool nvme_wait_ready(struct nvme_controller_registers *regs, bool want_ready) {
    for (uint32_t i = 0; i < NVME_POLL_LIMIT; i++) {
        const uint32_t csts = regs->csts;
        if (want_ready && (csts & NVME_CSTS_CFS) != 0U) return false;
        const bool is_ready = (csts & NVME_CSTS_RDY) != 0U;
        if (is_ready == want_ready) return true;
        __asm__ volatile ("pause");
    }
    return false;
}

static bool nvme_submit_and_wait(struct nvme_controller *ctrl,
                                 struct nvme_queue_state *q,
                                 struct nvme_sqe *cmd) {
    const uint16_t cid = q->next_cid++;
    cmd->cid = cid;
    q->sq[q->sq_tail] = *cmd;

    q->sq_tail = (uint16_t)((q->sq_tail + 1U) % NVME_QUEUE_DEPTH);
    __asm__ volatile ("mfence" : : : "memory");
    nvme_write_sq_doorbell(ctrl, q->qid, q->sq_tail);
    __asm__ volatile ("mfence" : : : "memory");

    bool completed = false;
    uint16_t status = 0U;
    uint16_t done_cid = 0U;

    for (uint32_t poll = 0; poll < NVME_POLL_LIMIT; poll++) {
        __asm__ volatile ("lfence" : : : "memory");
        const volatile struct nvme_cqe *cqe = (const volatile struct nvme_cqe *)&q->cq[q->cq_head];
        const uint16_t st = cqe->status;
        if ((st & 1U) == (uint16_t)q->cq_phase) {
            status = st;
            done_cid = cqe->cid;
            completed = true;
            break;
        }
        __asm__ volatile ("pause");
    }

    if (!completed) return false;

    q->cq_head = (uint16_t)((q->cq_head + 1U) % NVME_QUEUE_DEPTH);
    if (q->cq_head == 0U) {
        q->cq_phase ^= 1U;
    }
    nvme_write_cq_doorbell(ctrl, q->qid, q->cq_head);

    /* Status bits 15:1 must be 0 (Generic Success) and CID must match. */
    if (done_cid != cid) return false;
    if ((status >> 1) != 0U) return false;
    return true;
}

static void nvme_free_ctrl_dma(struct nvme_controller *ctrl) {
    if (ctrl->io_q.sq_phys != 0ULL) { (void)physical_allocator_free(ctrl->io_q.sq_phys); ctrl->io_q.sq_phys = 0ULL; }
    if (ctrl->io_q.cq_phys != 0ULL) { (void)physical_allocator_free(ctrl->io_q.cq_phys); ctrl->io_q.cq_phys = 0ULL; }
    if (ctrl->admin_q.sq_phys != 0ULL) { (void)physical_allocator_free(ctrl->admin_q.sq_phys); ctrl->admin_q.sq_phys = 0ULL; }
    if (ctrl->admin_q.cq_phys != 0ULL) { (void)physical_allocator_free(ctrl->admin_q.cq_phys); ctrl->admin_q.cq_phys = 0ULL; }
    if (ctrl->dma_phys != 0ULL) { (void)physical_allocator_free(ctrl->dma_phys); ctrl->dma_phys = 0ULL; }
    ctrl->dma_virt = NULL;
    ctrl->dma_ready = false;
}

static bool nvme_init_queue(struct nvme_queue_state *q, uint16_t qid, uint64_t hhdm) {
    q->qid = qid;
    q->sq_tail = 0U;
    q->cq_head = 0U;
    q->cq_phase = 1U;
    q->next_cid = 1U;
    if (!physical_allocator_allocate(&q->sq_phys)) return false;
    if (!physical_allocator_allocate(&q->cq_phys)) return false;
    q->sq = (struct nvme_sqe *)(uintptr_t)(hhdm + q->sq_phys);
    q->cq = (struct nvme_cqe *)(uintptr_t)(hhdm + q->cq_phys);
    mem_zero(q->sq, 4096U);
    mem_zero(q->cq, 4096U);
    return true;
}

static int nvme_block_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buffer) {
    if (dev == NULL || dev->driver_data == NULL) return -1;
    struct nvme_namespace *ns = (struct nvme_namespace *)dev->driver_data;
    return nvme_read(ns, lba, count, buffer);
}

static int nvme_block_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buffer) {
    if (dev == NULL || dev->driver_data == NULL) return -1;
    struct nvme_namespace *ns = (struct nvme_namespace *)dev->driver_data;
    return nvme_write(ns, lba, count, buffer);
}

static int nvme_block_flush(struct block_device *dev) {
    (void)dev;
    return 0;
}

int nvme_read(struct nvme_namespace *ns, uint64_t lba, uint32_t count, void *buffer) {
    if (ns == NULL || !ns->active || ns->ctrl == NULL || !ns->ctrl->dma_ready) return -1;
    if (buffer == NULL || count == 0U || ns->block_size == 0U || ns->block_size > 4096U) return -1;

    /* Overflow-safe capacity bounds check */
    if (lba >= ns->size_blocks || (uint64_t)count > ns->size_blocks - lba) {
        return -1;
    }

    struct nvme_controller *ctrl = ns->ctrl;
    const uint32_t max_blocks_per_cmd = 4096U / ns->block_size;
    uint8_t *out = (uint8_t *)buffer;
    uint32_t remaining = count;
    uint64_t current_lba = lba;

    while (remaining > 0U) {
        const uint32_t chunk = (remaining > max_blocks_per_cmd) ? max_blocks_per_cmd : remaining;
        const size_t bytes = (size_t)chunk * (size_t)ns->block_size;

        mem_zero(ctrl->dma_virt, bytes);
        struct nvme_sqe cmd = {0};
        cmd.opcode = NVME_IO_CMD_READ;
        cmd.nsid = ns->nsid;
        cmd.prp1 = ctrl->dma_phys;
        cmd.prp2 = 0ULL;
        cmd.cdw10 = (uint32_t)(current_lba & 0xFFFFFFFFULL);
        cmd.cdw11 = (uint32_t)(current_lba >> 32);
        cmd.cdw12 = chunk - 1U; /* 0-based NLB */

        if (!nvme_submit_and_wait(ctrl, &ctrl->io_q, &cmd)) {
            return -1;
        }
        mem_copy(out, ctrl->dma_virt, bytes);
        out += bytes;
        current_lba += (uint64_t)chunk;
        remaining -= chunk;
    }
    return 0;
}

int nvme_write(struct nvme_namespace *ns, uint64_t lba, uint32_t count, const void *buffer) {
    (void)ns;
    (void)lba;
    (void)count;
    (void)buffer;
    /* Read-only milestone: reject writes instead of returning fake success. */
    return -1;
}

bool nvme_initialize(void) {
    if (nvme_initialized) return true;
    for (size_t i = 0; i < NVME_MAX_CONTROLLERS; i++) {
        controllers[i] = (struct nvme_controller){0};
    }
    controller_count = 0;

    if (limine_hhdm_request.response == NULL) {
        nvme_initialized = true;
        return true;
    }
    const uint64_t hhdm = limine_hhdm_request.response->offset;

    struct pci_device nvme_pci[NVME_MAX_CONTROLLERS];
    size_t count = pci_find_by_class(PCI_CLASS_MASS_STORAGE, PCI_SUBCLASS_STORAGE_NVME, PCI_PROGIF_NVME, nvme_pci, NVME_MAX_CONTROLLERS);

    for (size_t i = 0; i < count && controller_count < NVME_MAX_CONTROLLERS; i++) {
        const uint32_t bar0 = nvme_pci[i].bar[0];
        const uint32_t bar1 = nvme_pci[i].bar[1];
        if (bar0 == 0U || (bar0 & 1U) != 0U) continue;

        /* Enable Memory Space (bit 1) and Bus Master (bit 2) for DMA */
        uint16_t pci_cmd = pci_read_config_u16(nvme_pci[i].bus, nvme_pci[i].slot, nvme_pci[i].func, 0x04U);
        pci_cmd |= 0x0006U;
        pci_write_config_u16(nvme_pci[i].bus, nvme_pci[i].slot, nvme_pci[i].func, 0x04U, pci_cmd);

        uint64_t phys_base = (uint64_t)(bar0 & ~0x0FU);
        if ((bar0 & 0x04U) != 0U) {
            phys_base |= ((uint64_t)bar1) << 32;
        }

        uint64_t regs_virt = 0ULL;
        uint64_t db_virt = 0ULL;
        if (!vm_map_mmio_page(phys_base, &regs_virt) ||
            !vm_map_mmio_page(phys_base + 0x1000ULL, &db_virt)) {
            continue;
        }

        struct nvme_controller *ctrl = &controllers[controller_count];
        *ctrl = (struct nvme_controller){0};
        ctrl->regs = (struct nvme_controller_registers *)(uintptr_t)regs_virt;
        ctrl->doorbells = (volatile uint8_t *)(uintptr_t)db_virt;

        const uint64_t cap = ctrl->regs->cap;
        ctrl->max_queue_entries = (uint32_t)((cap & 0xFFFFU) + 1U);
        ctrl->doorbell_stride = (uint32_t)(4U << ((cap >> 32) & 0x0FU));
        if (ctrl->max_queue_entries < NVME_QUEUE_DEPTH ||
            (3U * ctrl->doorbell_stride + 4U) > 4096U) {
            continue;
        }

        /* Disable controller before reconfiguring Admin Queues */
        ctrl->regs->cc &= ~NVME_CC_EN;
        __asm__ volatile ("mfence" : : : "memory");
        if (!nvme_wait_ready(ctrl->regs, false)) continue;

        /* Allocate Admin queues, I/O queues, and single-page 4 KiB DMA buffer */
        if (!physical_allocator_allocate(&ctrl->dma_phys) ||
            !nvme_init_queue(&ctrl->admin_q, 0U, hhdm) ||
            !nvme_init_queue(&ctrl->io_q, 1U, hhdm)) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }
        ctrl->dma_virt = (uint8_t *)(uintptr_t)(hhdm + ctrl->dma_phys);
        mem_zero(ctrl->dma_virt, 4096U);

        /* Mask all interrupts (polling mode) and configure Admin Queue registers */
        ctrl->regs->intms = 0xFFFFFFFFU;
        ctrl->regs->aqa = (((uint32_t)NVME_QUEUE_DEPTH - 1U) << 16) | ((uint32_t)NVME_QUEUE_DEPTH - 1U);
        ctrl->regs->asq = ctrl->admin_q.sq_phys;
        ctrl->regs->acq = ctrl->admin_q.cq_phys;
        __asm__ volatile ("mfence" : : : "memory");

        /* Enable controller: 4 KiB pages (MPS=0), 64-byte SQEs, 16-byte CQEs */
        ctrl->regs->cc = NVME_CC_IOCQES_16 | NVME_CC_IOSQES_64 | NVME_CC_EN;
        __asm__ volatile ("mfence" : : : "memory");
        if (!nvme_wait_ready(ctrl->regs, true)) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }

        /* 1. Identify Controller (CNS=1) */
        mem_zero(ctrl->dma_virt, 4096U);
        struct nvme_sqe id_ctrl = {0};
        id_ctrl.opcode = NVME_ADMIN_CMD_IDENTIFY;
        id_ctrl.prp1 = ctrl->dma_phys;
        id_ctrl.cdw10 = 1U;
        if (!nvme_submit_and_wait(ctrl, &ctrl->admin_q, &id_ctrl)) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }
        nvme_copy_ascii(ctrl->serial, ctrl->dma_virt + 4U, 20U, sizeof(ctrl->serial));
        nvme_copy_ascii(ctrl->model, ctrl->dma_virt + 24U, 40U, sizeof(ctrl->model));
        nvme_copy_ascii(ctrl->firmware, ctrl->dma_virt + 64U, 8U, sizeof(ctrl->firmware));

        /* 2. Identify Namespace 1 (CNS=0, NSID=1) */
        mem_zero(ctrl->dma_virt, 4096U);
        struct nvme_sqe id_ns = {0};
        id_ns.opcode = NVME_ADMIN_CMD_IDENTIFY;
        id_ns.nsid = 1U;
        id_ns.prp1 = ctrl->dma_phys;
        id_ns.cdw10 = 0U;
        if (!nvme_submit_and_wait(ctrl, &ctrl->admin_q, &id_ns)) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }
        uint64_t nsze = 0ULL;
        mem_copy(&nsze, ctrl->dma_virt, sizeof(nsze));
        const uint8_t flbas = (uint8_t)(ctrl->dma_virt[26U] & 0x0FU);
        const uint8_t lbads = ctrl->dma_virt[128U + (size_t)flbas * 4U + 2U];
        if (nsze == 0ULL || lbads < 9U || lbads > 12U) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }
        const uint32_t block_size = 1U << lbads;

        /* 3. Create I/O Completion Queue 1 (polling, physically contiguous) */
        struct nvme_sqe mk_cq = {0};
        mk_cq.opcode = NVME_ADMIN_CMD_CREATE_CQ;
        mk_cq.prp1 = ctrl->io_q.cq_phys;
        mk_cq.cdw10 = (((uint32_t)NVME_QUEUE_DEPTH - 1U) << 16) | 1U;
        mk_cq.cdw11 = 1U; /* PC=1, IEN=0 */
        if (!nvme_submit_and_wait(ctrl, &ctrl->admin_q, &mk_cq)) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }

        /* 4. Create I/O Submission Queue 1 bound to CQ 1 */
        struct nvme_sqe mk_sq = {0};
        mk_sq.opcode = NVME_ADMIN_CMD_CREATE_SQ;
        mk_sq.prp1 = ctrl->io_q.sq_phys;
        mk_sq.cdw10 = (((uint32_t)NVME_QUEUE_DEPTH - 1U) << 16) | 1U;
        mk_sq.cdw11 = (1U << 16) | 1U; /* CQID=1, PC=1 */
        if (!nvme_submit_and_wait(ctrl, &ctrl->admin_q, &mk_sq)) {
            nvme_free_ctrl_dma(ctrl);
            continue;
        }

        ctrl->dma_ready = true;
        ctrl->active = true;

        /* Register primary namespace nvme0n1 as read-only block device */
        struct nvme_namespace *ns = &ctrl->namespaces[0];
        ns->nsid = 1U;
        ns->block_size = block_size;
        ns->size_blocks = nsze;
        ns->ctrl = ctrl;
        ns->active = true;

        str_copy(ns->block_dev.name, "nvme0n1", BLOCK_DEV_NAME_MAX);
        ns->block_dev.type = BLOCK_DEV_TYPE_NVME;
        ns->block_dev.block_size = ns->block_size;
        ns->block_dev.total_blocks = ns->size_blocks;
        ns->block_dev.capacity_bytes = ns->size_blocks * (uint64_t)ns->block_size;
        ns->block_dev.read_only = true;
        ns->block_dev.driver_data = ns;
        ns->block_dev.ops.read_blocks = nvme_block_read;
        ns->block_dev.ops.write_blocks = nvme_block_write;
        ns->block_dev.ops.flush = nvme_block_flush;

        if (block_dev_register(&ns->block_dev) < 0) {
            nvme_free_ctrl_dma(ctrl);
            ns->active = false;
            ctrl->active = false;
            continue;
        }
        ctrl->namespace_count = 1U;
        controller_count++;
    }

    nvme_initialized = true;
    return true;
}

size_t nvme_get_controller_count(void) {
    return controller_count;
}

struct nvme_controller *nvme_get_controller(size_t index) {
    if (index >= controller_count) return NULL;
    return &controllers[index];
}

#ifdef DAWN_KERNEL_TEST
static uint8_t nvme_test_buf[5120]; /* 10 x 512B sectors (spans > 1 PRP1 page) */

static bool nvme_starts_with(const uint8_t *buf, size_t buf_len, const char *prefix) {
    for (size_t i = 0; prefix[i] != '\0'; i++) {
        if (i >= buf_len || buf[i] != (uint8_t)prefix[i]) return false;
    }
    return true;
}

/* Self-test */
bool nvme_self_test(void) {
    /* 1. Verify command entry sizes and layout */
    if (sizeof(struct nvme_sqe) != 64U) return false;
    if (sizeof(struct nvme_cqe) != 16U) return false;

    struct nvme_sqe sqe = {0};
    sqe.opcode = NVME_IO_CMD_READ;
    sqe.nsid = 1U;
    sqe.cdw10 = 0x1000U;
    sqe.cdw11 = 0U;
    sqe.cdw12 = 7U;
    if (sqe.opcode != 0x02U || sqe.nsid != 1U || sqe.cdw10 != 0x1000U || sqe.cdw12 != 7U) {
        return false;
    }

    /* 2. Verify Doorbell calculation */
    const uint32_t dstride = 4U;
    const uint32_t qid = 1U;
    if ((0x1000U + (2U * qid * dstride)) != 0x1008U) return false;
    if ((0x1000U + ((2U * qid + 1U) * dstride)) != 0x100CU) return false;

    /* 3. Verify synthetic NVMe namespace registration */
    struct nvme_namespace synth_ns = {0};
    synth_ns.nsid = 1U;
    synth_ns.block_size = 4096U;
    synth_ns.size_blocks = 524288ULL;
    synth_ns.active = true;

    str_copy(synth_ns.block_dev.name, "test_nvme0n1", BLOCK_DEV_NAME_MAX);
    synth_ns.block_dev.type = BLOCK_DEV_TYPE_NVME;
    synth_ns.block_dev.block_size = synth_ns.block_size;
    synth_ns.block_dev.total_blocks = synth_ns.size_blocks;
    synth_ns.block_dev.capacity_bytes = synth_ns.size_blocks * (uint64_t)synth_ns.block_size;
    synth_ns.block_dev.read_only = true;
    synth_ns.block_dev.driver_data = &synth_ns;
    synth_ns.block_dev.ops.read_blocks = nvme_block_read;
    synth_ns.block_dev.ops.write_blocks = nvme_block_write;
    synth_ns.block_dev.ops.flush = nvme_block_flush;

    int id = block_dev_register(&synth_ns.block_dev);
    if (id < 0) return false;
    struct block_device *bdev = block_dev_lookup("test_nvme0n1");
    if (bdev == NULL || bdev->id != (uint32_t)id || bdev->capacity_bytes != 2147483648ULL) {
        block_dev_unregister((uint32_t)id);
        return false;
    }
    block_dev_unregister((uint32_t)id);

    /* 4. Mandatory live QEMU NVMe Admin/I/O Queue DMA read verification */
    struct block_device *nvme = block_dev_lookup("nvme0n1");
    if (nvme == NULL || !nvme->read_only || nvme->block_size != 512U || nvme->total_blocks != 2048ULL) {
        return false;
    }

    /* Single-block read: Sector 0 & Sector 1 */
    mem_zero(nvme_test_buf, sizeof(nvme_test_buf));
    if (nvme->ops.read_blocks(nvme, 0ULL, 1U, nvme_test_buf) != 0) return false;
    if (!nvme_starts_with(nvme_test_buf, 512U, "DAWN-OS NVME DMA VERIFIED\n")) return false;

    mem_zero(nvme_test_buf, sizeof(nvme_test_buf));
    if (nvme->ops.read_blocks(nvme, 1ULL, 1U, nvme_test_buf) != 0) return false;
    if (!nvme_starts_with(nvme_test_buf, 512U, "NVME-SECTOR1-FEDCBA9876543210\n")) return false;

    /* Multi-chunk read: 10 blocks (> 8-block 4 KiB PRP1 limit -> 2 NVMe I/O commands) */
    mem_zero(nvme_test_buf, sizeof(nvme_test_buf));
    if (nvme->ops.read_blocks(nvme, 0ULL, 10U, nvme_test_buf) != 0) return false;
    if (!nvme_starts_with(nvme_test_buf, 512U, "DAWN-OS NVME DMA VERIFIED\n")) return false;
    if (!nvme_starts_with(nvme_test_buf + 512U, 512U, "NVME-SECTOR1-FEDCBA9876543210\n")) return false;

    /* Negative tests: bounds, overflow, invalid args, read-only write rejection */
    if (nvme->ops.read_blocks(nvme, 2048ULL, 1U, nvme_test_buf) == 0) return false;
    if (nvme->ops.read_blocks(nvme, 2047ULL, 2U, nvme_test_buf) == 0) return false;
    if (nvme->ops.read_blocks(nvme, UINT64_MAX, 2U, nvme_test_buf) == 0) return false;
    if (nvme->ops.read_blocks(nvme, 0ULL, 0U, nvme_test_buf) == 0) return false;
    if (nvme->ops.read_blocks(nvme, 0ULL, 1U, NULL) == 0) return false;
    if (nvme->ops.write_blocks(nvme, 0ULL, 1U, nvme_test_buf) == 0) return false;

    return true;
}
#endif
