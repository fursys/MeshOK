#!/usr/bin/env bash
# Проверка границы UI MeshCore (этап 3 плана реструктуризации):
# components/apps/meshcore/ не должен зависеть от legacy storage/manager/shared,
# не должен вызывать legacy meshcore_* функции или открывать файлы SD напрямую.
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"
UI_DIR="${REPO_ROOT}/components/apps/meshcore"

if [[ ! -d "$UI_DIR" ]]; then
    echo "Ошибка: каталог не найден: $UI_DIR" >&2
    exit 2
fi

PATTERN='#include[[:space:]]*[<"](meshcore_storage\.h|meshcore_manager\.h|meshcore_shared\.h)[>"]|\bmeshcore_[a-zA-Z0-9_]+[[:space:]]*\(|\b(mc_contact_t|mc_channel_t|mc_message_t|mc_identity_t)\b|\bMC_STORE_[A-Z_]+|/sdcard|\bfopen[[:space:]]*\('

MATCHES="$(grep -RInE --include='*.c' --include='*.cpp' --include='*.h' --include='*.hpp' "$PATTERN" "$UI_DIR" || true)"

if [[ -n "$MATCHES" ]]; then
    echo "НАРУШЕНИЯ границы MeshCore UI (разрешён только публичный meshcore_client.h / mc_client_*):" >&2
    echo "$MATCHES" >&2
    exit 1
fi

# Явный запрет прямых системных open() с SD-путями или любых файловых вызовов ФС
FS_CALLS="$(grep -RInE --include='*.c' --include='*.cpp' --include='*.h' --include='*.hpp' '(^|[^a-zA-Z0-9_])(open|remove|rename|unlink)[[:space:]]*\(' "$UI_DIR" || true)"
if [[ -n "$FS_CALLS" ]]; then
    echo "НАРУШЕНИЯ: прямые файловые операции в UI MeshCore:" >&2
    echo "$FS_CALLS" >&2
    exit 1
fi

echo "OK: meshcore_client boundary clean (0 violations in $UI_DIR)"
exit 0
