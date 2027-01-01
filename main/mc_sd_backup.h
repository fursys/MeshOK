#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Разовый самобэкап каталога /sdcard/meshcore на саму SD в /sdcard/meshcore_stage0_backup
 * (этап 0 шаг 1/6 — выбранный пользователем способ бэкапа). Срабатывает только один раз:
 * наличие валидного файла BACKUP_OK прекращает повторные копирования.
 * Возвращает 0 при готовом валидном бэкапе (уже был или создан сейчас), <0 при ошибке.
 */
int mc_sd_stage0_backup_once(void);

#ifdef __cplusplus
}
#endif
