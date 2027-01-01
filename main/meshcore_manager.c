/*
 * meshcore_manager.c
 *
 * HP-core MeshCore manager implementation.
 *
 * Responsibilities:
 *   - Initialise LP SPI bus + device (pins from pins_config.h)
 *   - Initialise LP GPIO for SX1262 and SLEEP button (pins from pins_config.h)
 *   - Load & start LP-core firmware (lp_core_meshcore)
 *   - Periodically drain LP ring buffer → SD card storage
 *   - Forward TX packets from HP → LP via shared memory
 *   - Coordinate sleep/wake transitions
 */

#include <string.h>
#include <time.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "mc_diag.h"
#include "mc_ingest.h"
#include "driver/rtc_io.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "ulp_lp_core.h"
#include "lp_core_spi.h"
#include "lp_core_i2c.h"
#include "lp_core_uart.h"

#include "meshcore_manager.h"
#include "meshcore_shared.h"
#include "meshcore_storage.h"
#include "meshcore/mc_lp_gateway.h"
#include "meshcore/mc_sd_power.h"
#include "meshcore/mc_sleep_coordinator.h"
#include "meshcore/mc_core_service.h"
#include "../pins_config.h"

static const char *TAG = "mc_mgr";

/* ---------- generated ULP binary symbols ---------- */
extern const uint8_t ulp_meshcore_bin_start[] asm("_binary_ulp_meshcore_bin_start");
extern const uint8_t ulp_meshcore_bin_end[]   asm("_binary_ulp_meshcore_bin_end");

/* shared-memory symbol exported by the LP-core ELF */
extern uint32_t ulp_meshcore_shared;

/* Cached pointer to shared memory in LP RAM */
static meshcore_shared_t *s_shared;

/* Drain task handle */
static TaskHandle_t s_drain_task;

/* Единые mutex HP (этап 1 шаг 8 и 3): command LP, сериализация drain-сессий и TX. */
static SemaphoreHandle_t s_drain_mutex = NULL;
static StaticSemaphore_t s_drain_mutex_buf;
static SemaphoreHandle_t s_init_mutex = NULL;
static StaticSemaphore_t s_init_mutex_buf;
static portMUX_TYPE s_early_init_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_early_mutex_inited = false;

static volatile bool g_mc_drain_session_active = false;

static void meshcore_log_mc_diag(void);
static __attribute__((unused)) uint32_t count_ram_ring_packets(const meshcore_shared_t *s);
static uint16_t ram_ring_used_bytes(const meshcore_shared_t *s);

#if CONFIG_MESHOK_MC_TEST_FAULTS
static bool s_test_pause_drain = false;
#endif

void meshcore_manager_early_mutex_init(void)
{
    if (__atomic_load_n(&s_early_mutex_inited, __ATOMIC_RELAXED)) return;
    taskENTER_CRITICAL(&s_early_init_mux);
    if (!s_early_mutex_inited) {
        mc_lp_gateway_early_init();
        __atomic_store_n(&s_early_mutex_inited, true, __ATOMIC_RELEASE);
    }
    taskEXIT_CRITICAL(&s_early_init_mux);
}

/* ------------------------------------------------------------------ */
/*  Initialisation                                                     */
/* ------------------------------------------------------------------ */

#include "soc/lp_gpio_sig_map.h"
#include "driver/lp_io.h"

static void init_lp_spi(void)
{
    /* LP SPI bus for LoRa: SCK=4, MOSI=2, MISO=3 */
    lp_spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_LP_MOSI,
        .miso_io_num = PIN_LP_MISO,
        .sclk_io_num = PIN_LP_SCK,
    };
    ESP_ERROR_CHECK(lp_core_lp_spi_bus_initialize(0, &bus_cfg));

    /* Due to ESP-IDF LP SPI driver limitation, adding multiple devices maps 
     * the same hardware CS signal to all CS pins, causing hardware conflicts.
     * We use a dummy pin (14) for the hardware CS and control the real CS pins manually. */
    lp_spi_device_config_t dev_cfg = {
        .cs_io_num       = 14, /* Dummy pin */
        .spi_mode        = 0,
        .clock_speed_hz  = 4000000,
        .duty_cycle      = 128,            /* 50 % duty cycle     */
        .cs_ena_pretrans  = 1,
        .cs_ena_posttrans = 1,
        .flags           = 0,             /* full-duplex (doutdin=1) */
    };
    ESP_ERROR_CHECK(lp_core_lp_spi_bus_add_device(0, &dev_cfg));

    /* Manually initialize real CS pins as simple outputs, HIGH by default */
    rtc_gpio_init((gpio_num_t)PIN_LORA_CS);
    rtc_gpio_set_direction((gpio_num_t)PIN_LORA_CS, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level((gpio_num_t)PIN_LORA_CS, 1);
    /* Force disconnect from LP matrix to ensure it's a simple GPIO */
    lp_gpio_connect_out_signal((gpio_num_t)PIN_LORA_CS, SIG_LP_GPIO_OUT_IDX, false, false);

    rtc_gpio_init((gpio_num_t)PIN_FRAM_CS);
    rtc_gpio_set_direction((gpio_num_t)PIN_FRAM_CS, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level((gpio_num_t)PIN_FRAM_CS, 1);
    /* Force disconnect from LP matrix */
    lp_gpio_connect_out_signal((gpio_num_t)PIN_FRAM_CS, SIG_LP_GPIO_OUT_IDX, false, false);

    ESP_LOGI(TAG, "LP SPI bus initialised (SCK=%d MOSI=%d MISO=%d LoRa_CS=%d FRAM_CS=%d)",
             PIN_LP_SCK, PIN_LP_MOSI, PIN_LP_MISO, PIN_LORA_CS, PIN_FRAM_CS);
}


static void init_lp_uart(void)
{
#if defined(CONFIG_MESHOK_LP_UART_DBG_CMD) && CONFIG_MESHOK_LP_UART_DBG_CMD
    /* Стендовый профиль (FTDI debug UART): LP UART0 работает на 115200 8N1. */
    lp_core_uart_cfg_t uart_cfg = {
        .uart_pin_cfg = {
            .tx_io_num = (gpio_num_t)PIN_GPS_TX,
            .rx_io_num = (gpio_num_t)PIN_GPS_RX,
            .rts_io_num = -1,
            .cts_io_num = -1,
        },
        .uart_proto_cfg = {
            .baud_rate = 115200,
            .data_bits = UART_DATA_8_BITS,
            .parity = UART_PARITY_DISABLE,
            .stop_bits = UART_STOP_BITS_1,
            .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        },
        .lp_uart_source_clk = LP_UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(lp_core_uart_init(&uart_cfg));
    rtc_gpio_pullup_dis((gpio_num_t)PIN_GPS_RX);
    rtc_gpio_pulldown_dis((gpio_num_t)PIN_GPS_RX);
    rtc_gpio_pullup_en((gpio_num_t)PIN_GPS_RX);
    ESP_LOGI(TAG, "LP UART initialised (TX=%d RX=%d, RX pullup on)", PIN_GPS_TX, PIN_GPS_RX);
#else
    /* Полевой/автономный профиль без FTDI UART: lp_core_uart_init не вызывается — bus/sclk такты блока
     * LP UART не включаются. Пины LP_IO переводим на вход с подтяжкой к 3V3 (сохраняется в deep sleep):
     * нет активного выхода TX, питающего обесточенный внешний адаптер, и нет плавающего RX от наводок. */
    const gpio_num_t uart_pins[2] = { (gpio_num_t)PIN_GPS_RX, (gpio_num_t)PIN_GPS_TX };
    for (int i = 0; i < 2; i++) {
        rtc_gpio_init(uart_pins[i]);
        rtc_gpio_set_direction(uart_pins[i], RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pullup_dis(uart_pins[i]);
        rtc_gpio_pulldown_dis(uart_pins[i]);
        rtc_gpio_pullup_en(uart_pins[i]);
    }
    ESP_LOGI(TAG, "LP UART debug disabled: LP UART clocks left off, GPIO%d/%d inputs with pullup",
             (int)PIN_GPS_TX, (int)PIN_GPS_RX);
#endif
}

static void init_lp_gpio(void)
{
    /* Optional LoRa reset: keep deasserted if connected. */
#if PIN_LORA_RST >= 0
    rtc_gpio_init((gpio_num_t)PIN_LORA_RST);
    rtc_gpio_set_direction((gpio_num_t)PIN_LORA_RST, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level((gpio_num_t)PIN_LORA_RST, 1);
#endif

    /* BUSY – input */
    rtc_gpio_init((gpio_num_t)PIN_LORA_BUSY);
    rtc_gpio_set_direction((gpio_num_t)PIN_LORA_BUSY, RTC_GPIO_MODE_INPUT_ONLY);

    /* DIO1 – input, interrupt source (LP wakeup) */
    rtc_gpio_init((gpio_num_t)PIN_LORA_DIO1);
    rtc_gpio_set_direction((gpio_num_t)PIN_LORA_DIO1, RTC_GPIO_MODE_INPUT_ONLY);

    ESP_LOGI(TAG, "LP GPIO initialised (RST=%d BUSY=%d DIO1=%d)",
             PIN_LORA_RST, PIN_LORA_BUSY, PIN_LORA_DIO1);
}

static void init_lp_i2c(void)
{
    lp_core_i2c_cfg_t i2c_cfg = LP_CORE_I2C_DEFAULT_CONFIG();
    i2c_cfg.i2c_pin_cfg.sda_io_num = (gpio_num_t)PIN_LP_SDA;
    i2c_cfg.i2c_pin_cfg.scl_io_num = (gpio_num_t)PIN_LP_SCL;
    i2c_cfg.i2c_pin_cfg.sda_pullup_en = true;
    i2c_cfg.i2c_pin_cfg.scl_pullup_en = true;
    i2c_cfg.i2c_timing_cfg.clk_speed_hz = 100000;

    ESP_ERROR_CHECK(lp_core_i2c_master_init(LP_I2C_NUM_0, &i2c_cfg));
    ESP_LOGI(TAG, "LP I2C initialised (SDA=%d SCL=%d)", PIN_LP_SDA, PIN_LP_SCL);
}

static void set_default_config(meshcore_shared_t *s)
{
    memset(s, 0, sizeof(*s));

    /* Default LoRa parameters – MeshCore EU region */
    s->lora_config.frequency_hz      = 868731000;  /* 868.731 MHz */
    s->lora_config.spreading_factor  = 7;
    s->lora_config.bandwidth         = 6;     /* 62.5 kHz (index 6 in 10-entry BW table) */
    s->lora_config.coding_rate       = 3;     /* CR 4/7  */
    s->lora_config.preamble_length   = 16;
    s->lora_config.sync_word         = 0x12;
    s->lora_config.tx_power          = 22;

    /* Buffer pointers reset */
    s->buf_head = 0;
    s->buf_tail = 0;

    /* Mark as active (we're starting UI) */
    s->hp_core_active = 1;

    /* Initialize TX result to Success (i.e. not Pending) to prevent 
     * the watchdog from triggering immediately on boot during LoRa silence. */
    s->tx_result = TX_RESULT_SUCCESS;
}

/* ---- NVS persistence for LoRa config ---- */

#define NVS_NS_RADIO  "mc_radio"
#define NVS_KEY_LORA  "lora_cfg2"  /* bumped to flush old US-region defaults */

static void save_lora_config_nvs(const mc_lora_config_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_RADIO, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY_LORA, cfg, sizeof(mc_lora_config_t));
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "LoRa config saved to NVS (freq=%lu sf=%u bw=%u cr=%u txpwr=%d)",
             (unsigned long)cfg->frequency_hz,
             cfg->spreading_factor,
             cfg->bandwidth,
             cfg->coding_rate,
             cfg->tx_power);
}

void meshcore_manager_persist_lora_config(const mc_lora_config_t *cfg)
{
    if (cfg) save_lora_config_nvs(cfg);
}

/* Returns true if a previously saved config was loaded */
static bool load_lora_config_nvs(mc_lora_config_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_RADIO, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = sizeof(mc_lora_config_t);
    bool ok = (nvs_get_blob(h, NVS_KEY_LORA, cfg, &len) == ESP_OK &&
               len == sizeof(mc_lora_config_t));
    nvs_close(h);
    if (ok) {
        ESP_LOGI(TAG, "LoRa config loaded from NVS (freq=%lu sf=%u bw=%u cr=%u txpwr=%d)",
                 (unsigned long)cfg->frequency_hz,
                 cfg->spreading_factor,
                 cfg->bandwidth,
                 cfg->coding_rate,
                 cfg->tx_power);
    }
    return ok;
}


static bool lp_nonce_nvs_read(uint32_t *out)
{
    nvs_handle_t h;
    if (nvs_open("meshcore", NVS_READONLY, &h) != ESP_OK) return false;
    uint32_t v = 0;
    esp_err_t e = nvs_get_u32(h, "mc_lp_nonce", &v);
    nvs_close(h);
    if (e != ESP_OK) return false;
    *out = v;
    return true;
}

static bool lp_nonce_nvs_write(uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open("meshcore", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e1 = nvs_set_u32(h, "mc_lp_nonce", v);
    esp_err_t e2 = (e1 == ESP_OK) ? nvs_commit(h) : e1;
    nvs_close(h);
    return (e2 == ESP_OK);
}

static uint32_t lp_nonce_gen_nonzero(void)
{
    uint32_t n = 0;
    while (n == 0) n = esp_random();
    return n;
}

static bool s_lp_config_reapply_flag = false;

bool meshcore_lp_config_reapply_consume(void)
{
    return __atomic_exchange_n(&s_lp_config_reapply_flag, false, __ATOMIC_ACQ_REL);
}

static esp_err_t load_and_start_lp_core(void)
{
    ulp_lp_core_cfg_t cfg = {
        /* WFI-loop architecture: LP-core stays active after HP_CPU wakeup.
         * LP_TIMER and LP_IO wakeup sources are NOT needed — LP-core uses
         * internal LP_TIMER interrupt for periodic polling, and LP_IO interrupt
         * registration inside LP-core for DIO1/button events.
         * Only HP_CPU needed to kick LP-core to life once. */
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU,
        .lp_timer_sleep_duration_us = 0,  /* not used: LP-core never sleeps */
    };

    /* Step 1: Load binary — this zeros LP RAM BSS (including shared memory!) */
    esp_err_t err = ulp_lp_core_load_binary(ulp_meshcore_bin_start,
                        (ulp_meshcore_bin_end - ulp_meshcore_bin_start));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to load LP-core binary: %s", esp_err_to_name(err));
        return err;
    }

    /* Step 2: Write config to shared memory AFTER binary load (BSS was zeroed above) */
    set_default_config(s_shared);
    /* lp_session_nonce (этап 4): LP binary только что загружен и его RAM/BSS обнулена.
     * Один nvs_commit на холодную загрузку LP. В record_uid этот nonce НЕ входит. */
    {
        uint32_t nonce = lp_nonce_gen_nonzero();
        s_shared->ipc_version = (uint16_t)MC_IPC_VERSION;
        s_shared->lp_session_nonce = nonce;
        if (!lp_nonce_nvs_write(nonce)) {
            ESP_LOGW(TAG, "Failed to persist lp_session_nonce=%lu to NVS", (unsigned long)nonce);
        }
        __atomic_store_n(&s_lp_config_reapply_flag, false, __ATOMIC_RELEASE);
        ESP_LOGI(TAG, "LP session nonce set (cold LP load): 0x%08lx", (unsigned long)nonce);
    }
    /* Override defaults with any previously saved radio config */
    load_lora_config_nvs(&s_shared->lora_config);
    /* Set initial auto-add mode from storage */
    s_shared->config_auto_add_mode = meshcore_storage_get_auto_add_mode();

    /* Step 3: Start LP core */
    err = ulp_lp_core_run(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start LP-core: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "LP-core started (firmware %u bytes, freq=%lu Hz sf=%u bw=%u)",
             (unsigned)(ulp_meshcore_bin_end - ulp_meshcore_bin_start),
             (unsigned long)s_shared->lora_config.frequency_hz,
             s_shared->lora_config.spreading_factor,
             s_shared->lora_config.bandwidth);

    /* Step 4: Wait for LP-core to finish SX1262 init (up to 8 s).
     * Without SX1262 hardware, each sx_wait_busy() times out at 200 ms.
     * sx_init has ~17 calls + sx_set_rx_continuous = ~18 × 200 ms = 3.6 s. */
    for (int i = 0; i < 800; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (s_shared->lp_initialized)
            break;
    }

    if (!s_shared->lp_initialized) {
        ESP_LOGW(TAG, "LP-core SX1262 init timed out (sx_err=0x%02X) — continuing without radio",
                 s_shared->sx1262_error);
    } else {
        ESP_LOGI(TAG, "SX1262 initialised by LP-core (sx_err=0x%02X), RX active",
                 s_shared->sx1262_error);
    }

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    if (s_shared->lp_fram_ok) {
        ESP_LOGI(TAG, "MB85RS2MT FRAM detected: ID=%02X %02X %02X %02X",
                 s_shared->lp_fram_id[0], s_shared->lp_fram_id[1],
                 s_shared->lp_fram_id[2], s_shared->lp_fram_id[3]);
    } else {
        ESP_LOGW(TAG, "MB85RS2MT FRAM test FAILED or NOT FOUND (ID=%02X %02X %02X %02X)",
                 s_shared->lp_fram_id[0], s_shared->lp_fram_id[1],
                 s_shared->lp_fram_id[2], s_shared->lp_fram_id[3]);
    }
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

    if (meshcore_axp202_is_ready()) {
        uint8_t dcdc3 = 0, ldo23 = 0, vbus = 0, chg = 0;
        meshcore_axp202_read_register(0x27, &dcdc3);
        meshcore_axp202_read_register(0x28, &ldo23);
        meshcore_axp202_read_register(0x30, &vbus);
        meshcore_axp202_read_register(0x33, &chg);
        
        ESP_LOGI(TAG, "AXP202 Defaults: DCDC3=0x%02X, LDO2/3=0x%02X, VBUS=0x%02X, CHG=0x%02X",
                 dcdc3, ldo23, vbus, chg);
        uint8_t ldo_en_12 = 0;
        if (meshcore_axp202_read_register(0x12, &ldo_en_12) == 0) {
            ESP_LOGI(TAG, "AXP202 reg 0x12 (LDO_ENABLE) = 0x%02X (read-only check, unchanged by stage 0)", ldo_en_12);
        }
    }

    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

int meshcore_manager_init(void)
{
    /* Resolve shared memory address from LP-core ELF symbol */
    s_shared = (meshcore_shared_t *)&ulp_meshcore_shared;
    ESP_LOGI(TAG, "Shared memory @ %p (size %u)", s_shared, (unsigned)sizeof(meshcore_shared_t));

    /* If waking from deep sleep, LP-core is already running with valid state.
     * Only reset config on cold boot. */
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        init_lp_spi();
        init_lp_uart();
        init_lp_gpio();
        init_lp_i2c();
        /* Cold boot: load_and_start_lp_core() sets defaults + loads NVS config internally */
        ESP_ERROR_CHECK(load_and_start_lp_core());
    } else {
        /* Woke from sleep — LP-core is already running. Проверяем, не была ли LP RAM сброшена. */
        uint32_t nvs_nonce = 0;
        bool have_nvs_nonce = lp_nonce_nvs_read(&nvs_nonce);
        uint32_t cur_nonce = s_shared->lp_session_nonce;
        bool ptr_bad = (s_shared->buf_head >= MC_MSG_BUFFER_SIZE || s_shared->buf_tail >= MC_MSG_BUFFER_SIZE);
        bool lora_bad = (s_shared->lora_config.frequency_hz == 0u);
        if (cur_nonce == 0 || (have_nvs_nonce && cur_nonce != nvs_nonce) || !have_nvs_nonce ||
            s_shared->ipc_version != (uint16_t)MC_IPC_VERSION ||
            ptr_bad || lora_bad || !s_shared->lp_initialized || !s_shared->lp_acl_initialized) {
            uint32_t new_nonce = lp_nonce_gen_nonzero();
            ESP_LOGW(TAG, "LP session nonce mismatch (shared=0x%08lx nvs=0x%08lx have=%d) — LP RAM lost; re-applying LP config",
                     (unsigned long)cur_nonce, (unsigned long)nvs_nonce, (int)have_nvs_nonce);
            s_shared->ipc_version = (uint16_t)MC_IPC_VERSION;
            s_shared->lp_session_nonce = new_nonce;
            (void)lp_nonce_nvs_write(new_nonce);
            load_lora_config_nvs(&s_shared->lora_config);
            if (ptr_bad) {
                s_shared->buf_head = 0;
                s_shared->buf_tail = 0;
            }
            __atomic_store_n(&s_lp_config_reapply_flag, true, __ATOMIC_RELEASE);
        } else {
            ESP_LOGI(TAG, "LP session nonce OK (0x%08lx) — LP RAM retained across sleep", (unsigned long)cur_nonce);
        }
        /* hp_core_active=1 устанавливается только после снятия boot-снимка причин через gateway в app_main. */
        const char *reason_str = "UNKNOWN";
        switch (s_shared->wakeup_reason) {
            case WAKEUP_REASON_BUFFER_FULL:  reason_str = "BUFFER_FULL"; MC_DIAG_INC(wakes_buffer_full); break;
            case WAKEUP_REASON_SLEEP_BUTTON: reason_str = "SLEEP_BUTTON"; MC_DIAG_INC(wakes_sleep_button); break;
            case WAKEUP_REASON_NEW_CONTACT:  reason_str = "NEW_CONTACT"; MC_DIAG_INC(wakes_new_contact); break;
            default:                         MC_DIAG_INC(wakes_other); break;
        }
        ESP_LOGI(TAG, "Resumed from deep sleep (cause=%d), LP-core already running "
                 "(reason=%u:%s rx=%u filtered=%u ram_b=%u fram_msgs=%u)",
                 (int)cause,
                 s_shared->wakeup_reason, reason_str,
                 s_shared->rx_packet_count,
                 s_shared->filtered_count,
                 (unsigned)ram_ring_used_bytes(s_shared),
                 s_shared->fram_msg_count);

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        uint32_t pending = (uint32_t)s_shared->fram_msg_count + count_ram_ring_packets(s_shared);
        if (pending > s_shared->max_drain_count) {
            s_shared->max_drain_count = pending;
        }
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    }

    return ESP_OK;
}

static uint32_t count_ram_ring_packets(const meshcore_shared_t *s)
{
    uint16_t pos = s->buf_tail, end = s->buf_head;
    uint32_t n = 0;
    while (pos != end && n < 512u) {
        uint8_t len = s->buffer[pos];
        if (len == 0u) return 0u;
        pos = (uint16_t)((pos + MC_BUF_ENTRY_HDR_SIZE + len) % MC_MSG_BUFFER_SIZE);
        n++;
    }
    return (pos == end) ? n : 0u;
}

static uint16_t ram_ring_used_bytes(const meshcore_shared_t *s)
{
    return (uint16_t)(MC_MSG_BUFFER_SIZE - 1u - mc_buf_free(s));
}

meshcore_shared_t *meshcore_get_shared(void)
{
    return s_shared;
}

/* ------------------------------------------------------------------ */
/*  Транзакционный drain LP (этап 1 шаг 0, P3): RX_PEEK -> store batch -> RX_COMMIT */
/* ------------------------------------------------------------------ */

bool meshcore_is_drain_session_active(void)
{
    return g_mc_drain_session_active;
}

uint32_t meshcore_lp_cmd_lock(uint32_t timeout_ms)
{
    return mc_lp_gw_lock(timeout_ms);
}

void meshcore_lp_cmd_unlock(void)
{
    mc_lp_gw_unlock();
}

void meshcore_lp_signal_dump_done(void)
{
    if (mc_lp_gw_drain_done_sync(CONFIG_MESHOK_LP_CMD_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "DUMP_DONE via gateway failed/timeout");
    }
}

/* P4: возвращает true, если достигнут лимит последовательных ошибок и сессию нужно завершить,
 * оставив незакоммиченный хвост во FRAM/RAM. */
/* Полный дренаж FRAM + RAM по P3: без max_rounds и без общего лимита времени сессии.
 * Выход только по пустым FRAM+RAM и тихому окну либо по bounded P4 ошибкам/повреждению FRAM. */
int meshcore_drain_buffer(void)
{
    meshcore_manager_early_mutex_init();
    if (!meshcore_storage_is_inited() || !mc_core_service_is_running()) return 0;
    g_mc_drain_session_active = true;
    int n = mc_core_service_drain_full_sync(0);
    g_mc_drain_session_active = false;
    if (n < 0) {
        ESP_LOGW(TAG, "P3 drain barrier returned %d (P4 store errors)", n);
        return 0;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/*  TX path: единый синхронный для worker путь с реальным tx_result и mutex command */
/* ------------------------------------------------------------------ */

#if CONFIG_MESHOK_MC_TEST_FAULTS
void meshcore_test_set_tx_fail(bool fail)
{
    mc_lp_gw_test_set_tx_fail(fail);
}

#endif

bool meshcore_send_packet(const uint8_t *data, uint8_t len)
{
    meshcore_manager_early_mutex_init();
    if (!data || len == 0) return false;


    esp_err_t rc = mc_lp_gw_tx_sync(data, len, 10000);
    bool ok = (rc == ESP_OK);
    if (!ok) {
        ESP_LOGW(TAG, "TX failed via gateway (rc=%d result=%u)", (int)rc, (unsigned)mc_lp_gw_shared()->tx_result);
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/*  Sleep / Wake coordination                                          */
/* ------------------------------------------------------------------ */

void meshcore_prepare_sleep(void)
{
    /* Legacy-обёртка для старых вызывающих: весь порядок ухода в сон выполняет единый координатор. */
    mc_sleep_report_t rep;
    (void)mc_sleep_coordinate_deep_sleep(0, 0, &rep);
}

esp_err_t meshcore_manager_acl_write(uint16_t slot, const uint8_t *pub_key, const uint8_t *enc_secret)
{
    if (!pub_key || !enc_secret || slot >= MC_ACL_MAX_CONTACTS) return ESP_ERR_INVALID_ARG;
    return mc_lp_gw_acl_write_sync(slot, pub_key, enc_secret, CONFIG_MESHOK_LP_CMD_TIMEOUT_MS);
}

esp_err_t meshcore_manager_acl_delete(uint16_t slot)
{
    if (slot >= MC_ACL_MAX_CONTACTS) return ESP_ERR_INVALID_ARG;
    return mc_lp_gw_acl_delete_sync(slot, CONFIG_MESHOK_LP_CMD_TIMEOUT_MS);
}

void meshcore_notify_active(void)
{
    if (!s_shared) return;
    mc_lp_gw_hp_phase_set_active();
    mc_lp_gw_hp_clear_flags_while_active();
    mc_core_service_post_mode_event(MC_CORE_MEV_USER_ACTIVITY);
}

bool meshcore_sleep_button_pressed(void)
{
    return mc_lp_gw_hp_consume_button_pending();
}

/* ------------------------------------------------------------------ */
/*  Configuration                                                      */
/* ------------------------------------------------------------------ */

void meshcore_set_lora_config(const mc_lora_config_t *cfg)
{
    if (!cfg) return;
    save_lora_config_nvs(cfg);
    if (mc_lp_gw_reconfig_sync(cfg, CONFIG_MESHOK_LP_CMD_TIMEOUT_MS) != ESP_OK) {
        MC_DIAG_INC(lp_cmd_timeouts);
    }
}

bool meshcore_get_lora_config_snapshot(mc_lora_config_t *out)
{
    if (!out) return false;
    meshcore_manager_early_mutex_init();
    if (mc_lp_gw_lock(500)) {
        memcpy(out, (const void *)&mc_lp_gw_shared()->lora_config, sizeof(*out));
        mc_lp_gw_unlock();
        return true;
    }
    return false;
}

esp_err_t meshcore_lora_reconfig_checked(const mc_lora_config_t *cfg, uint32_t timeout_ms)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    meshcore_manager_early_mutex_init();
    esp_err_t ret = mc_lp_gw_reconfig_checked_sync(cfg, timeout_ms);
    if (ret == ESP_OK) save_lora_config_nvs(cfg);
    return ret;
}

esp_err_t meshcore_axp202_refresh_all(void)
{
    return mc_lp_gw_axp202_request(AXP202_CMD_REFRESH_ALL, 0, 0, 5000, NULL, NULL);
}

esp_err_t meshcore_axp202_read_register(uint8_t reg, uint8_t *value)
{
    if (!value) return ESP_ERR_INVALID_ARG;
    return mc_lp_gw_axp202_request(AXP202_CMD_READ_REG, reg, 0, 1000, value, NULL);
}

esp_err_t meshcore_axp202_write_register(uint8_t reg, uint8_t value)
{
    return mc_lp_gw_axp202_request(AXP202_CMD_WRITE_REG, reg, value, 1000, NULL, NULL);
}

esp_err_t meshcore_axp202_get_battery_voltage(uint16_t *voltage)
{
    if (!voltage) return ESP_ERR_INVALID_ARG;
    return mc_lp_gw_axp202_request(AXP202_CMD_GET_BAT_VOLTAGE, 0, 0, 1000, NULL, voltage);
}

esp_err_t meshcore_rtc_read_time(time_t *epoch)
{
    if (!epoch) return ESP_ERR_INVALID_ARG;
    mc_lp_gw_rtc_tm_t rt;
    esp_err_t err = mc_lp_gw_rtc_request(RTC_CMD_READ_TIME, 0, 3000, &rt);
    if (err != ESP_OK) return err;

    struct tm local_tm = {0};
    local_tm.tm_year = (int)rt.year - 1900;
    local_tm.tm_mon = (int)rt.month - 1;
    local_tm.tm_mday = (int)rt.day;
    local_tm.tm_hour = (int)rt.hour;
    local_tm.tm_min = (int)rt.minute;
    local_tm.tm_sec = (int)rt.second;
    local_tm.tm_isdst = -1;

    extern time_t timegm(struct tm * const);
    time_t value = timegm(&local_tm);
    if (value == (time_t)-1) return ESP_FAIL;
    *epoch = value;
    return ESP_OK;
}

esp_err_t meshcore_rtc_write_time(time_t epoch)
{
    return mc_lp_gw_rtc_request(RTC_CMD_WRITE_TIME, epoch, 3000, NULL);
}

bool meshcore_rtc_is_ready(void)
{
    return mc_lp_gw_rtc_is_ready();
}

esp_err_t meshcore_platform_axp202_snapshot(meshcore_axp202_snapshot_t *out)
{
    if (!out || !s_shared) return ESP_ERR_INVALID_ARG;
    out->battery_mv = s_shared->axp202_battery_mv;
    out->charge_ma = s_shared->axp202_charge_ma;
    out->discharge_ma = s_shared->axp202_discharge_ma;
    out->ready = s_shared->axp202_ready;
    out->charging = s_shared->axp202_charging;
    out->power_source = s_shared->axp202_power_source;
    out->seq = s_shared->axp202_seq;
    out->result = s_shared->axp202_result;
    out->error = s_shared->axp202_error;
    return ESP_OK;
}

uint8_t meshcore_platform_rtc_last_error(void)
{
    return s_shared ? s_shared->rtc_error : 0;
}

bool meshcore_axp202_is_ready(void)
{
    return mc_lp_gw_axp202_is_ready();
}

uint32_t meshcore_get_timestamp(void)
{
    return mc_lp_gw_get_timestamp();
}

void meshcore_set_tz_offset(int32_t offset_sec)
{
    mc_lp_gw_set_tz_offset(offset_sec);
    ESP_LOGI(TAG, "Timezone offset set to %ld sec (%+ld h)", (long)offset_sec, (long)(offset_sec / 3600));
}

void meshcore_set_self_identity(const uint8_t pub_key[MC_PUB_KEY_SIZE])
{
    if (!pub_key) return;
    mc_lp_gw_set_self_identity(pub_key);
    ESP_LOGI(TAG, "Self identity published to LP-core (prefix %02X%02X%02X%02X)",
             pub_key[0], pub_key[1], pub_key[2], pub_key[3]);
}

void meshcore_set_default_hash_size(uint8_t size)
{
    mc_lp_gw_set_default_hash_size(size);
    ESP_LOGI(TAG, "Default hash size set to %u", size);
}

void meshcore_set_promisc(bool enable)
{
    mc_lp_gw_set_promisc(enable);
    ESP_LOGI(TAG, "Promiscuous RX mode: %s", enable ? "ON" : "OFF");
}

bool meshcore_get_promisc(void)
{
    return mc_lp_gw_get_promisc();
}

bool meshcore_add_channel_hash(uint8_t hash)
{
    bool ok = mc_lp_gw_add_channel_hash(hash);
    if (ok) ESP_LOGI(TAG, "Channel hash 0x%02X added", hash);
    return ok;
}

bool meshcore_set_channel_hashes(const uint8_t *hashes, uint8_t count)
{
    bool ok = mc_lp_gw_set_channel_hashes(hashes, count);
    if (ok) ESP_LOGI(TAG, "LP channel filter replaced: %u hash(es)", count > MC_MAX_CHANNELS ? MC_MAX_CHANNELS : count);
    return ok;
}

void meshcore_set_scope_key(const uint8_t key[16])
{
    mc_lp_gw_set_scope_key(key);
}

/* ------------------------------------------------------------------ */
/*  Drain task                                                         */
/* ------------------------------------------------------------------ */

static void meshcore_log_mc_diag(void)
{
    if (!s_shared) return;
    char dbuf[1200];
    uint32_t head = s_shared->buf_head, tail = s_shared->buf_tail;
    uint32_t used = (head >= tail) ? (head - tail) : (MC_MSG_BUFFER_SIZE - tail + head);
    uint32_t uptime_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t rx_drop_diag = 0, ack_sent_diag = 0, ack_fail_diag = 0;
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    rx_drop_diag = s_shared->rx_dropped;
    ack_sent_diag = s_shared->lp_ack_sent;
    ack_fail_diag = s_shared->lp_ack_fail;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    if (mc_diag_format_json(dbuf, sizeof(dbuf), &g_mc_diag, uptime_ms, 1, (int)esp_reset_reason(),
                            s_shared->rx_packet_count, s_shared->filtered_count, rx_drop_diag,
                            used, ack_sent_diag, ack_fail_diag,
                            s_shared->fram_msg_count, s_shared->fram_pending_drain,
                            heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                            heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                            heap_caps_get_free_size(MALLOC_CAP_SPIRAM)) > 0) {
        ESP_LOGI("mc_diag", "MC-DIAG %s", dbuf);
        uint32_t store_hwm = 0, acl_hwm = 0;
        meshcore_storage_get_task_stack_hwm_words(&store_hwm, &acl_hwm);
        /* uxTaskGetStackHighWaterMark возвращает слова StackType_t (4 Б на RISC-V) — печатаем байты */
        ESP_LOGI("mc_diag", "MC-HWM store_B=%u acl_B=%u sram_free_B=%u",
                 (unsigned)store_hwm * sizeof(StackType_t),
                 (unsigned)acl_hwm * sizeof(StackType_t),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
}

void meshcore_manager_mc_diag_now(void)
{
    meshcore_log_mc_diag();
}

/* Этап 6 шаг 5: восстановление LP без перезагрузки HP.
 * Проверено по исходникам IDF 6.0.1 (lp_core_startup.c) и на железе: lp_core_startup НЕ очищает .bss
 * (обнуление RAM выполняется только в ulp_lp_core_load_binary). Поэтому ulp_lp_core_run сбрасывает CPU LP
 * (PC=reset_vector, новый sp) и запускает main() заново, но СОХРАНЯЕТ meshcore_shared в LP RAM:
 * lora_config, channel_hashes, scope_key, self_pub_key, buf_head/buf_tail (RAM ring), pending_ecdh,
 * lp_session_nonce, hp_core_active и счётчики s6_diag остаются на месте.
 * main() LP заново инициализирует SX1262 уже с сохранённым lora_config, перечитывает внешнюю FRAM
 * (lp_acl_init(false) + fram_init_msg_buffer) и сбрасывает s_pending_peek/event-очереди. */
static SemaphoreHandle_t s_lp_rec_sem = NULL;
static StaticSemaphore_t s_lp_rec_sem_buf;
static TaskHandle_t s_lp_rec_task_handle = NULL;
static volatile bool s_lp_recovering = false;

static void lp_recovery_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_lp_rec_sem) xSemaphoreTake(s_lp_rec_sem, portMAX_DELAY);

        meshcore_shared_t *sh = s_shared ? s_shared : (meshcore_shared_t *)&ulp_meshcore_shared;
        uint32_t expected_loops = sh->lp_loop_count;

        /* Ждём готовности LP после перезапуска main() и подтверждаем ответом на безопасную команду RX_ABORT
         * (очищает остаточный dump_state/s_pending_peek на случай, если LP упал посреди окна). */
        bool lp_responded = false;
        for (int attempt = 0; attempt < 6; attempt++) {
            vTaskDelay(pdMS_TO_TICKS(attempt == 0 ? 400 : 1000));
            if (sh->lp_initialized && sh->command == LP_CMD_NONE) {
                if (mc_lp_gw_simple_cmd_sync(LP_CMD_RX_ABORT, 0, 2000, NULL) == ESP_OK) {
                    lp_responded = true;
                    break;
                }
            }
        }

        /* Проверяем соответствие ключевых параметров ожидаемому состоянию и восстанавливаем при расхождении. */
        mc_lora_config_t nvs_cfg;
        bool have_nvs_cfg = load_lora_config_nvs(&nvs_cfg);
        mc_lora_config_t cur_cfg;
        bool cfg_diff = false;
        if (have_nvs_cfg && meshcore_get_lora_config_snapshot(&cur_cfg)) {
            cfg_diff = (memcmp(&cur_cfg, &nvs_cfg, sizeof(cur_cfg)) != 0);
            if (cfg_diff) {
                esp_err_t rrc = mc_lp_gw_reconfig_checked_sync(&nvs_cfg, 5000);
                ESP_LOGW(TAG, "LP recovery: lora_config mismatch -> reconfig via gateway rc=%s", esp_err_to_name(rrc));
            }
        }

        if (lp_responded && meshcore_storage_is_inited()) {
            /* Фильтры/scope/identity дешёвые (запись в shared структуру через gateway); массовый ACL sync в LP FRAM
             * не нужен — ACL во внешней FRAM сохраняется и перечитан LP при инициализации. */
            meshcore_storage_sync_channel_hashes();
            const mc_identity_t *id = meshcore_storage_get_identity();
            if (id) mc_lp_gw_set_self_identity(id->pub_key);
            mc_lp_gw_set_default_hash_size(meshcore_storage_get_hash_size());
            mc_lp_gw_set_auto_add_mode(meshcore_storage_get_auto_add_mode());
        }

        /* Радио должно вернуться в непрерывный приём: проверяем lp_loop_count движется и lp_tx_step сброшен. */
        bool loops_moved = (sh->lp_loop_count != expected_loops);
        if (!loops_moved) {
            for (int i = 0; i < 10 && !loops_moved; i++) {
                vTaskDelay(pdMS_TO_TICKS(200));
                loops_moved = (sh->lp_loop_count != expected_loops);
            }
        }

        ESP_LOGW(TAG, "LP recovery complete: responded=%d loops_moved=%d cmd=%u lp_initialized=%u freq=%lu (hp NOT rebooted)",
                 (int)lp_responded, (int)loops_moved, (unsigned)sh->command, (unsigned)sh->lp_initialized,
                 (unsigned long)sh->lora_config.frequency_hz);
        __atomic_store_n(&s_lp_recovering, false, __ATOMIC_RELEASE);
    }
}

void meshcore_manager_lp_watchdog_restart(void)
{
    meshcore_manager_early_mutex_init();
    if (__atomic_exchange_n(&s_lp_recovering, true, __ATOMIC_ACQ_REL)) {
        ESP_LOGW(TAG, "LP recovery already in progress — skipping duplicate trigger");
        return;
    }

    meshcore_shared_t *sh = s_shared ? s_shared : (meshcore_shared_t *)&ulp_meshcore_shared;
    uint8_t cmd = sh->command;
    uint8_t step = sh->lp_tx_step;
    uint32_t crash = sh->lp_crash_cause;

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    /* Диагностический snapshot в s6_diag (читается по FTDI без HP serial). */
    uint8_t state = sh->lp_main_state;
    sh->s6_diag[S6D_WD_SNAP_CMD] = (uint32_t)cmd;
    sh->s6_diag[S6D_WD_SNAP_STATE_STEP] = ((uint32_t)state << 24) | (uint32_t)step;
    sh->s6_diag[S6D_WD_SNAP_CRASH] = crash;
    sh->s6_diag[S6D_LP_RECOVERIES] = sh->s6_diag[S6D_LP_RECOVERIES] + 1u;
    ESP_LOGW(TAG, "LP watchdog controlled recovery: cmd=%u state=%u tx_step=%u tx_res=%u crash=0x%lX pc=0x%lX",
             (unsigned)cmd, (unsigned)state, (unsigned)step, (unsigned)sh->tx_result,
             (unsigned long)crash, (unsigned long)sh->lp_crash_pc);
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
#if !(defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG)
    ESP_LOGW(TAG, "LP watchdog controlled recovery: cmd=%u tx_step=%u tx_res=%u crash=0x%lX pc=0x%lX",
             (unsigned)cmd, (unsigned)step, (unsigned)sh->tx_result,
             (unsigned long)crash, (unsigned long)sh->lp_crash_pc);
#endif
    MC_DIAG_INC(lp_unexpected_recoveries);

    /* s_lp_recovering уже выставлен атомарно выше */

    /* Безопасное состояние mailbox до перезапуска LP CPU */
    mc_lp_gw_watchdog_reset_cmd();
    ulp_lp_core_cfg_t lp_cfg = {
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU,
        .lp_timer_sleep_duration_us = 0,
    };
    esp_err_t err = ulp_lp_core_run(&lp_cfg);
    s_shared->ipc_version = (uint16_t)MC_IPC_VERSION;
    ESP_LOGW(TAG, "LP-core ulp_lp_core_run result: %d", (int)err);

    if (!s_lp_rec_sem) {
        s_lp_rec_sem = xSemaphoreCreateBinaryStatic(&s_lp_rec_sem_buf);
    }
    if (!s_lp_rec_task_handle) {
        if (xTaskCreate(lp_recovery_worker_task, "lp_rec", 6144, NULL, 4, &s_lp_rec_task_handle) != pdPASS) {
            __atomic_store_n(&s_lp_recovering, false, __ATOMIC_RELEASE);
            s_lp_rec_task_handle = NULL;
            return;
        }
    }
    if (s_lp_rec_sem) xSemaphoreGive(s_lp_rec_sem);
}

void meshcore_start_drain_task(void)
{
    meshcore_manager_early_mutex_init();
#if defined(CONFIG_MESHOK_MC_STAGE4_AUTOTEST)
    ESP_LOGW("mc_mgr", "STAGE4_AUTOTEST build: core service not started");
    return;
#else
    ESP_ERROR_CHECK(mc_core_service_start(false));
#if defined(CONFIG_MESHOK_MC_STAGE5_AUTOTEST) && CONFIG_MESHOK_MC_STAGE5_AUTOTEST
    extern void mc_s5_core_test_start(void);
    mc_s5_core_test_start();
#elif defined(CONFIG_MESHOK_MC_STAGE6_AUTOTEST) && CONFIG_MESHOK_MC_STAGE6_AUTOTEST
    ESP_LOGI(TAG, "MC_STAGE6_AUTOTEST build: background selftests disabled");
#else
    meshcore_start_selftest_task();
#endif
#endif
}

/* ------------------------------------------------------------------ */
/*  PC Serial command interface  (USB CDC / JTAG serial)               */
/*                                                                     */
/*  Commands (text, newline-terminated):                                */
/*    ADVERT           — send self-advertisement                       */
/*    MSG <text>       — send channel message on first channel         */
/*    STATUS           — print radio status                            */
/*    PROMISC ON|OFF   — toggle promiscuous mode                       */
/* ------------------------------------------------------------------ */

/* NOTE: USB Serial JTAG command interface disabled — usb_serial_jtag_driver_install()
 * conflicts with I2C bus on ESP32-P4, causing taskLVGL to hang in i2c_ll_is_bus_busy()
 * which results in display flickering and touchscreen not responding.
 * TODO: Re-implement using UART console instead of USB JTAG. */

void meshcore_start_serial_cmd_task(void)
{
    ESP_LOGI(TAG, "Serial command task disabled (USB JTAG conflicts with I2C)");
}
