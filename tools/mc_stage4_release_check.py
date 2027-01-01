#!/usr/bin/env python3
"""Релизная проверка этапа 4 на MeshOK без тестовых Kconfig-флагов:
- app-flash релизной сборки на MeshOK по by-id;
- загрузка LP, space-gate, атомарная метаданная v2;
- LarsonTest шлёт 1 PM и 1 сообщение в #furtest -> ленивая миграция историй /sdcard/meshcore на v2 + сохранение;
- контроль отсутствия перезагрузок, паник и ошибок записи метаданных.
"""
import json
import re
import subprocess
import time
from pathlib import Path

import serial

from mc_client_smoke_test import Companion, companion_init_and_find, companion_sync_drain
from mc_ui_stage3_test import send_comp_pm, send_comp_ch

REPO = Path(__file__).resolve().parent.parent
HP_PORT = "/dev/ttyACM0"
COMP_PORT = "/dev/ttyACM1"


def main():
    subprocess.run(["pkill", "-f", "[i]df_monitor"], check=False)
    r = subprocess.run([str(REPO / "flash_app_only.sh"), "--no-build"], cwd=REPO,
                       capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        print("FLASH FAILED", r.stdout[-1500:], r.stderr[-1500:])
        return 2

    hp = serial.Serial()
    hp.port = HP_PORT
    hp.baudrate = 115200
    hp.timeout = 0.1
    hp.dtr = False
    hp.rts = False
    hp.open()
    hp.dtr = False
    hp.rts = False

    comp = Companion(COMP_PORT)
    contacts_list, fur_idx = companion_init_and_find(comp)
    meshok_ct = [c for c in contacts_list if c["name"].strip() == "MeshOK"]
    if not meshok_ct or fur_idx is None:
        print("MeshOK or #furtest not found on companion", [c["name"] for c in contacts_list])
        hp.close()
        comp.close()
        return 3
    meshok_prefix6 = meshok_ct[0]["pub_key"][:6]
    companion_sync_drain(comp, max_n=30, timeout_per=1.5)

    lines = []
    partial = bytearray()
    t0 = time.time()
    pm_sent = False
    ch_sent = False
    out_log = REPO / "build/test_results/s4_release_migration.log"
    with open(out_log, "w", buffering=1) as lf:
        while time.time() - t0 < 55.0:
            now = time.time()
            data = hp.read(4096)
            if data:
                partial.extend(data)
                while b"\n" in partial:
                    raw, _, rest = bytes(partial).partition(b"\n")
                    partial[:] = rest
                    line = raw.decode("utf-8", errors="replace").rstrip("\r")
                    lines.append(line)
                    lf.write(line + "\n")
                    if ("Migrated chat" in line or "v2 space gate" in line or "Storage init:" in line
                            or "LP-core started" in line or "S4 rel" in line or "CORRUPT" in line or "meta save failed" in line):
                        print(line, flush=True)
            if not pm_sent and now - t0 >= 20.0:
                r1 = send_comp_pm(comp, meshok_prefix6, b"S4 rel PM check")
                lf.write(f"[COMP] send pm r1={r1}\n")
                pm_sent = True
            if pm_sent and not ch_sent and now - t0 >= 25.0:
                r2 = send_comp_ch(comp, fur_idx, b"S4 rel furtest")
                lf.write(f"[COMP] send ch r2={r2}\n")
                ch_sent = True
            time.sleep(0.03)

    try:
        hp.close()
        comp.close()
    except Exception:
        pass

    joined = "\n".join(lines)
    mig_lines = [l for l in lines if "Migrated chat to v2: path=/sdcard/meshcore/" in l]
    result = {
        "boot_banners_esp_rom": joined.count("ESP-ROM:"),
        "lp_started": joined.count("LP-core started (firmware"),
        "storage_init_ok": ("Storage init:" in joined and "load_err=0/0" in joined),
        "space_gate_logged": ("v2 space gate" in joined),
        "migrated_main_chats_count": len(mig_lines),
        "migrated_main_chats_sample": mig_lines[:6],
        "pm_received_and_stored": ("S4 rel PM" in joined and "TXT_MSG from 'LarsonTest'" in joined),
        "ch_received_and_stored": ("S4 rel furtest" in joined and "GRP_TXT:" in joined),
        "meta_save_errors": joined.count("meta save failed"),
        "degraded_or_corrupt_meta": len(re.findall(r"contacts\.bin CORRUPT|channels\.bin CORRUPT", joined)),
        "guru_meditation": joined.count("Guru Meditation"),
        "rst_reasons": re.findall(r"rst:0x[0-9a-f]+\s*\([^\)]+\)", joined),
    }
    result["pass"] = (
        result["boot_banners_esp_rom"] == 1
        and result["lp_started"] == 1
        and result["storage_init_ok"]
        and result["space_gate_logged"]
        and result["migrated_main_chats_count"] >= 2
        and result["pm_received_and_stored"]
        and result["ch_received_and_stored"]
        and result["meta_save_errors"] == 0
        and result["degraded_or_corrupt_meta"] == 0
        and result["guru_meditation"] == 0
    )
    (REPO / "build/test_results/s4_release_migration.json").write_text(
        json.dumps(result, indent=2, ensure_ascii=False))
    print("RESULT:", json.dumps(result, indent=2, ensure_ascii=False), flush=True)
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
