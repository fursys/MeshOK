#!/usr/bin/env bash
# Проверяет, что запись meshcore_shared.command в HP-коде выполняется только в mc_lp_gateway.c.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

violations=$(grep -rnE --include='*.c' --include='*.cpp' --include='*.h' -- '->command[[:space:]]*=[^=]|[^_a-zA-Z]shared\.command[[:space:]]*=[^=]' main components 2>/dev/null \
    | grep -v 'main/lp_core/' \
    | grep -v 'main/meshcore/mc_lp_gateway.c' \
    | grep -v 'axp202_command' \
    | grep -v 'rtc_command' || true)

if [ -n "$violations" ]; then
    echo "LP GATEWAY BOUNDARY VIOLATIONS (direct command writes outside mc_lp_gateway.c):"
    printf '%s\n' "$violations"
    exit 1
fi
echo "LP gateway boundaries OK (command writes only in mc_lp_gateway.c)"

# Инварианты mc_core_service (шаг 5.5): никакого buf_msg_count, прямого command, DUMP_REQ, vTaskSuspend/Resume и блокирующих TX/store
core_files="main/meshcore/mc_core_service.c main/meshcore/mc_repository.c"
core_viol=$(grep -nE "buf_msg_count|LP_CMD_DUMP_REQ|vTaskSuspend|vTaskResume|meshcore_send_packet\(|batch_submit_and_wait\(|->command[[:space:]]*=[^=]" $core_files 2>/dev/null || true)
if [ -n "$core_viol" ]; then
    echo "MC CORE SERVICE BOUNDARY VIOLATIONS:"
    printf '%s\n' "$core_viol"
    exit 1
fi
echo "mc_core_service boundaries OK (no buf_msg_count / direct command / blocking TX-store)"
