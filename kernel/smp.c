/* SPDX-License-Identifier: Unlicense */
#include "smp.h"
#include "apic.h"
#include "gdt.h"
#include "interrupts.h"
#include "limine_requests.h"

static struct cpu_core smp_cores[SMP_MAX_CPUS];
static uint32_t smp_total_cpus = 1U;
static volatile uint32_t smp_online_count = 0U;
static uint32_t smp_bsp_id = 0U;
static uint32_t smp_bsp_index = 0U;
static volatile uint32_t smp_rr_cursor = 0U;
static bool smp_initialized = false;

static inline uint64_t smp_read_rflags(void) {
    uint64_t flags = 0ULL;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    return flags;
}

static inline void smp_cli(void) {
    __asm__ volatile ("cli" : : : "memory");
}

static inline void smp_sti(void) {
    __asm__ volatile ("sti" : : : "memory");
}

static inline void smp_restore_if(uint64_t flags) {
    if ((flags & (1ULL << 9)) != 0ULL) {
        smp_sti();
    }
}

static inline uint64_t smp_lock_irqsave(volatile uint32_t *lock) {
    const uint64_t flags = smp_read_rflags();
    smp_cli();
    while (__sync_lock_test_and_set(lock, 1U) != 0U) {
        while (*lock != 0U) {
            __asm__ volatile ("pause");
        }
    }
    return flags;
}

static inline void smp_unlock_irqrestore(volatile uint32_t *lock, uint64_t flags) {
    __sync_lock_release(lock);
    smp_restore_if(flags);
}

static bool smp_pop_task(struct cpu_core *core, struct smp_task_entry *out_task) {
    bool found = false;
    const uint64_t flags = smp_lock_irqsave(&core->queue_lock);
    if (core->queue_count > 0U) {
        *out_task = core->tasks[core->queue_head];
        core->tasks[core->queue_head].fn = NULL;
        core->tasks[core->queue_head].arg = NULL;
        core->queue_head = (core->queue_head + 1U) % SMP_TASK_QUEUE_SIZE;
        core->queue_count--;
        found = true;
    }
    smp_unlock_irqrestore(&core->queue_lock, flags);
    return found;
}

static void smp_drain_core_tasks(struct cpu_core *core) {
    struct smp_task_entry task = {0};
    while (smp_pop_task(core, &task)) {
        if (task.fn != NULL) {
            task.fn(core->cpu_index, task.arg);
            (void)__sync_fetch_and_add(&core->tasks_executed, 1ULL);
        }
        (void)__sync_sub_and_fetch(&core->active_tasks, 1ULL);
    }
}

static void smp_ap_entry(struct limine_smp_info *info) {
    if (info == NULL) {
        for (;;) __asm__ volatile ("cli; hlt");
    }

    struct cpu_core *core = (struct cpu_core *)(uintptr_t)info->extra_argument;
    if (core == NULL) {
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (apic_is_initialized()) {
        gdt_load_for_ap();
        interrupts_load_ap_idt();
        apic_ap_enable();
        core->lapic_id = apic_current_lapic_id();
        core->ap_ready = true;
    } else {
        core->ap_ready = false;
    }

    core->online = true;
    __sync_synchronize();
    (void)__sync_fetch_and_add(&smp_online_count, 1U);

    for (;;) {
        smp_drain_core_tasks(core);
        core->heartbeat++;

        if (core->ap_ready) {
            /* Race-free sleep: re-check queue with IF clear before sti; hlt. */
            smp_cli();
            if (core->queue_count == 0U) {
                __asm__ volatile ("sti; hlt" : : : "memory");
            } else {
                smp_sti();
            }
        } else {
            __asm__ volatile ("pause");
        }
    }
}

bool smp_initialize(void) {
    if (smp_initialized) return true;

    for (uint32_t i = 0U; i < SMP_MAX_CPUS; i++) {
        smp_cores[i].cpu_index = i;
        smp_cores[i].lapic_id = i;
        smp_cores[i].is_bsp = (i == 0U);
        smp_cores[i].online = false;
        smp_cores[i].ap_ready = false;
        smp_cores[i].heartbeat = 0ULL;
        smp_cores[i].queue_lock = 0U;
        smp_cores[i].queue_head = 0U;
        smp_cores[i].queue_tail = 0U;
        smp_cores[i].queue_count = 0U;
        smp_cores[i].tasks_executed = 0ULL;
        smp_cores[i].ipis_received = 0ULL;
        smp_cores[i].active_tasks = 0ULL;
        for (uint32_t q = 0U; q < SMP_TASK_QUEUE_SIZE; q++) {
            smp_cores[i].tasks[q].fn = NULL;
            smp_cores[i].tasks[q].arg = NULL;
        }
    }

    struct limine_smp_response *resp = limine_smp_request.response;
    if (resp == NULL || resp->cpu_count == 0ULL || resp->cpus == NULL) {
        /* Uniprocessor fallback */
        smp_total_cpus = 1U;
        smp_online_count = 1U;
        smp_bsp_id = apic_is_initialized() ? apic_current_lapic_id() : 0U;
        smp_bsp_index = 0U;
        smp_cores[0].lapic_id = smp_bsp_id;
        smp_cores[0].is_bsp = true;
        smp_cores[0].online = true;
        smp_cores[0].ap_ready = apic_is_initialized();
        smp_initialized = true;
        return true;
    }

    smp_total_cpus = (uint32_t)resp->cpu_count;
    if (smp_total_cpus > SMP_MAX_CPUS) smp_total_cpus = SMP_MAX_CPUS;
    smp_bsp_id = resp->bsp_lapic_id;
    smp_bsp_index = 0U;

    /* Prepare core descriptors before releasing any AP. */
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        struct limine_smp_info *info = resp->cpus[i];
        if (info == NULL) continue;
        smp_cores[i].cpu_index = i;
        smp_cores[i].lapic_id = info->lapic_id;
        if (info->lapic_id == smp_bsp_id) {
            smp_bsp_index = i;
            smp_cores[i].is_bsp = true;
            smp_cores[i].online = true;
            smp_cores[i].ap_ready = apic_is_initialized();
        } else {
            smp_cores[i].is_bsp = false;
            smp_cores[i].online = false;
            smp_cores[i].ap_ready = false;
        }
    }

    smp_online_count = 1U; /* BSP is already running */
    __sync_synchronize();

    /* Boot Application Processors */
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        struct limine_smp_info *info = resp->cpus[i];
        if (info == NULL || info->lapic_id == smp_bsp_id) continue;

        info->extra_argument = (uint64_t)(uintptr_t)&smp_cores[i];
        __sync_synchronize();
        info->goto_address = smp_ap_entry;
    }

    /* Wait up to 2000000 spin iterations for all APs to complete init and come online */
    for (volatile uint32_t spin = 0U; spin < 2000000U; spin++) {
        if (smp_online_count >= smp_total_cpus) break;
        __asm__ volatile ("pause");
    }

    smp_initialized = true;
    return true;
}

uint32_t smp_cpu_count(void) {
    return smp_total_cpus;
}

uint32_t smp_online_cpu_count(void) {
    return smp_online_count;
}

uint32_t smp_bsp_lapic_id(void) {
    return smp_bsp_id;
}

uint32_t smp_current_cpu_index(void) {
    if (!apic_is_initialized()) return smp_bsp_index;
    const uint32_t my_lapic_id = apic_current_lapic_id();
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        if (smp_cores[i].lapic_id == my_lapic_id) {
            return i;
        }
    }
    return smp_bsp_index;
}

bool smp_is_bsp(void) {
    if (!apic_is_initialized()) return true;
    return apic_current_lapic_id() == smp_bsp_id;
}

struct cpu_core *smp_get_core(uint32_t index) {
    if (index >= SMP_MAX_CPUS) return NULL;
    return &smp_cores[index];
}

bool smp_send_ipi(uint32_t cpu_index) {
    if (!smp_initialized || !apic_is_initialized() || cpu_index >= smp_total_cpus) {
        return false;
    }
    struct cpu_core *core = &smp_cores[cpu_index];
    if (!core->online || !core->ap_ready) {
        return false;
    }
    return apic_send_ipi(core->lapic_id, APIC_IPI_WAKE_VECTOR);
}

void smp_handle_ipi_interrupt(void) {
    const uint32_t my_lapic_id = apic_current_lapic_id();
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        if (smp_cores[i].lapic_id == my_lapic_id) {
            (void)__sync_fetch_and_add(&smp_cores[i].ipis_received, 1ULL);
            return;
        }
    }
}

bool smp_dispatch_task(uint32_t cpu_index, smp_task_fn fn, void *arg) {
    if (!smp_initialized || fn == NULL || cpu_index >= smp_total_cpus) {
        return false;
    }
    struct cpu_core *core = &smp_cores[cpu_index];
    if (!core->online) return false;

    /* Execute locally if targeting the calling CPU. */
    if (cpu_index == smp_current_cpu_index()) {
        fn(cpu_index, arg);
        (void)__sync_fetch_and_add(&core->tasks_executed, 1ULL);
        return true;
    }

    bool enqueued = false;
    const uint64_t flags = smp_lock_irqsave(&core->queue_lock);
    if (core->queue_count < SMP_TASK_QUEUE_SIZE) {
        core->tasks[core->queue_tail].fn = fn;
        core->tasks[core->queue_tail].arg = arg;
        core->queue_tail = (core->queue_tail + 1U) % SMP_TASK_QUEUE_SIZE;
        (void)__sync_fetch_and_add(&core->active_tasks, 1ULL);
        core->queue_count++;
        enqueued = true;
    }
    smp_unlock_irqrestore(&core->queue_lock, flags);

    if (!enqueued) return false;

    /* Wake sleeping AP via real Local APIC IPI (outside queue lock). */
    if (core->ap_ready && apic_is_initialized()) {
        (void)apic_send_ipi(core->lapic_id, APIC_IPI_WAKE_VECTOR);
    }
    return true;
}

bool smp_dispatch_any(smp_task_fn fn, void *arg) {
    if (!smp_initialized || fn == NULL || smp_total_cpus == 0U) {
        return false;
    }

    const uint32_t start = __sync_fetch_and_add(&smp_rr_cursor, 1U) % smp_total_cpus;
    /* Prefer online APs first when multiple cores are available. */
    for (uint32_t offset = 0U; offset < smp_total_cpus; offset++) {
        const uint32_t idx = (start + offset) % smp_total_cpus;
        if (!smp_cores[idx].is_bsp && smp_cores[idx].online) {
            if (smp_dispatch_task(idx, fn, arg)) return true;
        }
    }
    return smp_dispatch_task(smp_bsp_index, fn, arg);
}

bool smp_wait_idle(uint32_t max_spins) {
    if (!smp_initialized) return false;
    for (uint32_t spin = 0U; spin < max_spins; spin++) {
        bool all_idle = true;
        for (uint32_t i = 0U; i < smp_total_cpus; i++) {
            if (!smp_cores[i].online) continue;
            if (smp_cores[i].is_bsp && smp_cores[i].queue_count > 0U) {
                smp_drain_core_tasks(&smp_cores[i]);
            }
            if (smp_cores[i].queue_count != 0U || smp_cores[i].active_tasks != 0ULL) {
                all_idle = false;
                break;
            }
        }
        if (all_idle) return true;
        __asm__ volatile ("pause");
    }
    return false;
}

uint64_t smp_total_tasks_executed(void) {
    uint64_t total = 0ULL;
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        total += smp_cores[i].tasks_executed;
    }
    return total;
}

uint64_t smp_total_ipis_received(void) {
    uint64_t total = 0ULL;
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        total += smp_cores[i].ipis_received;
    }
    return total;
}

#ifdef DAWN_KERNEL_TEST
struct smp_test_state {
    volatile uint32_t completed;
    volatile uint64_t sum;
    volatile uint32_t last_worker_lapic;
    volatile bool ran_on_bsp_unexpectedly;
};

struct smp_test_item {
    struct smp_test_state *state;
    uint64_t value;
    uint32_t expected_lapic;
    bool require_ap;
};

static struct smp_test_state test_state;
static struct smp_test_item test_items[10];

static void smp_test_worker(uint32_t cpu_index, void *arg) {
    (void)cpu_index;
    struct smp_test_item *item = (struct smp_test_item *)arg;
    if (item == NULL || item->state == NULL) return;

    const uint32_t current_lapic = apic_current_lapic_id();
    if (item->require_ap && (smp_is_bsp() || current_lapic != item->expected_lapic)) {
        item->state->ran_on_bsp_unexpectedly = true;
    }
    item->state->last_worker_lapic = current_lapic;
    (void)__sync_fetch_and_add(&item->state->sum, item->value);
    (void)__sync_fetch_and_add(&item->state->completed, 1U);
}

bool smp_self_test(void) {
    if (!smp_initialize()) return false;

    if (smp_total_cpus == 0U) return false;
    if (smp_online_count == 0U) return false;
    if (smp_online_count > smp_total_cpus) return false;

    /* Verify BSP core entry and current CPU identification */
    bool found_bsp = false;
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        if (smp_cores[i].is_bsp) {
            found_bsp = true;
            if (!smp_cores[i].online) return false;
        }
    }
    if (!found_bsp || !smp_is_bsp()) return false;
    if (smp_current_cpu_index() != smp_bsp_index) return false;

    /* Verify API bounds and invalid input rejection */
    struct cpu_core *c0 = smp_get_core(0U);
    if (c0 == NULL) return false;
    if (smp_get_core(SMP_MAX_CPUS + 1U) != NULL) return false;
    if (smp_dispatch_task(SMP_MAX_CPUS, smp_test_worker, NULL)) return false;
    if (smp_dispatch_task(smp_bsp_index, NULL, NULL)) return false;
    if (smp_send_ipi(SMP_MAX_CPUS)) return false;

    /* Locate first online Application Processor */
    uint32_t ap_index = SMP_MAX_CPUS;
    for (uint32_t i = 0U; i < smp_total_cpus; i++) {
        if (!smp_cores[i].is_bsp && smp_cores[i].online) {
            ap_index = i;
            break;
        }
    }

    if (ap_index < SMP_MAX_CPUS) {
        struct cpu_core *ap = &smp_cores[ap_index];
        if (!ap->ap_ready || ap->lapic_id == smp_bsp_id) return false;

        /* 1. Verify real hardware Inter-Processor Interrupt (IPI) BSP -> AP */
        const uint64_t ipis_before = ap->ipis_received;
        if (!smp_send_ipi(ap_index)) return false;
        bool ipi_delivered = false;
        for (uint32_t spin = 0U; spin < 5000000U; spin++) {
            if (ap->ipis_received > ipis_before) {
                ipi_delivered = true;
                break;
            }
            __asm__ volatile ("pause");
        }
        if (!ipi_delivered) return false;

        /* 2. Dispatch 8 real compute tasks to AP and verify AP-side execution */
        const uint64_t ap_tasks_before = ap->tasks_executed;
        test_state.completed = 0U;
        test_state.sum = 0ULL;
        test_state.last_worker_lapic = 0xFFFFFFFFU;
        test_state.ran_on_bsp_unexpectedly = false;
        __sync_synchronize();

        for (uint32_t k = 0U; k < 8U; k++) {
            test_items[k].state = &test_state;
            test_items[k].value = (uint64_t)(k + 1U);
            test_items[k].expected_lapic = ap->lapic_id;
            test_items[k].require_ap = true;
            if (!smp_dispatch_task(ap_index, smp_test_worker, &test_items[k])) {
                return false;
            }
        }

        if (!smp_wait_idle(5000000U)) return false;
        if (test_state.ran_on_bsp_unexpectedly) return false;
        if (test_state.completed != 8U || test_state.sum != 36ULL) return false;
        if (test_state.last_worker_lapic != ap->lapic_id) return false;
        if (ap->tasks_executed < ap_tasks_before + 8ULL) return false;

        /* 3. Verify round-robin dispatch via smp_dispatch_any() */
        for (uint32_t k = 8U; k < 10U; k++) {
            test_items[k].state = &test_state;
            test_items[k].value = (uint64_t)(k + 1U);
            test_items[k].expected_lapic = ap->lapic_id;
            test_items[k].require_ap = true;
            if (!smp_dispatch_any(smp_test_worker, &test_items[k])) {
                return false;
            }
        }
        if (!smp_wait_idle(5000000U)) return false;
        if (test_state.ran_on_bsp_unexpectedly) return false;
        if (test_state.completed != 10U || test_state.sum != 55ULL) return false;
    }

    return true;
}
#endif
