#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Вызывается один раз в main.cpp сразу после meshcore_storage_init() при MC_TEST_FAULTS=y.
 * Активен только когда CONFIG_MESHOK_MC_STAGE4_AUTOTEST=y. Использует изолированный
 * каталог /sdcard/meshcore_v2_test и не трогает файлы пользователя /sdcard/meshcore. */
void mc_s4_store_test_boot_hook(void);

#ifdef __cplusplus
}
#endif
