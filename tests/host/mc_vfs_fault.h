#pragma once

/*
 * Fault-обёртка над mc_vfs_ops_t для host-тестов (и опционально on-target тестов через
 * таблицу операций). Ошибки внедряются на N-й вызов выбранного типа операции.
 */

#include "mc_vfs_ops.h"
#include "mc_vfs_posix.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MC_FAULT_NONE = 0,
    MC_FAULT_OPEN = 1 << 0,
    MC_FAULT_WRITE = 1 << 1,
    MC_FAULT_FFLUSH = 1 << 2,
    MC_FAULT_CLOSE = 1 << 3,
    MC_FAULT_RENAME = 1 << 4,
    MC_FAULT_FSYNC = 1 << 5,
    MC_FAULT_READ = 1 << 6,
};

typedef struct mc_vfs_fault_state {
    const mc_vfs_ops_t *base;
    uint32_t fail_mask;       /* битовая маска типов операций, на которых срабатывают сбои */
    uint32_t fail_on_call;    /* номер N-й операции каждого типа (1-based) для сбоя; 0 = всегда */
    uint32_t delay_ms_on_op;  /* если >0 — задержка не нужна на хосте, оставляем 0 (учитывается on-target) */
    uint32_t calls[16];       /* счётчик вызовов по индексу типа (маска = 1<<index) */
    uint32_t injected;        /* сколько сбоев фактически внедрено */
} mc_vfs_fault_state_t;

void mc_vfs_fault_init(mc_vfs_fault_state_t *st, uint32_t fail_mask, uint32_t fail_on_call);
const mc_vfs_ops_t *mc_vfs_fault_ops(void);

#ifdef __cplusplus
}
#endif
