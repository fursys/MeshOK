#pragma once

#include "mc_client_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

const mc_client_backend_ops_t *mc_client_service_backend_ops(void);
uint32_t mc_client_service_worker_hwm_bytes(void);

#ifdef __cplusplus
}
#endif
