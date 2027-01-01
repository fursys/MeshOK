#include "mc_client_backend.h"
#include "mc_client_service.h"

const mc_client_backend_ops_t *mc_client_active_backend(void)
{
    return mc_client_service_backend_ops();
}
