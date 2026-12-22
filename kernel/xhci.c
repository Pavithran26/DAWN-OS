/* SPDX-License-Identifier: Unlicense */
#include "xhci.h"
#include "device.h"
#include "limine_requests.h"
#include "page_table.h"
#include "physical_memory.h"

#define XHCI_MAX_CONTROLLERS 2U
#define XHCI_USBCMD_RS       (1U << 0)
#define XHCI_USBCMD_HCRST    (1U << 1)
#define XHCI_USBSTS_HCH      (1U << 0)
#define XHCI_USBSTS_CNR      (1U << 11)
#define XHCI_PORTSC_CCS      (1U << 0)
#define XHCI_PORTSC_PED      (1U << 1)
#define XHCI_PORTSC_PP       (1U << 9)
#define XHCI_TRB_TC          (1U << 1)
#define XHCI_CC_SUCCESS      1U
#define XHCI_POLL_LIMIT      2000000U

struct xhci_erst_entry {
    uint64_t ring_seg_base;
    uint32_t ring_seg_size;
    uint32_t reserved;
} __attribute__((packed));

static struct xhci_controller controllers[XHCI_MAX_CONTROLLERS];
static size_t controller_count = 0;
static bool xhci_initialized = false;

static void mem_zero(void *ptr, size_t len) {
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0U;
}

static inline void str_copy(char *dest, const char *src, size_t max_len) {
    size_t i = 0;
    while (src[i] != '\0' && i + 1U < max_len) {
        dest[i] = src[i];
        i++;
    }
    dest[i] = '\0';
}

static void xhci_free_ctrl_dma(struct xhci_controller *ctrl) {
    if (ctrl->dcbaa_phys != 0ULL) { (void)physical_allocator_free(ctrl->dcbaa_phys); ctrl->dcbaa_phys = 0ULL; }
    if (ctrl->cmd_ring_phys != 0ULL) { (void)physical_allocator_free(ctrl->cmd_ring_phys); ctrl->cmd_ring_phys = 0ULL; }
    if (ctrl->evt_ring_phys != 0ULL) { (void)physical_allocator_free(ctrl->evt_ring_phys); ctrl->evt_ring_phys = 0ULL; }
    if (ctrl->erst_phys != 0ULL) { (void)physical_allocator_free(ctrl->erst_phys); ctrl->erst_phys = 0ULL; }
    ctrl->dcbaa = NULL;
    ctrl->cmd_ring = NULL;
    ctrl->evt_ring = NULL;
    ctrl->rings_ready = false;
}

static bool xhci_reset_controller(struct xhci_op_regs *op) {
    /* 1. Halt controller (RS=0) and wait for HCH=1 */
    op->usbcmd &= ~XHCI_USBCMD_RS;
    __asm__ volatile ("mfence" : : : "memory");
    bool halted = false;
    for (uint32_t i = 0; i < XHCI_POLL_LIMIT; i++) {
        if ((op->usbsts & XHCI_USBSTS_HCH) != 0U) {
            halted = true;
            break;
        }
        __asm__ volatile ("pause");
    }
    if (!halted) return false;

    /* 2. Assert HCRST and wait for HCRST=0 and CNR=0 */
    op->usbcmd |= XHCI_USBCMD_HCRST;
    __asm__ volatile ("mfence" : : : "memory");
    for (uint32_t i = 0; i < XHCI_POLL_LIMIT; i++) {
        if ((op->usbcmd & XHCI_USBCMD_HCRST) == 0U &&
            (op->usbsts & XHCI_USBSTS_CNR) == 0U) {
            return true;
        }
        __asm__ volatile ("pause");
    }
    return false;
}

static void xhci_write_erdp(struct xhci_controller *ctrl) {
    volatile uint32_t *ir0 = (volatile uint32_t *)(uintptr_t)(ctrl->rt_regs + 0x20U);
    const uint64_t erdp = (ctrl->evt_ring_phys + (uint64_t)ctrl->evt_dequeue * sizeof(struct xhci_trb)) | (1ULL << 3);
    ir0[6] = (uint32_t)(erdp & 0xFFFFFFFFULL); /* ERDP low (offset 0x18) */
    ir0[7] = (uint32_t)(erdp >> 32);           /* ERDP high (offset 0x1C) */
}

uint32_t xhci_enumerate_ports(struct xhci_controller *ctrl) {
    if (ctrl == NULL || !ctrl->active || ctrl->cap == NULL || ctrl->op == NULL) return 0U;

    const uint32_t caplen = (uint32_t)ctrl->cap->caplength;
    uint32_t connected = 0U;

    for (uint32_t p = 0; p < ctrl->max_ports && p < XHCI_MAX_PORTS; p++) {
        const uint32_t reg_offset = caplen + 0x400U + (p * 0x10U);
        if (reg_offset + 4U > 4096U) break;

        volatile uint32_t *portsc_ptr = (volatile uint32_t *)(uintptr_t)(((uint8_t *)ctrl->cap) + reg_offset);
        const uint32_t portsc = *portsc_ptr;

        struct xhci_port *port = &ctrl->ports[p];
        port->port_number = p + 1U;
        port->connected = (portsc & XHCI_PORTSC_CCS) != 0U;
        port->enabled = (portsc & XHCI_PORTSC_PED) != 0U;
        port->power = (portsc & XHCI_PORTSC_PP) != 0U;
        port->speed = (uint8_t)((portsc >> 10) & 0x0FU);
        if (port->connected) connected++;
    }

    ctrl->connected_port_count = connected;
    return connected;
}

static bool xhci_pop_event(struct xhci_controller *ctrl, struct xhci_trb *out_event) {
    __asm__ volatile ("lfence" : : : "memory");
    const volatile struct xhci_trb *ev = (const volatile struct xhci_trb *)&ctrl->evt_ring[ctrl->evt_dequeue];
    const uint32_t control = ev->control;
    if ((control & 1U) != ctrl->evt_cycle) {
        return false;
    }

    out_event->parameter = ev->parameter;
    out_event->status = ev->status;
    out_event->control = control;

    ctrl->evt_dequeue++;
    if (ctrl->evt_dequeue >= XHCI_RING_TRBS) {
        ctrl->evt_dequeue = 0U;
        ctrl->evt_cycle ^= 1U;
    }
    ctrl->events_processed++;
    xhci_write_erdp(ctrl);
    return true;
}

bool xhci_send_command(struct xhci_controller *ctrl, const struct xhci_trb *cmd, struct xhci_trb *out_event) {
    if (ctrl == NULL || !ctrl->active || !ctrl->rings_ready || cmd == NULL || out_event == NULL) {
        return false;
    }

    /* Leave last TRB slot for the Link TRB */
    if (ctrl->cmd_enqueue >= XHCI_RING_TRBS - 1U) {
        struct xhci_trb *link = &ctrl->cmd_ring[XHCI_RING_TRBS - 1U];
        link->parameter = ctrl->cmd_ring_phys;
        link->status = 0U;
        link->control = (XHCI_TRB_LINK << 10) | XHCI_TRB_TC | ctrl->cmd_cycle;
        ctrl->cmd_enqueue = 0U;
        ctrl->cmd_cycle ^= 1U;
    }

    struct xhci_trb *slot = &ctrl->cmd_ring[ctrl->cmd_enqueue++];
    slot->parameter = cmd->parameter;
    slot->status = cmd->status;
    slot->control = (cmd->control & ~1U) | ctrl->cmd_cycle;

    __asm__ volatile ("mfence" : : : "memory");
    ctrl->doorbells[0] = 0U; /* Host Controller Command Doorbell */
    __asm__ volatile ("mfence" : : : "memory");

    for (uint32_t poll = 0; poll < XHCI_POLL_LIMIT; poll++) {
        struct xhci_trb ev = {0};
        if (xhci_pop_event(ctrl, &ev)) {
            const uint32_t ev_type = (ev.control >> 10) & 0x3FU;
            if (ev_type == XHCI_TRB_COMMAND_COMPLETION) {
                *out_event = ev;
                const uint32_t cc = (ev.status >> 24) & 0xFFU;
                return cc == XHCI_CC_SUCCESS;
            }
            /* Ignore asynchronous Port Status Change events while waiting */
        }
        __asm__ volatile ("pause");
    }
    return false;
}

bool xhci_initialize(void) {
    if (xhci_initialized) return true;
    for (size_t i = 0; i < XHCI_MAX_CONTROLLERS; i++) {
        controllers[i] = (struct xhci_controller){0};
    }
    controller_count = 0;

    if (limine_hhdm_request.response == NULL) {
        xhci_initialized = true;
        return true;
    }
    const uint64_t hhdm = limine_hhdm_request.response->offset;

    struct pci_device xhci_pci[XHCI_MAX_CONTROLLERS];
    size_t count = pci_find_by_class(PCI_CLASS_SERIAL_BUS, PCI_SUBCLASS_SERIAL_USB, PCI_PROGIF_USB_XHCI, xhci_pci, XHCI_MAX_CONTROLLERS);

    for (size_t i = 0; i < count && controller_count < XHCI_MAX_CONTROLLERS; i++) {
        const uint32_t bar0 = xhci_pci[i].bar[0];
        const uint32_t bar1 = xhci_pci[i].bar[1];
        if (bar0 == 0U || (bar0 & 1U) != 0U) continue;

        /* Enable Memory Space (bit 1) and Bus Master (bit 2) for DMA */
        uint16_t pci_cmd = pci_read_config_u16(xhci_pci[i].bus, xhci_pci[i].slot, xhci_pci[i].func, 0x04U);
        pci_cmd |= 0x0006U;
        pci_write_config_u16(xhci_pci[i].bus, xhci_pci[i].slot, xhci_pci[i].func, 0x04U, pci_cmd);

        uint64_t mmio_base = (uint64_t)(bar0 & ~0x0FU);
        if ((bar0 & 0x04U) != 0U) {
            mmio_base |= ((uint64_t)bar1) << 32;
        }

        uint64_t cap_virt = 0ULL;
        if (!vm_map_mmio_page(mmio_base, &cap_virt)) {
            continue;
        }

        struct xhci_controller *ctrl = &controllers[controller_count];
        *ctrl = (struct xhci_controller){0};
        ctrl->cap = (struct xhci_cap_regs *)(uintptr_t)cap_virt;
        const uint32_t caplen = (uint32_t)ctrl->cap->caplength;
        if (caplen == 0U || caplen >= 0x200U) continue;
        ctrl->op = (struct xhci_op_regs *)(uintptr_t)(cap_virt + caplen);
        ctrl->hci_version = ctrl->cap->hciversion;

        const uint32_t p1 = ctrl->cap->hcsparams1;
        ctrl->max_slots = p1 & 0xFFU;
        ctrl->max_intrs = (p1 >> 8) & 0x7FFU;
        ctrl->max_ports = (p1 >> 24) & 0xFFU;
        if (ctrl->max_ports > XHCI_MAX_PORTS) ctrl->max_ports = XHCI_MAX_PORTS;
        if (ctrl->max_slots > XHCI_MAX_SLOTS) ctrl->max_slots = XHCI_MAX_SLOTS;

        const uint32_t rtsoff = ctrl->cap->rtsoff & ~0x1FU;
        const uint32_t dboff = ctrl->cap->dboff & ~0x03U;
        const uint64_t rt_page_phys = mmio_base + (uint64_t)(rtsoff & ~0xFFFU);
        const uint64_t db_page_phys = mmio_base + (uint64_t)(dboff & ~0xFFFU);

        uint64_t rt_virt = 0ULL;
        uint64_t db_virt = 0ULL;
        if (rt_page_phys == mmio_base) {
            rt_virt = cap_virt;
        } else if (!vm_map_mmio_page(rt_page_phys, &rt_virt)) {
            continue;
        }
        if (db_page_phys == mmio_base) {
            db_virt = cap_virt;
        } else if (db_page_phys == rt_page_phys) {
            db_virt = rt_virt;
        } else if (!vm_map_mmio_page(db_page_phys, &db_virt)) {
            continue;
        }

        ctrl->rt_regs = (volatile uint8_t *)(uintptr_t)(rt_virt + (rtsoff & 0xFFFU));
        ctrl->doorbells = (volatile uint32_t *)(uintptr_t)(db_virt + (dboff & 0xFFFU));

        if (!xhci_reset_controller(ctrl->op)) {
            continue;
        }

        if (!physical_allocator_allocate(&ctrl->dcbaa_phys) ||
            !physical_allocator_allocate(&ctrl->cmd_ring_phys) ||
            !physical_allocator_allocate(&ctrl->evt_ring_phys) ||
            !physical_allocator_allocate(&ctrl->erst_phys)) {
            xhci_free_ctrl_dma(ctrl);
            continue;
        }

        ctrl->dcbaa = (uint64_t *)(uintptr_t)(hhdm + ctrl->dcbaa_phys);
        ctrl->cmd_ring = (struct xhci_trb *)(uintptr_t)(hhdm + ctrl->cmd_ring_phys);
        ctrl->evt_ring = (struct xhci_trb *)(uintptr_t)(hhdm + ctrl->evt_ring_phys);
        struct xhci_erst_entry *erst = (struct xhci_erst_entry *)(uintptr_t)(hhdm + ctrl->erst_phys);

        mem_zero(ctrl->dcbaa, 4096U);
        mem_zero(ctrl->cmd_ring, 4096U);
        mem_zero(ctrl->evt_ring, 4096U);
        mem_zero(erst, 4096U);

        ctrl->cmd_enqueue = 0U;
        ctrl->cmd_cycle = 1U;
        ctrl->evt_dequeue = 0U;
        ctrl->evt_cycle = 1U;

        /* Program Operational Registers */
        ctrl->op->config = ctrl->max_slots;
        ctrl->op->dcbaap = ctrl->dcbaa_phys;
        ctrl->op->crcr = ctrl->cmd_ring_phys | 1ULL; /* RCS = 1 */

        /* Program Primary Interrupter Event Ring Segment Table (polling mode) */
        erst[0].ring_seg_base = ctrl->evt_ring_phys;
        erst[0].ring_seg_size = XHCI_RING_TRBS;
        erst[0].reserved = 0U;

        volatile uint32_t *ir0 = (volatile uint32_t *)(uintptr_t)(ctrl->rt_regs + 0x20U);
        ir0[0] = 0U; /* IMAN: disable interrupts */
        ir0[1] = 0U; /* IMOD */
        ir0[2] = 1U; /* ERSTSZ = 1 */
        ir0[3] = 0U;
        xhci_write_erdp(ctrl);
        ir0[4] = (uint32_t)(ctrl->erst_phys & 0xFFFFFFFFULL); /* ERSTBA low */
        ir0[5] = (uint32_t)(ctrl->erst_phys >> 32);           /* ERSTBA high */
        __asm__ volatile ("mfence" : : : "memory");

        /* Start Host Controller (RS=1) */
        ctrl->op->usbcmd |= XHCI_USBCMD_RS;
        __asm__ volatile ("mfence" : : : "memory");
        bool running = false;
        for (uint32_t spin = 0; spin < XHCI_POLL_LIMIT; spin++) {
            if ((ctrl->op->usbsts & XHCI_USBSTS_HCH) == 0U) {
                running = true;
                break;
            }
            __asm__ volatile ("pause");
        }
        if (!running) {
            xhci_free_ctrl_dma(ctrl);
            continue;
        }

        ctrl->rings_ready = true;
        ctrl->active = true;
        (void)xhci_enumerate_ports(ctrl);

        /* Register in Device Manager */
        struct device xhci_dev = {0};
        str_copy(xhci_dev.name, "xhci0", DEVICE_NAME_MAX);
        xhci_dev.bus = BUS_TYPE_PCI;
        xhci_dev.class_type = DEV_CLASS_SERIAL;
        xhci_dev.resource.mmio_base = mmio_base;
        xhci_dev.resource.mmio_size = 0x10000ULL;
        xhci_dev.resource.irq_line = xhci_pci[i].irq_line;
        device_register(&xhci_dev);

        controller_count++;
    }

    xhci_initialized = true;
    return true;
}

size_t xhci_get_controller_count(void) {
    return controller_count;
}

struct xhci_controller *xhci_get_controller(size_t index) {
    if (index >= controller_count) return NULL;
    return &controllers[index];
}

int xhci_poll_events(void) {
    int total = 0;
    for (size_t i = 0; i < controller_count; i++) {
        struct xhci_controller *ctrl = &controllers[i];
        if (!ctrl->active || !ctrl->rings_ready) continue;
        struct xhci_trb ev = {0};
        while (total < 64 && xhci_pop_event(ctrl, &ev)) {
            total++;
        }
    }
    return total;
}

/* Self-test */
bool xhci_self_test(void) {
    /* 1. Verify TRB size and packing */
    if (sizeof(struct xhci_trb) != 16U) return false;

    struct xhci_trb cmd_trb = {0};
    cmd_trb.control = (XHCI_TRB_ENABLE_SLOT << 10) | 1U;
    if (((cmd_trb.control >> 10) & 0x3FU) != XHCI_TRB_ENABLE_SLOT) return false;
    if ((cmd_trb.control & 1U) == 0U) return false;

    struct xhci_trb event_trb = {0};
    event_trb.parameter = 0x1000ULL;
    event_trb.status = (0x01U << 24) | 64U;
    event_trb.control = (XHCI_TRB_TRANSFER_EVENT << 10) | 1U;
    if (((event_trb.control >> 10) & 0x3FU) != XHCI_TRB_TRANSFER_EVENT) return false;
    if ((uint8_t)(event_trb.status >> 24) != 0x01U) return false;

#ifdef DAWN_KERNEL_TEST
    /* 2. Mandatory live QEMU qemu-xhci reset, port enumeration and Enable/Disable Slot test */
    struct xhci_controller *ctrl = xhci_get_controller(0U);
    if (ctrl == NULL || !ctrl->active || !ctrl->rings_ready) return false;
    if (ctrl->max_ports < 4U || ctrl->max_slots == 0U) return false;

    /* Enumerate root-hub ports; usb-kbd must be detected on at least 1 port */
    const uint32_t connected = xhci_enumerate_ports(ctrl);
    if (connected < 1U) return false;

    /* Issue real ENABLE_SLOT command through Command Ring -> Event Ring */
    struct xhci_trb enable_cmd = {0};
    struct xhci_trb completion = {0};
    enable_cmd.control = (XHCI_TRB_ENABLE_SLOT << 10);
    if (!xhci_send_command(ctrl, &enable_cmd, &completion)) return false;

    const uint32_t slot_id = (completion.control >> 24) & 0xFFU;
    if (slot_id == 0U || slot_id > ctrl->max_slots) return false;

    /* Cleanly release the slot via real DISABLE_SLOT command */
    struct xhci_trb disable_cmd = {0};
    disable_cmd.control = (slot_id << 24) | (XHCI_TRB_DISABLE_SLOT << 10);
    if (!xhci_send_command(ctrl, &disable_cmd, &completion)) return false;

    /* Drain any remaining port status events safely */
    (void)xhci_poll_events();
#endif

    return true;
}
