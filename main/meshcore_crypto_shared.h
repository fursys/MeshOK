#pragma once

#include <stdint.h>

/**
 * @brief Master Key for AES-128 encryption of secrets stored in FRAM.
 * Shared between HP and LP cores.
 */
static const uint8_t MC_MASTER_KEY[16] = {
    0x4D, 0x65, 0x73, 0x68, 0x4F, 0x4B, 0x5F, 0x4D,
    0x61, 0x73, 0x74, 0x65, 0x72, 0x4B, 0x65, 0x79  /* "MeshOK_MasterKey" */
};
