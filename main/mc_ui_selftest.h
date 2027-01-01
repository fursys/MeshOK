#pragma once

/* Тест этапа 3 на железе (компилируется активно только при CONFIG_MESHOK_MC_TEST_FAULTS=y). */
#ifdef __cplusplus
extern "C" {
#endif

void mc_ui_selftest_register(void *app_ptr, void *phone_ptr);
void mc_ui_selftest_notify_s12_done(void);

#ifdef __cplusplus
}
#endif
