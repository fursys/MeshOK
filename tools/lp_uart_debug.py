#!/usr/bin/env python3
"""Клиент отладочных команд LP-core по FTDI на LP UART (115200 8N1, TX->GPIO10, RX<-GPIO11).

Безопасно передавать команды только пока GPS не распаян на GPIO10 (либо отключён от линии).
Коды: 0 = sleep (эмуляция нажатия кнопки для сна, без переключения если уже спит),
      1 = wake (эмуляция нажатия кнопки для пробуждения, если уже бодрствует — no-op),
      2 = status (16-байтный пакет состояния LP с контрольной XOR-суммой),
      3 = bfull (только при спящем HP: пробуждение с причиной BUFFER_FULL для теста headless; бодрствующий HP — no-op),
      4 = diag (51-байтный пакет из 12 uint32 счётчиков s6_diag: HP boots, UI starts, headless, backlight/display, LP recoveries).
      Отдельные отладочные коды при MESHOK_LP_UART_DBG_CURRENT=y (default y, только бинарные байты):
      10 = текущая статистика среднего тока разряда батареи AXP202 (окно накоплено на LP в deep sleep HP),
      11 = сбросить накопители и начать окно, 12 = остановить набор выборок в окне.
Принимаются бинарные коды 0x00..0x04 и ASCII '0'..'4' (ASCII-режим передачи флага --ascii).
"""
import argparse
import struct
import time

import serial

DEFAULT_FTDI = "/dev/ttyUSB0"

CMD_SLEEP = 0
CMD_WAKE = 1
CMD_STATUS = 2
CMD_BFULL = 3
CMD_DIAG = 4
CMD_INJECT = 5
CMD_NC_WAKE = 6
CMD_FAULT_ARM = 7
CMD_FAULT_DISARM = 8
CMD_P4_BACKOFF_RESET = 9
CMD_CURR_READ = 10
CMD_CURR_RESET = 11
CMD_CURR_STOP = 12
CMD_CURR_ALL = 13
CREDIT_BYTE = 0x52
S6D_HP_BOOTS = 0
S6D_USER_UI_STARTS = 1
S6D_HEADLESS_STARTS = 2
S6D_HEADLESS_SLEEP_RET = 3
S6D_BACKLIGHT_CALLS = 4
S6D_DISPLAY_PWR_CALLS = 5
S6D_LP_RECOVERIES = 6
S6D_LAST_HEADLESS_FLAGS = 7
S6D_WD_SNAP_CMD = 8
S6D_WD_SNAP_STATE_STEP = 9
S6D_WD_SNAP_CRASH = 10
S6D_P4_FAIL_TOTAL = 11
ACK_MAGIC = 0xAC


class LpUartDebug:
    def __init__(self, port=DEFAULT_FTDI, baudrate=115200, timeout_s=3.0):
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baudrate
        self.ser.timeout = 0.05
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        self.ser.dtr = False
        self.ser.rts = False
        self.timeout_s = timeout_s

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass

    def flush_rx(self):
        self.ser.reset_input_buffer()

    def _read_exact(self, n, timeout_s=None):
        timeout = self.timeout_s if timeout_s is None else timeout_s
        deadline = time.monotonic() + timeout
        buf = bytearray()
        while len(buf) < n and time.monotonic() < deadline:
            chunk = self.ser.read(n - len(buf))
            if chunk:
                buf.extend(chunk)
        if len(buf) != n:
            raise TimeoutError(f"LP UART short read: got {len(buf)}/{n} bytes ({buf.hex()})")
        return bytes(buf)

    def _send_raw(self, data, timeout_s=None):
        self.ser.reset_input_buffer()
        self.ser.write(data)
        self.ser.flush()
        timeout = self.timeout_s if timeout_s is None else timeout_s
        deadline = time.monotonic() + timeout
        # Ищем байт-маячок 0xAC (игнорируем возможный ASCII-шум)
        while time.monotonic() < deadline:
            b = self.ser.read(1)
            if b and b[0] == ACK_MAGIC:
                return b
        raise TimeoutError("LP UART ACK magic 0xAC timeout")

    def status(self, ascii_mode=False, timeout_s=None):
        self._send_raw(b"2" if ascii_mode else bytes([CMD_STATUS]), timeout_s)
        payload = self._read_exact(15, timeout_s)
        pkt = bytes([ACK_MAGIC]) + payload
        if pkt[1] != CMD_STATUS:
            raise ValueError(f"Unexpected status code byte: {pkt.hex()}")
        xor = 0
        for b in pkt[:15]:
            xor ^= b
        if xor != pkt[15]:
            raise ValueError(f"Status checksum mismatch: {pkt.hex()}")
        fh = struct.unpack("<HHH", pkt[7:13])
        return {
            "hp_core_active": pkt[2],
            "wakeup_reason": pkt[3],
            "sleep_button_pending": pkt[4],
            "command": pkt[5],
            "fram_pending_drain": pkt[6],
            "fram_msg_count": fh[0],
            "buf_head": fh[1],
            "buf_tail": fh[2],
            "rx_packet_count": struct.unpack("<H", pkt[13:15])[0],
        }

    def diag_ext(self, ascii_mode=False, timeout_s=None):
        self._send_raw(b"4" if ascii_mode else bytes([CMD_DIAG]), timeout_s)
        payload = self._read_exact(50, timeout_s)
        pkt = bytes([ACK_MAGIC]) + payload
        if pkt[1] != CMD_DIAG:
            raise ValueError(f"Unexpected diag code byte: {pkt[:4].hex()}")
        xor = 0
        for b in pkt[:50]:
            xor ^= b
        if xor != pkt[50]:
            raise ValueError(f"Diag checksum mismatch at byte 50")
        words = list(struct.unpack("<12I", pkt[2:50]))
        return {
            "hp_boots": words[0],
            "user_ui_starts": words[1],
            "headless_starts": words[2],
            "headless_sleep_ret": words[3],
            "backlight_calls": words[4],
            "display_power_calls": words[5],
            "lp_recoveries": words[6],
            "last_headless_flags": words[7],
            "wd_snap_cmd": words[8],
            "wd_snap_state_step": words[9],
            "wd_snap_crash": words[10],
            "p4_fail_total": words[11],
            "raw_words": words,
        }

    def _read3_reply_after_magic(self, timeout_s):
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            b = self.ser.read(1)
            if b and b[0] == ACK_MAGIC:
                tail = self._read_exact(2, timeout_s)
                return bytes([ACK_MAGIC]) + tail
        raise TimeoutError("LP UART reply 0xAC timeout")

    def inject_packet(self, raw, timeout_s=8.0):
        """Кредитная инъекция сырого пакета в LP store_packet (код 5 v2), только пока HP спит.
        В полёте не более 12 байт payload (кольцо LP 31 Б): LP шлёт кредит 0x52 перед каждыми 12 байтами, поэтому
        кольцо UART LP физически не может переполниться даже во время LoRa обработки на LP."""
        raw = bytes(raw)
        if not (1 <= len(raw) <= 200):
            raise ValueError(f"inject_packet len must be 1..200, got {len(raw)}")
        self._send_raw(bytes([CMD_INJECT]), timeout_s)
        hdr_tail = self._read_exact(2, timeout_s)
        if hdr_tail[0] != CMD_INJECT:
            raise ValueError(f"Unexpected inject header code: {hdr_tail.hex()}")
        if hdr_tail[1] != CREDIT_BYTE:
            raise RuntimeError(f"Inject refused by LP (HP awake or busy): {hdr_tail.hex()}")

        n = len(raw)
        self.ser.write(bytes([n]))
        self.ser.flush()
        off = 0
        while True:
            b = self._read_exact(1, timeout_s)
            if b[0] == CREDIT_BYTE:
                if off >= n:
                    raise ValueError(f"Unexpected credit after full payload ({off}/{n})")
                chunk = raw[off:off + 12]
                self.ser.write(chunk)
                self.ser.flush()
                off += len(chunk)
            elif b[0] == ACK_MAGIC:
                tail = self._read_exact(2, timeout_s)
                if tail[0] != CMD_INJECT:
                    raise ValueError(f"Unexpected inject final code: {tail.hex()}")
                return tail[1] == 1
            else:
                raise ValueError(f"Unexpected byte in inject stream: {b.hex()} (off={off}/{n})")

    def flush_lp_ram(self, timeout_s=8.0):
        self._send_raw(bytes([CMD_INJECT]), timeout_s)
        hdr_tail = self._read_exact(2, timeout_s)
        if hdr_tail[0] != CMD_INJECT or hdr_tail[1] != CREDIT_BYTE:
            raise RuntimeError(f"Flush refused header: {hdr_tail.hex()}")
        self.ser.write(bytes([0x00]))
        self.ser.flush()
        rep = self._read3_reply_after_magic(timeout_s)
        if rep[1] != CMD_INJECT:
            raise ValueError(f"Unexpected flush reply: {rep.hex()}")
        return rep[2] == 1

    def nc_wake(self, ascii_mode=False, timeout_s=3.0):
        self._send_raw(b"6" if ascii_mode else bytes([CMD_NC_WAKE]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_NC_WAKE:
            raise ValueError(f"Unexpected nc_wake ACK: {code.hex()}")
        return True

    def sd_fault_arm(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_FAULT_ARM]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_FAULT_ARM:
            raise ValueError(f"Unexpected arm ACK: {code.hex()}")
        return True

    def sd_fault_disarm(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_FAULT_DISARM]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_FAULT_DISARM:
            raise ValueError(f"Unexpected disarm ACK: {code.hex()}")
        return True

    def p4_backoff_reset(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_P4_BACKOFF_RESET]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_P4_BACKOFF_RESET:
            raise ValueError(f"Unexpected p4 reset ACK: {code.hex()}")
        return True

    def ping_ok(self):
        st = self.status()
        return st is not None

    def sleep(self, ascii_mode=False, timeout_s=3.0):
        self._send_raw(b"0" if ascii_mode else bytes([CMD_SLEEP]), timeout_s)
        # Читаем 2-й байт кода после магического 0xAC
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_SLEEP:
            raise ValueError(f"Unexpected sleep ACK: {code.hex()}")
        return True

    def wake(self, ascii_mode=False, timeout_s=5.0):
        self._send_raw(b"1" if ascii_mode else bytes([CMD_WAKE]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_WAKE:
            raise ValueError(f"Unexpected wake ACK: {code.hex()}")
        return True

    def buffer_full_wake(self, ascii_mode=False, timeout_s=3.0):
        self._send_raw(b"3" if ascii_mode else bytes([CMD_BFULL]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_BFULL:
            raise ValueError(f"Unexpected bfull ACK: {code.hex()}")
        return True

    def current_reset(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_CURR_RESET]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_CURR_RESET:
            raise ValueError(f"Unexpected current reset ACK: {code.hex()}")
        return True

    def current_all(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_CURR_ALL]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_CURR_ALL:
            raise ValueError(f"Unexpected current all ACK: {code.hex()}")
        return True

    def current_stop(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_CURR_STOP]), timeout_s)
        code = self._read_exact(1, timeout_s)
        if code[0] != CMD_CURR_STOP:
            raise ValueError(f"Unexpected current stop ACK: {code.hex()}")
        return True

    def current_stats(self, timeout_s=3.0):
        self._send_raw(bytes([CMD_CURR_READ]), timeout_s)
        payload = self._read_exact(34, timeout_s)
        pkt = bytes([ACK_MAGIC]) + payload
        if pkt[1] != CMD_CURR_READ:
            raise ValueError(f"Unexpected current read code byte: {pkt[:4].hex()}")
        xor = 0
        for b in pkt[:34]:
            xor ^= b
        if xor != pkt[34]:
            raise ValueError(f"Current stats checksum mismatch: {pkt.hex()}")
        pl = pkt[2:34]
        sum_raw, count, start_ts, first_ts, last_ts, min_raw, max_raw, ext_count, flags, last_psu = struct.unpack(
            "<Q4I3H2B", pl
        )
        mean_ma = (sum_raw * 0.5 / count) if count else None
        span_s = (last_ts - first_ts) if count > 1 else 0
        psu_names = {0: "ACIN", 1: "USB", 2: "BAT"}
        return {
            "count": count,
            "mean_ma": round(mean_ma, 3) if mean_ma is not None else None,
            "min_ma": (min_raw * 0.5) if count else None,
            "max_ma": (max_raw * 0.5) if count else None,
            "sum_raw": sum_raw,
            "min_raw": (min_raw if count else None),
            "max_raw": (max_raw if count else None),
            "span_s": span_s,
            "samples_per_s": round((count - 1) / span_s, 3) if span_s > 0 else None,
            "window_s": (last_ts - start_ts) if count else 0,
            "start_ts": start_ts,
            "first_ts": first_ts,
            "last_ts": last_ts,
            "active": bool(flags & 1),
            "mode": "all" if (flags & 4) else "sleep",
            "last_psu": psu_names.get(last_psu, last_psu),
            "ext_count": ext_count,
        }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=DEFAULT_FTDI)
    ap.add_argument("command", choices=["sleep", "wake", "status", "bfull", "ncwake", "diag", "armfault", "disarmfault",
                                        "currreset", "currall", "currstop", "currread"], nargs="+")
    ap.add_argument("--ascii", action="store_true")
    ap.add_argument("--repeat-status", type=int, default=0)
    args = ap.parse_args()

    c = LpUartDebug(args.port)
    try:
        for cmd in args.command:
            if cmd == "status":
                for i in range(max(1, args.repeat_status)):
                    print(c.status(ascii_mode=args.ascii), flush=True)
                    if i + 1 < args.repeat_status:
                        time.sleep(0.5)
            elif cmd == "sleep":
                print("sleep ACK:", c.sleep(ascii_mode=args.ascii), flush=True)
            elif cmd == "wake":
                print("wake ACK:", c.wake(ascii_mode=args.ascii), flush=True)
            elif cmd == "bfull":
                print("bfull ACK:", c.buffer_full_wake(ascii_mode=args.ascii), flush=True)
            elif cmd == "diag":
                print("diag:", c.diag_ext(ascii_mode=args.ascii), flush=True)
            elif cmd == "ncwake":
                print("ncwake ACK:", c.nc_wake(ascii_mode=args.ascii), flush=True)
            elif cmd == "armfault":
                print("armfault ACK:", c.sd_fault_arm(), flush=True)
            elif cmd == "disarmfault":
                print("disarmfault ACK:", c.sd_fault_disarm(), flush=True)
            elif cmd == "currreset":
                print("currreset ACK:", c.current_reset(), flush=True)
            elif cmd == "currall":
                print("currall ACK:", c.current_all(), flush=True)
            elif cmd == "currstop":
                print("currstop ACK:", c.current_stop(), flush=True)
            elif cmd == "currread":
                print("currread:", c.current_stats(), flush=True)
    finally:
        c.close()


if __name__ == "__main__":
    main()
