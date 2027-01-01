/* mc_client_os.h — минимальная ОС-абстракция для mc_client_core/mc_client (FreeRTOS / pthread host). */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MC_OS_WAIT_FOREVER UINT32_MAX

typedef struct mc_os_mutex mc_os_mutex_t;
typedef struct mc_os_queue mc_os_queue_t;

mc_os_mutex_t *mc_os_mutex_create(void);
void           mc_os_mutex_destroy(mc_os_mutex_t *m);
bool           mc_os_mutex_lock(mc_os_mutex_t *m, uint32_t timeout_ms);
void           mc_os_mutex_unlock(mc_os_mutex_t *m);

mc_os_queue_t *mc_os_queue_create(uint16_t length, uint16_t item_size);
void           mc_os_queue_destroy(mc_os_queue_t *q);
bool           mc_os_queue_send(mc_os_queue_t *q, const void *item, uint32_t timeout_ms);
bool           mc_os_queue_recv(mc_os_queue_t *q, void *item, uint32_t timeout_ms);
uint16_t       mc_os_queue_count(mc_os_queue_t *q);

uint32_t mc_os_now_ms(void);
void     mc_os_sleep_ms(uint32_t ms);
void    *mc_os_alloc(size_t size);  /* ESP: PSRAM предпочтительно, fallback internal */
void     mc_os_free(void *p);

#ifdef __cplusplus
}
#endif
