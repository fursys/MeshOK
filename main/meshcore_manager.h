/*
 * meshcore_manager.h
 *
 * HP-core MeshCore manager — initializes LP SPI, loads LP-core firmware,
 * drains the LP ring buffer, coordinates sleep/wake, and provides the
 * TX path for sending LoRa packets.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include "esp_err.h"
#include "meshcore_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialise the MeshCore sub-system.
 *
 *   1. Configures LP SPI bus pins from pins_config.h.
 *   2. Initialises LP GPIO pins from pins_config.h.
 *   3. Populates shared memory with default LoRa config.
 *   4. Loads & starts LP-core firmware.
 *
 * Call once from app_main() before starting the UI.
 * @return ESP_OK on success.
 */
int meshcore_manager_init(void);

/**
 * Return pointer to the shared-memory structure in LP RAM.
 * Safe to call from any HP-core context after meshcore_manager_init().
 */
meshcore_shared_t *meshcore_get_shared(void);

/**
 * Транзакционный дренаж FRAM и RAM LP по протоколу RX_PEEK → store batch → RX_COMMIT (этап 1).
 * Курсоры LP двигаются только по фактически записанному (или классифицированному SKIP) префиксу окна.
 * Сессия сериализована s_drain_mutex, не имеет max_rounds/общего лимита времени и завершается по пустым
 * FRAM+RAM с тихим окном либо по bounded P4 ошибкам записи (оставляя данные в LP).
 *
 * @return Число закоммиченных (обработанных) элементов за сессию.
 */
int meshcore_drain_buffer(void);

/**
 * Queue a raw LoRa packet for transmission by the LP-core.
 * Blocks until the LP-core reports success/failure or timeout.
 *
 * @param data  Raw MeshCore packet bytes.
 * @param len   Packet length (1..255).
 * @return true on success.
 */
bool meshcore_send_packet(const uint8_t *data, uint8_t len);

/* Инициализация статических mutex менеджера — вызывается первой строкой app_main. */
void meshcore_manager_early_mutex_init(void);
/* Mutex общей команды LP (s_lp_command_mutex): для протокольных обёрток и тестов. */
uint32_t meshcore_lp_cmd_lock(uint32_t timeout_ms);
void meshcore_lp_cmd_unlock(void);
/* Locked LP_CMD_DUMP_DONE для перехода HP в сон (в т.ч. ранний NEW_CONTACT путь). */
void meshcore_lp_signal_dump_done(void);
/* Идёт ли активная сессия дренажа (используется retention R17). */
bool meshcore_is_drain_session_active(void);
void meshcore_start_selftest_task(void);

#if CONFIG_MESHOK_MC_TEST_FAULTS
void meshcore_test_set_tx_fail(bool fail);
#endif

/* Проверяемая транзакция LoRa reconfig: сериализация с TX (s_tx_mutex), LP_CMD_RECONFIG под LP mutex,
 * проверка завершения и отсутствия новой ошибки SX1262; при успехе — NVS, при ошибке — откат старого config в LP. */
esp_err_t meshcore_lora_reconfig_checked(const mc_lora_config_t *cfg, uint32_t timeout_ms);
bool meshcore_get_lora_config_snapshot(mc_lora_config_t *out);

/**
 * Уход в deep sleep через единый координатор mc_sleep_coordinate_deep_sleep().
 */
void meshcore_prepare_sleep(void);

/**
 * Notify the LP-core that the HP-core just woke up.
 * Sets hp_core_active = 1 (если ещё не 1) и уведомляет core service о пользовательской активности.
 */
void meshcore_notify_active(void);

/**
 * Check if the SLEEP button was pressed while HP was active.
 * Non-blocking; returns true once, then clears the flag.
 */
bool meshcore_sleep_button_pressed(void);

/**
 * Apply new LoRa configuration.
 * Writes parameters to shared memory and sends LP_CMD_RECONFIG.
 */
void meshcore_set_lora_config(const mc_lora_config_t *cfg);
void meshcore_manager_persist_lora_config(const mc_lora_config_t *cfg);
void meshcore_manager_mc_diag_now(void);
void meshcore_manager_lp_watchdog_restart(void);

#include "meshcore_platform.h"

uint32_t meshcore_get_timestamp(void);

/**
 * Publish our Ed25519 public key to LP-core: sets identity_hash and the
 * 32-byte self_pub_key used to drop our own re-broadcast ADVERTs.
 */
void meshcore_set_self_identity(const uint8_t pub_key[MC_PUB_KEY_SIZE]);

/* true (один раз) если при старте обнаружена потеря LP RAM по lp_session_nonce и нужен повторный push конфигурации */
bool meshcore_lp_config_reapply_consume(void);

/**
 * Add a channel hash for LP-core group-message filtering.
 * @return false if channel list is full (MC_MAX_CHANNELS).
 */
bool meshcore_add_channel_hash(uint8_t hash);

/**
 * Replace the full LP-core channel hash filter table.
 * @param hashes Array of channel hashes (may be NULL if count == 0).
 * @param count Number of hashes (clamped to MC_MAX_CHANNELS).
 */
bool meshcore_set_channel_hashes(const uint8_t *hashes, uint8_t count);

/**
 * Set the flood scope TransportKey for LP-core scoped ACKs.
 * @param key 16-byte TransportKey, or NULL to clear (unscoped).
 */
void meshcore_set_scope_key(const uint8_t key[16]);

/**
 * Set the default hash size (1, 2, or 3) for the LP-core to prefer
 * during ACK generation and address lookup.
 */
void meshcore_set_default_hash_size(uint8_t size);

/**
 * Enable/disable promiscuous RX mode.
 * When enabled the LP-core accepts ALL received packets (no hash filter).
 * Useful for diagnosing whether ANY LoRa packets reach the hardware.
 */
void meshcore_set_promisc(bool enable);
bool meshcore_get_promisc(void);

/**
 * Start a FreeRTOS task that periodically drains the LP ring buffer
 * to SD storage.  Must be called after meshcore_manager_init() and
 * meshcore_storage_init().
 */
void meshcore_start_drain_task(void);

/**
 * Start a FreeRTOS task that reads text commands from USB serial stdin.
 * Commands: ADVERT, MSG <text>, STATUS, PROMISC ON|OFF
 */
void meshcore_start_serial_cmd_task(void);

/**
 * @brief Write contact record to FRAM via LP-core proxy
 * @param slot  Target slot index (0..511)
 * @param pub_key  32-byte public key
 * @param enc_secret  32-byte encrypted shared secret
 * @return ESP_OK on success, ESP_ERR_TIMEOUT if LP-core hangs
 */
esp_err_t meshcore_manager_acl_write(uint16_t slot, const uint8_t *pub_key, const uint8_t *enc_secret);

/**
 * @brief Delete contact record from FRAM via LP-core proxy
 * @param slot  Target slot index (0..511)
 * @return ESP_OK on success, ESP_ERR_TIMEOUT if LP-core hangs
 */
esp_err_t meshcore_manager_acl_delete(uint16_t slot);

#ifdef __cplusplus
}
#endif
