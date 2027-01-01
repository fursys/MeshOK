#!/usr/bin/env bash
# Этап 4 (шаги 4.1/4.2, 4.6): граница владельца SD для MeshCore.
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

"${SCRIPT_DIR}/check_meshcore_boundaries.sh"

python3 - "$REPO_ROOT" <<'PYEOF'
import pathlib, re, sys

root = pathlib.Path(sys.argv[1])
main = root / "main"
prod_files = [
    main / "meshcore_storage.c",
    main / "meshcore/mc_client.c",
    main / "meshcore/mc_client_core.c",
    main / "meshcore/mc_client_service.c",
    main / "meshcore/mc_store_fs.c",
    main / "meshcore/mc_store_chat_v2.c",
]

# Прямой вызов функции (не метод через -> или .) без префикса идентификатора
raw_stdio = re.compile(r'(?<![A-Za-z0-9_>.-])(?:fopen|fread|fwrite|fflush|fclose|fseek|rename|remove)\s*\(')
svfs_call = re.compile(r'\bs_vfs\s*\.\s*(?:open|read|write|fflush|close|lseek|size|rename|remove|stat|ftruncate|fsync)\s*\(')
mcfile_call = re.compile(r'(?<![A-Za-z0-9_])\bmc_file_[a-zA-Z0-9_]+\s*\(')
svfs_direct = re.compile(r'\bs_vfs\b')

violations = []
for p in prod_files:
    txt = p.read_text(encoding="utf-8")
    for i, line in enumerate(txt.splitlines(), 1):
        if raw_stdio.search(line):
            violations.append(f"{p.relative_to(root)}:{i}: raw stdio call: {line.strip()}")

stor = (main / "meshcore_storage.c").read_text(encoding="utf-8")
for i, line in enumerate(stor.splitlines(), 1):
    if svfs_call.search(line) or mcfile_call.search(line) or re.search(r"\bvfs\s*->\s*(open|read|write|fflush|close|lseek|size|rename|remove|stat|ftruncate|fsync)\s*\(", line):
        violations.append(f"main/meshcore_storage.c:{i}: direct s_vfs/mc_file call: {line.strip()}")

for p in [main / "meshcore/mc_store_fs.c", main / "meshcore/mc_store_chat_v2.c"]:
    for i, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
        if svfs_direct.search(line):
            violations.append(f"{p.relative_to(root)}:{i}: global s_vfs in pure FS module: {line.strip()}")

if violations:
    print("STORE BOUNDARY VIOLATIONS:", file=sys.stderr)
    for v in violations:
        print("  " + v, file=sys.stderr)
    sys.exit(1)

print("OK: MeshCore store boundary clean (runtime file I/O only via mc_vfs_ops_t / mc_fs_* / mc_v2_* on storage_task)")
PYEOF
