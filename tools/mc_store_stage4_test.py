#!/usr/bin/env python3
"""Этап 4 on-target прогон: Phase A v2 на /sdcard/meshcore_v2_test + 24 esp_restart() в точках ФС.
Только целевая плата MeshOK (компаньон не используется; drain_task в этом билде отключён).
"""
import argparse
import json
import os
import re
import subprocess
import time
from pathlib import Path

import serial

DEFAULT_HP = "/dev/ttyACM0"
REPO = Path(__file__).resolve().parent.parent


def open_hp(port_path):
    s = serial.Serial()
    s.port = port_path
    s.baudrate = 115200
    s.timeout = 0.2
    s.dtr = False
    s.rts = False
    s.open()
    s.dtr = False
    s.rts = False
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=DEFAULT_HP)
    ap.add_argument("--timeout", type=float, default=900.0)
    ap.add_argument("--no-flash", action="store_true")
    ap.add_argument("--out-prefix", default=str(REPO / "build/test_results/s4_on_target"))
    args = ap.parse_args()

    subprocess.run(["pkill", "-f", "[i]df_monitor"], check=False)
    if not args.no_flash:
        r = subprocess.run([str(REPO / "flash_app_only.sh"), "--no-build"], cwd=REPO,
                           capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            print("FLASH FAILED:", r.stdout[-2000:], r.stderr[-2000:])
            return 2

    hp = open_hp(args.port)
    out_log = args.out_prefix + ".log"
    out_json = args.out_prefix + ".json"
    Path(out_log).parent.mkdir(parents=True, exist_ok=True)

    raw_all = bytearray()
    line_buf = bytearray()
    seen_crash_markers = 0
    boot_markers = 0
    panic_lines = []
    s4_boot_checks = 0
    s4_test_done = False
    done_at = None
    last_byte_ts = time.time()
    t0 = time.time()
    summary_line = None
    disconnects = 0
    interesting_re = re.compile(r"^(S4_|S4A_|I \(\d+\) mc_store: Storage init|I \(\d+\) mc_mgr: LP-core started|.*Guru Meditation.*|.*abort\(\).*)")

    with open(out_log, "wb") as lf:
        while time.time() - t0 < args.timeout:
            now = time.time()
            if s4_test_done and done_at is not None and now - done_at > 3.0:
                break
            if not s4_test_done and now - last_byte_ts > 150.0:
                print("INACTIVITY TIMEOUT (>150s without serial bytes)", flush=True)
                break

            try:
                chunk = hp.read(256)
            except (serial.SerialException, OSError) as e:
                disconnects += 1
                print(f"[serial reconnect #{disconnects}] {e}", flush=True)
                try:
                    hp.close()
                except Exception:
                    pass
                time.sleep(0.5)
                hp = None
                while hp is None and time.time() - t0 < args.timeout:
                    if not os.path.exists(args.port):
                        time.sleep(0.2)
                        continue
                    try:
                        hp = open_hp(args.port)
                    except (serial.SerialException, OSError):
                        hp = None
                        time.sleep(0.25)
                if hp is None:
                    break
                last_byte_ts = time.time()
                continue

            if not chunk:
                # Никогда не переоткрываем порт по тишине: открытие USB-JTAG вызывает CHIP_USB_UART_RESET.
                continue

            last_byte_ts = time.time()
            lf.write(chunk)
            lf.flush()
            raw_all.extend(chunk)
            line_buf.extend(chunk)
            while b"\n" in line_buf:
                ln, _, rest = line_buf.partition(b"\n")
                line_buf = bytearray(rest)
                text = ln.decode("utf-8", errors="replace").rstrip("\r")
                if "rst:0x" in text or text.startswith("ESP-ROM:"):
                    boot_markers += 1
                if "S4_CRASH_NOW" in text:
                    seen_crash_markers += 1
                if "S4_BOOT_CHECK" in text:
                    s4_boot_checks += 1
                if "Guru Meditation" in text or "abort()" in text:
                    panic_lines.append(text)
                if "S4_ALL_SUMMARY" in text:
                    summary_line = text
                if "S4_TEST_DONE" in text:
                    s4_test_done = True
                    done_at = time.time()
                if interesting_re.match(text) and ("S4_CHECK" not in text or "FAIL" in text) or "S4_BOOT_CHECK" in text or "S4_CRASH_NOW" in text or "S4_FINISH" in text or "S4_STEP_FAIL_DETAIL" in text or "S4_BOOT_CHECK" in text:
                    print(text, flush=True)

    try:
        hp.close()
    except Exception:
        pass

    joined = raw_all.decode("utf-8", errors="replace")
    pass_re = re.search(r"S4_ALL_SUMMARY pass=(\d+) fail=(\d+).*", summary_line or "")
    result = {
        "elapsed_s": round(time.time() - t0, 1),
        "s4_test_done": s4_test_done,
        "summary_line": summary_line,
        "summary_pass": int(pass_re.group(1)) if pass_re else -1,
        "summary_fail": int(pass_re.group(2)) if pass_re else -1,
        "crash_now_count": joined.count("S4_CRASH_NOW"),
        "boot_banner_count": boot_markers,
        "lp_started_count": len(re.findall(r"LP-core started \(firmware", joined)),
        "storage_init_count": len(re.findall(r"mc_store: Storage init:", joined)),
        "s4_boot_check_count": s4_boot_checks,
        "s4_boot_check_pass_in_log": len(re.findall(r"S4_BOOT_CHECK .*\bok=1\b", joined)),
        "disconnects_reopened": disconnects,
        "guru_meditation_count": joined.count("Guru Meditation"),
        "s4_check_fail_lines": [ln for ln in joined.splitlines() if "S4_CHECK" in ln and "FAIL" in ln],
        "crash_missed_lines": [ln for ln in joined.splitlines() if "S4_CRASH_HOOK_MISS" in ln],
    }
    result["pass"] = (
        result["s4_test_done"]
        and result["summary_fail"] == 0
        and result["summary_pass"] >= 30
        and result["crash_now_count"] >= 24
        and result["crash_missed_lines"] == []
        and result["s4_check_fail_lines"] == []
        and result["guru_meditation_count"] == 0
    )
    Path(out_json).write_text(json.dumps(result, indent=2, ensure_ascii=False))
    print("RESULT:", json.dumps(result, indent=2, ensure_ascii=False), flush=True)
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
