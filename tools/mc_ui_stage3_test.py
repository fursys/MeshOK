#!/usr/bin/env python3
"""
Аппаратный оркестратор приёмки этапа 3 (UI MeshCore на meshcore_client).

Требуется заранее собранная прошивка с CONFIG_MESHOK_MC_TEST_FAULTS=y.
Перед запуском обязательно получить подтверждение пользователя на подключение компаньона
и передачу тестовых пакетов в эфир (правило AGENTS.md).

Порты — только стабильные by-id. Порт HP открывается один раз и держится до конца;
компаньон открывается с DTR=True (никогда не сбрасывается в DTR=False).
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

import serial

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tools"))
from mc_client_smoke_test import (  # noqa: E402
    Companion, wait_new_codes, companion_init_and_find, companion_sync_drain
)

DEFAULT_HP = "/dev/ttyACM0"
DEFAULT_COMP = "/dev/ttyACM1"


def send_comp_pm(comp, prefix6: bytes, text: bytes, attempt: int = 1):
    ts = struct.pack("<I", int(time.time()))
    c0 = len(comp.frames)
    comp.send(bytes([2, 0, attempt]) + ts + prefix6 + text)
    try:
        r, _ = wait_new_codes(comp, {6, 1}, c0, 8.0)
        return r.hex()
    except TimeoutError:
        return "timeout"


def send_comp_ch(comp, ch_idx: int, text: bytes):
    ts = struct.pack("<I", int(time.time()))
    c0 = len(comp.frames)
    comp.send(bytes([3, 0, ch_idx]) + ts + text)
    try:
        r, _ = wait_new_codes(comp, {0, 1}, c0, 8.0)
        return r.hex()
    except TimeoutError:
        return "timeout"


def set_comp_channel(comp, ch_idx: int, name: bytes, secret16: bytes):
    nb = name[:31] + b"\x00"
    nb = nb + b"\x00" * (32 - len(nb))
    payload = bytes([0x20, ch_idx]) + nb + secret16[:16].ljust(16, b"\x00")
    c0 = len(comp.frames)
    comp.send(payload)
    try:
        r, _ = wait_new_codes(comp, {0, 1}, c0, 8.0)
        return r[0]
    except TimeoutError:
        return -1


def find_free_comp_channel(comp, exclude_idx=None):
    for ci in range(0, 16):
        if exclude_idx is not None and ci == exclude_idx:
            continue
        c0 = len(comp.frames)
        comp.send(bytes([0x1F, ci]))
        try:
            r, _ = wait_new_codes(comp, {0x12, 0x01}, c0, 2.0)
            if r[0] == 0x01:
                return ci
            if r[0] == 0x12 and len(r) >= 50:
                nm = r[2:34].split(b"\x00")[0]
                sec = r[34:50]
                if not nm and sec == b"\x00" * 16:
                    return ci
        except TimeoutError:
            pass
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=DEFAULT_HP)
    ap.add_argument("--companion", default=DEFAULT_COMP)
    ap.add_argument("--no-flash", action="store_true")
    ap.add_argument("--timeout", type=float, default=1000.0)
    ap.add_argument("--out-prefix", default=str(REPO / "build/test_results/s3_ui_test"))
    args = ap.parse_args()

    subprocess.run(["pkill", "-f", "[i]df_monitor"], check=False)
    if not args.no_flash:
        r = subprocess.run([str(REPO / "flash_app_only.sh"), "--no-build"], cwd=REPO,
                           capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            print(r.stdout[-1500:])
            print(r.stderr[-1500:])
            return 1

    hp = serial.Serial()
    hp.port = args.port
    hp.baudrate = 115200
    hp.timeout = 0.1
    hp.dtr = False
    hp.rts = False
    hp.open()
    hp.dtr = False
    hp.rts = False

    comp = Companion(args.companion)
    contacts, fur_idx = companion_init_and_find(comp)
    meshok_ct = [c for c in contacts if c["name"].strip() == "MeshOK"]
    if not meshok_ct:
        print("MeshOK not found in LarsonTest contacts", [c["name"] for c in contacts])
        hp.close()
        comp.close()
        return 2
    meshok_prefix6 = meshok_ct[0]["pub_key"][:6]
    pre_drained = len(companion_sync_drain(comp))
    print(f"companion init ok fur_idx={fur_idx} pre_drained={pre_drained}", flush=True)

    out_log = args.out_prefix + ".log"
    out_json = args.out_prefix + ".json"
    Path(out_log).parent.mkdir(parents=True, exist_ok=True)

    lines = []
    partial = bytearray()
    air_armed = False
    air_sends = 0
    last_air_send = 0.0
    air_comp_idx = None
    s12_rx_armed = False
    s12_rx_sends = 0
    s12_arm_t = 0.0
    s12_last_send = 0.0
    bg_sent = False
    ui3_done = False
    s12_done = False
    t0 = time.time()
    deadline = t0 + args.timeout

    pass_lines, fail_lines = [], []
    cycle_lines, summary_lines = [], []
    air_events, bg_events = [], []

    with open(out_log, "w", buffering=1) as lf:
        lf.write(f"# stage3 UI test start {time.strftime('%H:%M:%S')} pre_drained={pre_drained}\n")
        while time.time() < deadline and not ui3_done:
            now = time.time()
            try:
                data = hp.read(4096)
            except Exception as e:
                lf.write(f"[MONITOR] hp read error: {e}\n")
                break
            if data:
                partial.extend(data)
                while b"\n" in partial:
                    raw, _, rest = bytes(partial).partition(b"\n")
                    partial[:] = rest
                    line = raw.decode("utf-8", errors="replace").rstrip("\r")
                    lines.append(line)
                    lf.write(line + "\n")
                    if "UI3 " in line or "SELFTEST_SUMMARY" in line or "SELFTEST_DONE" in line or "UI3_CYCLE" in line or "UI3_HEAP" in line or "UI3_STACK" in line:
                        print(line, flush=True)
                    if line.endswith(" PASS") and (" UI3 " in line):
                        pass_lines.append(line)
                    elif line.endswith(" FAIL") and (" UI3 " in line):
                        fail_lines.append(line)
                    elif "SELFTEST" in line and line.endswith(" FAIL"):
                        fail_lines.append(line)
                    elif " CS2 " in line and line.endswith(" FAIL"):
                        fail_lines.append(line)
                    if "UI3_CYCLE" in line or "UI3_HEAP_SUMMARY" in line or "UI3_STACK_HWM" in line:
                        cycle_lines.append(line)
                    if "SELFTEST_SUMMARY" in line or "CS2_SUMMARY" in line or "UI3_SUMMARY" in line:
                        summary_lines.append(line)
                    if "UI3_AIR_CH_ARMED" in line and not air_armed:
                        air_armed = True
                        # добавляем #s3air на компаньон в свободный слот
                        comp_test_name = b"#s3air"
                        psk = hashlib.sha256(b"#s3air").digest()[:16]
                        air_comp_idx = find_free_comp_channel(comp, exclude_idx=fur_idx)
                        lf.write(f"[MONITOR] air channel free comp idx={air_comp_idx}\n")
                        if air_comp_idx is not None:
                            rc = set_comp_channel(comp, air_comp_idx, comp_test_name, psk)
                            air_events.append(f"set_comp_channel idx={air_comp_idx} rc={rc}")
                    if "UI3_BG_RX_ARMED" in line and not bg_sent:
                        bg_sent = True
                        res = send_comp_pm(comp, meshok_prefix6, b"UI3 bg closed pm")
                        bg_events.append(res)
                    if "CLIENT_SMOKE_RX_ARMED" in line and not s12_rx_armed:
                        s12_rx_armed = True
                        s12_arm_t = now
                    if "SELFTEST_DONE" in line:
                        s12_done = True
                    if "UI3_DONE" in line:
                        ui3_done = True

            # Отправка пакета на новый канал с компаньона (до 3 попыток с интервалом 6 с пока UI ждёт)
            if air_armed and air_comp_idx is not None and air_sends < 3:
                tnow = time.time()
                if air_sends == 0 and last_air_send == 0.0:
                    last_air_send = tnow - 3.0  # первый пакет сразу при arm (канал на UI уже открывается)
                if tnow - last_air_send >= 6.0:
                    already_ok = any("U19_live_packet_on_new_channel_received_in_UI" in x for x in pass_lines)
                    if not already_ok:
                        txt = f"UI3 air on new ch try {air_sends + 1}".encode()
                        res = send_comp_ch(comp, air_comp_idx, txt)
                        air_events.append(f"ch_try{air_sends+1} txt={txt.decode()} resp={res}")
                        last_air_send = time.time()
                    else:
                        air_sends = 3
                    if air_sends < 3:
                        air_sends += 1

            # Входящие PM + #furtest для smoke этапа 2 (до 3 попыток с шагом 12 с, если ещё не PASS)
            if s12_rx_armed and s12_rx_sends < 3:
                tnow = time.time()
                send_it = False
                if s12_rx_sends == 0 and tnow - s12_arm_t >= 0.5:
                    send_it = True
                elif s12_rx_sends >= 1 and tnow - s12_last_send >= 12.0:
                    need20 = not any("CS2 S20_incoming_dm_event_queue" in x and x.endswith("PASS") for x in lines)
                    need21 = not any("CS2 S21_incoming_furtest_event_queue" in x and x.endswith("PASS") for x in lines)
                    if need20 or need21:
                        send_it = True
                if send_it:
                    s12_rx_sends += 1
                    s12_last_send = tnow
                    r1 = send_comp_pm(comp, meshok_prefix6, b"S2 incoming DM s2")
                    time.sleep(1.0)
                    r2 = send_comp_ch(comp, fur_idx, b"S2 incoming CH furtest") if fur_idx is not None else "no_fur"
                    air_events.append(f"s12_rx_send{s12_rx_sends} pm={r1} ch={r2}")

    # Собираем сообщения на компаньоне (оффлайн-очередь и push-кадры)
    rx_msgs = companion_sync_drain(comp, max_n=50, timeout_per=3.0)
    _, all_cf = comp.snapshot(0)
    m_tx = re.findall(r"UI3_TX_STRINGS dm='([^']+)' ch='([^']+)'", "\n".join(lines))
    dm_str = m_tx[-1][0] if m_tx else "UI3 DM (not found)"
    ch_str = m_tx[-1][1] if m_tx else "UI3 CH (not found)"
    dm_b = dm_str.encode()
    ch_b = ch_str.encode()
    comp_got_ui_dm = any(dm_b in r for r in rx_msgs) or any(dm_b in f for f in all_cf)
    comp_got_ui_ch = any(ch_b in r for r in rx_msgs) or any(ch_b in f for f in all_cf)
    # так как air-тест шлёт текст с суффиксом try N, проверим наличие хотя бы одного
    air_sent_texts = [e for e in air_events if "ch_try" in e]

    # Удаляем тестовый канал на компаньоне, возвращая его пустым
    cleanup_comp = None
    if air_comp_idx is not None:
        cleanup_comp = set_comp_channel(comp, air_comp_idx, b"", b"\x00" * 16)

    hp.close()
    comp.close()

    joined = "\n".join(lines)
    summary = {
        "duration_s": round(time.time() - t0, 1),
        "s12_done": s12_done,
        "ui3_done": ui3_done,
        "ui3_pass": len(pass_lines),
        "ui3_fail": len(fail_lines),
        "fail_lines": fail_lines,
        "summary_lines": summary_lines,
        "companion_pre_drained": pre_drained,
        "companion_got_ui_dm_from_meshok": comp_got_ui_dm,
        "companion_got_ui_furtest_from_meshok": comp_got_ui_ch,
        "air_channel_comp_idx": air_comp_idx,
        "air_events": air_events[:20],
        "comp_channel_cleanup_rc": cleanup_comp,
        "bg_events": bg_events,
        "reboots": len(re.findall(r"rst:0x", joined)),
        "crashes": len(re.findall(r"Guru Meditation|assert failed|abort\(\) was called", joined)),
        "metrics_lines": cycle_lines,
    }
    with open(out_json, "w") as f:
        json.dump(summary, f, ensure_ascii=False, indent=2)
    print(json.dumps(summary, ensure_ascii=False, indent=2), flush=True)
    ok = (ui3_done and s12_done and not fail_lines and comp_got_ui_dm and comp_got_ui_ch and
          cleanup_comp == 0 and summary["crashes"] == 0)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
