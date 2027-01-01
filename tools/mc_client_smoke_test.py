#!/usr/bin/env python3
"""
Аппаратный прогон этапа 2: stage-1 selftest + smoke meshcore_client на плате MeshOK с компаньоном LarsonTest.

Что делает:
  1) ./flash_app_only.sh --no-build (требует предварительно собранную прошивку с CONFIG_MESHOK_MC_TEST_FAULTS=y);
  2) один раз открывает HP USB-JTAG serial и держит его до конца (не переоткрывает);
  3) общается с компаньоном по протоколу Companion ('<' host→dev, '>' dev→host, DTR держит поднятым);
  4) по лог-маркеру CLIENT_SMOKE_RX_ARMED отправляет от компаньона 1 PM и 1 GRP_TXT (#furtest);
  5) после SELFTEST_DONE проверяет фактический приём на компаньоне сообщений, отправленных MeshOK через клиент.

Перед запуском:
  - запросить подтверждение пользователя на подключение компаньона и передачу в эфир (AGENTS.md);
  - убедиться, что ни idf_monitor, ни другой процесс не держит порты;
  - прошивать только по by-id целевой платы.

Пример:
  python3 tools/mc_client_smoke_test.py \
      --port /dev/ttyACM0 \
      --companion /dev/ttyACM1
"""
import argparse
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import threading
import time

import serial

REPO = Path(__file__).resolve().parents[1]
DEFAULT_HP = "/dev/ttyACM0"
DEFAULT_COMP = "/dev/ttyACM1"


def make_frame(payload: bytes) -> bytes:
    return b"<" + struct.pack("<H", len(payload)) + payload


class Companion:
    def __init__(self, port):
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = 115200
        self.ser.timeout = 0.05
        self.ser.dtr = True
        self.ser.open()
        self.ser.dtr = True  # TinyUSB nRF52840: никогда не сбрасывать DTR в False
        self.lock = threading.Lock()
        self.frames = []
        self.stop = False
        self.th = threading.Thread(target=self._reader, daemon=True)
        self.th.start()

    def _reader(self):
        buf = bytearray()
        while not self.stop:
            try:
                chunk = self.ser.read(64)
            except Exception:
                time.sleep(0.05)
                continue
            if not chunk:
                continue
            buf.extend(chunk)
            while True:
                idx = buf.find(b">")
                if idx < 0:
                    buf.clear()
                    break
                if idx > 0:
                    del buf[:idx]
                if len(buf) < 3:
                    break
                ln = buf[1] | (buf[2] << 8)
                if ln > 2048:
                    del buf[0]
                    continue
                if len(buf) < 3 + ln:
                    break
                payload = bytes(buf[3:3 + ln])
                del buf[:3 + ln]
                with self.lock:
                    self.frames.append(payload)

    def send(self, payload: bytes):
        with self.lock:
            self.ser.write(make_frame(payload))
            self.ser.flush()

    def snapshot(self, since_idx=0):
        with self.lock:
            return len(self.frames), list(self.frames[since_idx:])

    def close(self):
        self.stop = True
        self.th.join(timeout=1)
        try:
            self.ser.close()
        except Exception:
            pass


def wait_new_codes(comp, codes, since_idx, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        _, frames = comp.snapshot(since_idx)
        for i, f in enumerate(frames):
            if f and f[0] in codes:
                return f, since_idx + i + 1
        time.sleep(0.02)
    raise TimeoutError(f"companion response timeout codes={codes}")


def companion_sync_drain(comp, max_n=100, timeout_per=2.0):
    out = []
    for _ in range(max_n):
        c0 = len(comp.frames)
        comp.send(bytes([0x0A]))
        try:
            resp, _ = wait_new_codes(comp, {0x0A, 0x07, 0x08, 0x10, 0x11}, c0, timeout_per)
        except TimeoutError:
            break
        if resp[0] == 0x0A:
            break
        out.append(resp)
    return out


def companion_init_and_find(comp):
    idx0 = len(comp.frames)
    comp.send(bytes([1]) + b"\x00" * 7 + b"MeshCoreUSB")
    wait_new_codes(comp, {5, 1}, idx0, 10.0)
    comp.send(bytes([6]) + struct.pack("<I", int(time.time())))
    time.sleep(0.2)

    idx1 = len(comp.frames)
    comp.send(bytes([4]))
    contacts = []
    st = time.time()
    while time.time() - st < 20:
        _, frames = comp.snapshot(idx1)
        done = False
        for f in frames:
            if not f:
                continue
            if f[0] == 3 and len(f) >= 132:
                contacts.append({"pub_key": f[1:33],
                                 "name": f[100:132].split(b"\x00")[0].decode("utf-8", "replace").strip()})
            elif f[0] == 4:
                done = True
        if done:
            break
        time.sleep(0.05)

    comp.send(bytes([0x16, 10]))
    _, qfr = comp.snapshot(idx1)
    max_ch = 16
    for f in qfr:
        if f and f[0] == 0x0D and len(f) > 3:
            max_ch = f[3] or 16
            break
    fur_idx = None
    for ci in range(min(max_ch, 40)):
        c0 = len(comp.frames)
        comp.send(bytes([0x1F, ci]))
        try:
            resp, _ = wait_new_codes(comp, {0x12, 0x01}, c0, 2.0)
            if resp[0] == 0x12:
                name = resp[2:34].split(b"\x00")[0].decode("utf-8", "replace").strip()
                if name.strip().lstrip("#").casefold() == "furtest":
                    fur_idx = ci
        except TimeoutError:
            pass
    return contacts, fur_idx


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=DEFAULT_HP)
    ap.add_argument("--companion", default=DEFAULT_COMP)
    ap.add_argument("--timeout", type=float, default=600.0)
    ap.add_argument("--no-flash", action="store_true", help="Не прошивать, только читать уже запущенный selftest")
    ap.add_argument("--out-prefix", default=str(REPO / "build/test_results/s2_client_selftest"))
    args = ap.parse_args()

    subprocess.run(["pkill", "-f", "[i]df_monitor"], check=False)
    if not args.no_flash:
        res = subprocess.run([str(REPO / "flash_app_only.sh"), "--no-build"], cwd=REPO,
                             capture_output=True, text=True, timeout=120)
        if res.returncode != 0:
            print(res.stdout[-2000:])
            print(res.stderr[-2000:])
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
        print("MeshOK contact not found on LarsonTest")
        hp.close()
        comp.close()
        return 2
    meshok_prefix6 = meshok_ct[0]["pub_key"][:6]
    pre_drained = len(companion_sync_drain(comp))
    print(f"companion contacts={len(contacts)} fur_idx={fur_idx} pre_drained={pre_drained}", flush=True)

    os.makedirs(os.path.dirname(args.out_prefix), exist_ok=True)
    out_log = args.out_prefix + ".log"
    out_json = args.out_prefix + ".json"
    pass_lines, fail_lines, summaries = [], [], []
    comp_ev_log = []
    armed = False
    arm_t = last_rx_send = 0.0
    rx_sends = 0
    done = False
    t0 = time.time()
    partial = bytearray()

    with open(out_log, "w", buffering=1) as lf:
        while time.time() - t0 < args.timeout and not done:
            now = time.time()
            data = hp.read(4096)
            if data:
                partial.extend(data)
                while b"\n" in partial:
                    raw, _, rest = bytes(partial).partition(b"\n")
                    partial[:] = rest
                    line = raw.decode("utf-8", errors="replace").rstrip("\r")
                    lf.write(line + "\n")
                    if "SELFTEST" in line or "CS2 " in line:
                        print(line, flush=True)
                    if re.search(r"SELFTEST .* (PASS|FAIL)$", line) or re.search(r"CS2 .* (PASS|FAIL)$", line):
                        (fail_lines if line.endswith("FAIL") else pass_lines).append(line)
                    if "SELFTEST_SUMMARY" in line or "CS2_SUMMARY" in line or "CS2_WORKER_STACK_HWM" in line:
                        summaries.append(line)
                    if "CLIENT_SMOKE_RX_ARMED" in line and not armed:
                        armed, arm_t = True, now
                    if "SELFTEST_DONE" in line:
                        done = True

            if armed and rx_sends < 3:
                send_now = False
                if rx_sends == 0 and now - arm_t >= 0.5:
                    send_now = True
                elif rx_sends >= 1 and now - last_rx_send >= 12.0:
                    need10 = not any(re.search(r"CS2 S20_incoming_dm_event_queue\s+PASS", x) for x in pass_lines)
                    need21 = not any(re.search(r"CS2 S21_incoming_furtest_event_queue\s+PASS", x) for x in pass_lines)
                    if need10 or need21:
                        send_now = True
                if send_now:
                    last_rx_send = now
                    rx_sends += 1
                    ts = struct.pack("<I", int(time.time()))
                    c0 = len(comp.frames)
                    comp.send(bytes([2, 0, 1]) + ts + meshok_prefix6 + b"S2 incoming DM s2")
                    try:
                        r, _ = wait_new_codes(comp, {6, 1}, c0, 8.0)
                        comp_ev_log.append(f"pm_send_resp={r.hex()}")
                    except TimeoutError:
                        comp_ev_log.append("pm_send_timeout")
                    time.sleep(1.0)
                    if fur_idx is not None:
                        c1 = len(comp.frames)
                        comp.send(bytes([3, 0, fur_idx]) + ts + b"S2 incoming CH furtest")
                        try:
                            r, _ = wait_new_codes(comp, {0, 1}, c1, 8.0)
                            comp_ev_log.append(f"ch_send_resp={r.hex()}")
                        except TimeoutError:
                            comp_ev_log.append("ch_send_timeout")
            time.sleep(0.02)

    rx_msgs = companion_sync_drain(comp, max_n=30, timeout_per=3.0)
    _, all_cf = comp.snapshot(0)
    adv_push = sum(1 for f in all_cf if f and f[0] in (0x80, 0x8A))
    hp.close()
    comp.close()

    summary = {
        "duration_s": round(time.time() - t0, 1),
        "done": done,
        "pass_count_lines": len(pass_lines),
        "fail_lines": fail_lines,
        "summaries": summaries,
        "companion_pre_drained": pre_drained,
        "companion_rx_messages_count": len(rx_msgs),
        "companion_got_pm_from_meshok": any(b"S2 client PM" in r for r in rx_msgs)
                                       or any(b"S2 client PM" in f for f in all_cf),
        "companion_got_furtest_from_meshok": any(b"S2 client #furtest" in r for r in rx_msgs)
                                             or any(b"S2 client #furtest" in f for f in all_cf),
        "companion_advert_pushes": adv_push,
        "companion_ev_log": comp_ev_log,
    }
    with open(out_json, "w") as jf:
        json.dump(summary, jf, ensure_ascii=False, indent=2)
    print(json.dumps(summary, ensure_ascii=False, indent=2), flush=True)
    return 0 if done and not fail_lines else 1


if __name__ == "__main__":
    sys.exit(main())
