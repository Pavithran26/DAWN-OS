/* SPDX-License-Identifier: Unlicense */
#ifndef DAWN_SMP_H
#define DAWN_SMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMP_MAX_CPUS 32U
#define SMP_STACK_SIZE 16384U
#define SMP_TASK_QUEUE_SIZE 16U

typedef void (*smp_task_fn)(uint32_t cpu_index, void *arg);

struct smp_task_entry {
    smp_task_fn fn;
    void *arg;
};

struct cpu_core {
    uint32_t cpu_index;
    uint32_t lapic_id;
    bool is_bsp;
    volatile bool online;
    volatile bool ap_ready;
    volatile uint64_t heartbeat;
    volatile uint32_t queue_lock;
    volatile uint32_t queue_head;
    volatile uint32_t queue_tail;
    volatile uint32_t queue_count;
    volatile uint64_t tasks_executed;
    volatile uint64_t ipis_received;
    volatile uint64_t active_tasks;
    struct smp_task_entry tasks[SMP_TASK_QUEUE_SIZE];
    uint8_t stack[SMP_STACK_SIZE] __attribute__((aligned(16)));
};

bool smp_initialize(void);
uint32_t smp_cpu_count(void);
uint32_t smp_online_cpu_count(void);
uint32_t smp_bsp_lapic_id(void);
uint32_t smp_current_cpu_index(void);
bool smp_is_bsp(void);
struct cpu_core *smp_get_core(uint32_t index);

bool smp_send_ipi(uint32_t cpu_index);
void smp_handle_ipi_interrupt(void);
bool smp_dispatch_task(uint32_t cpu_index, smp_task_fn fn, void *arg);
bool smp_dispatch_any(smp_task_fn fn, void *arg);
bool smp_wait_idle(uint32_t max_spins);
uint64_t smp_total_tasks_executed(void);
uint64_t smp_total_ipis_received(void);

bool smp_self_test(void);

#endif /* DAWN_SMP_H */
