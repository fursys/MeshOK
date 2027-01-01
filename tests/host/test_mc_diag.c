#include <stdio.h>
#include <string.h>

#include "mc_diag.h"

int main(void)
{
    mc_diag_counters_t c;
    mc_diag_reset(&c);
    if (c.rx_stored != 0 || c.storage_retry_events != 0) return 1;
    c.rx_stored = 123;
    c.rx_skipped_dup = 7;
    c.storage_retry_events = 4;
    c.tx_radio_ok = 15;

    char buf[4096];
    int n = mc_diag_format_json(buf, sizeof(buf), &c, 123456, 2, 1,
                                500, 300, 20, 128, 40, 1, 9, 1,
                                100000, 80000, 20000000);
    if (n <= 0 || n != (int)strlen(buf)) return 2;
    char tiny[32];
    if (mc_diag_format_json(tiny, sizeof(tiny), &c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) != -1) return 3;
    printf("MC-DIAG %s\n", buf);
    return 0;
}
