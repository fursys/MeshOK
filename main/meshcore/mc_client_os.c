#include "mc_client_os.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

struct mc_os_mutex { SemaphoreHandle_t h; };
struct mc_os_queue { QueueHandle_t h; };

static TickType_t ticks_ceil(uint32_t ms)
{
    if (ms == MC_OS_WAIT_FOREVER) return portMAX_DELAY;
    if (ms == 0) return 0;
    uint64_t t = ((uint64_t)ms * (uint64_t)configTICK_RATE_HZ + 999ULL) / 1000ULL;
    if (t == 0) t = 1;
    return (TickType_t)t;
}

mc_os_mutex_t *mc_os_mutex_create(void)
{
    mc_os_mutex_t *m = (mc_os_mutex_t *)malloc(sizeof(*m));
    if (!m) return NULL;
    m->h = xSemaphoreCreateMutex();
    if (!m->h) { free(m); return NULL; }
    return m;
}

void mc_os_mutex_destroy(mc_os_mutex_t *m)
{
    if (!m) return;
    if (m->h) vSemaphoreDelete(m->h);
    free(m);
}

bool mc_os_mutex_lock(mc_os_mutex_t *m, uint32_t timeout_ms)
{
    if (!m || !m->h) return false;
    return xSemaphoreTake(m->h, ticks_ceil(timeout_ms)) == pdTRUE;
}

void mc_os_mutex_unlock(mc_os_mutex_t *m)
{
    if (m && m->h) xSemaphoreGive(m->h);
}

mc_os_queue_t *mc_os_queue_create(uint16_t length, uint16_t item_size)
{
    if (!length || !item_size) return NULL;
    mc_os_queue_t *q = (mc_os_queue_t *)malloc(sizeof(*q));
    if (!q) return NULL;
    q->h = xQueueCreate(length, item_size);
    if (!q->h) { free(q); return NULL; }
    return q;
}

void mc_os_queue_destroy(mc_os_queue_t *q)
{
    if (!q) return;
    if (q->h) vQueueDelete(q->h);
    free(q);
}

bool mc_os_queue_send(mc_os_queue_t *q, const void *item, uint32_t timeout_ms)
{
    if (!q || !q->h || !item) return false;
    return xQueueSend(q->h, item, ticks_ceil(timeout_ms)) == pdTRUE;
}

bool mc_os_queue_recv(mc_os_queue_t *q, void *item, uint32_t timeout_ms)
{
    if (!q || !q->h || !item) return false;
    return xQueueReceive(q->h, item, ticks_ceil(timeout_ms)) == pdTRUE;
}

uint16_t mc_os_queue_count(mc_os_queue_t *q)
{
    if (!q || !q->h) return 0;
    return (uint16_t)uxQueueMessagesWaiting(q->h);
}

uint32_t mc_os_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

void mc_os_sleep_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

void *mc_os_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(size);
    return p;
}

void mc_os_free(void *p)
{
    free(p);
}

#else /* host: pthreads + POSIX ring queue */

#include <pthread.h>
#include <time.h>
#include <errno.h>

struct mc_os_mutex { pthread_mutex_t p; };

struct mc_os_queue {
    pthread_mutex_t mu;
    pthread_cond_t  cond;
    uint8_t        *buf;
    uint32_t        cap;
    uint32_t        item_size;
    uint32_t        head;
    uint32_t        count;
};

static void abs_time_after_ms(struct timespec *ts, uint32_t ms, clockid_t clock_id)
{
    clock_gettime(clock_id, ts);
    ts->tv_sec += (time_t)(ms / 1000u);
    ts->tv_nsec += (long)((ms % 1000u) * 1000000L);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

mc_os_mutex_t *mc_os_mutex_create(void)
{
    mc_os_mutex_t *m = (mc_os_mutex_t *)malloc(sizeof(*m));
    if (!m) return NULL;
    if (pthread_mutex_init(&m->p, NULL) != 0) { free(m); return NULL; }
    return m;
}

void mc_os_mutex_destroy(mc_os_mutex_t *m)
{
    if (!m) return;
    pthread_mutex_destroy(&m->p);
    free(m);
}

bool mc_os_mutex_lock(mc_os_mutex_t *m, uint32_t timeout_ms)
{
    if (!m) return false;
    if (timeout_ms == MC_OS_WAIT_FOREVER) return pthread_mutex_lock(&m->p) == 0;
    if (timeout_ms == 0) return pthread_mutex_trylock(&m->p) == 0;
    struct timespec ts;
    abs_time_after_ms(&ts, timeout_ms, CLOCK_REALTIME);
    return pthread_mutex_timedlock(&m->p, &ts) == 0;
}

void mc_os_mutex_unlock(mc_os_mutex_t *m)
{
    if (m) pthread_mutex_unlock(&m->p);
}

mc_os_queue_t *mc_os_queue_create(uint16_t length, uint16_t item_size)
{
    if (!length || !item_size) return NULL;
    mc_os_queue_t *q = (mc_os_queue_t *)calloc(1, sizeof(*q));
    if (!q) return NULL;
    q->buf = (uint8_t *)malloc((size_t)length * (size_t)item_size);
    if (!q->buf) { free(q); return NULL; }
    q->cap = length;
    q->item_size = item_size;
    pthread_mutex_init(&q->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&q->cond, &ca);
    pthread_condattr_destroy(&ca);
    return q;
}

void mc_os_queue_destroy(mc_os_queue_t *q)
{
    if (!q) return;
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->mu);
    free(q->buf);
    free(q);
}

bool mc_os_queue_send(mc_os_queue_t *q, const void *item, uint32_t timeout_ms)
{
    if (!q || !item) return false;
    uint32_t start = mc_os_now_ms();
    pthread_mutex_lock(&q->mu);
    while (q->count >= q->cap) {
        if (timeout_ms == 0) {
            pthread_mutex_unlock(&q->mu);
            return false;
        }
        if (timeout_ms == MC_OS_WAIT_FOREVER) {
            pthread_cond_wait(&q->cond, &q->mu);
            continue;
        }
        uint32_t elapsed = mc_os_now_ms() - start;
        if (elapsed >= timeout_ms) {
            pthread_mutex_unlock(&q->mu);
            return false;
        }
        struct timespec ts;
        abs_time_after_ms(&ts, timeout_ms - elapsed, CLOCK_MONOTONIC);
        pthread_cond_timedwait(&q->cond, &q->mu, &ts);
    }
    uint32_t tail = (q->head + q->count) % q->cap;
    memcpy(q->buf + (size_t)tail * q->item_size, item, q->item_size);
    q->count++;
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->mu);
    return true;
}

bool mc_os_queue_recv(mc_os_queue_t *q, void *item, uint32_t timeout_ms)
{
    if (!q || !item) return false;
    uint32_t start = mc_os_now_ms();
    pthread_mutex_lock(&q->mu);
    while (q->count == 0) {
        if (timeout_ms == 0) {
            pthread_mutex_unlock(&q->mu);
            return false;
        }
        if (timeout_ms == MC_OS_WAIT_FOREVER) {
            pthread_cond_wait(&q->cond, &q->mu);
            continue;
        }
        uint32_t elapsed = mc_os_now_ms() - start;
        if (elapsed >= timeout_ms) {
            pthread_mutex_unlock(&q->mu);
            return false;
        }
        struct timespec ts;
        abs_time_after_ms(&ts, timeout_ms - elapsed, CLOCK_MONOTONIC);
        pthread_cond_timedwait(&q->cond, &q->mu, &ts);
    }
    memcpy(item, q->buf + (size_t)q->head * q->item_size, q->item_size);
    q->head = (q->head + 1) % q->cap;
    q->count--;
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->mu);
    return true;
}

uint16_t mc_os_queue_count(mc_os_queue_t *q)
{
    if (!q) return 0;
    pthread_mutex_lock(&q->mu);
    uint32_t c = q->count;
    pthread_mutex_unlock(&q->mu);
    return (uint16_t)c;
}

uint32_t mc_os_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

void mc_os_sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000L);
    nanosleep(&ts, NULL);
}

void *mc_os_alloc(size_t size) { return malloc(size); }
void  mc_os_free(void *p)      { free(p); }

#endif
