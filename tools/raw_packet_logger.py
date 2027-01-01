#!/usr/bin/env python3
"""
MeshCore Raw Packet Logger — слушает сырые LoRa пакеты с устройства через Companion USB.

Устройство отправляет PUSH_CODE_LOG_RX_DATA (0x88) при получении каждого пакета:
  [0x88][snr_x4][rssi][raw_packet...]

SNR хранится как int8_t * 4 (для точности 0.25 dB).
RSSI — int8_t в dBm.

Usage:
  python3 raw_packet_logger.py /dev/ttyACM1
"""

import sys
import time
import struct
import threading
import serial

# ---- Companion protocol constants ----
CMD_APP_START            = 0x01
CMD_SET_DEVICE_TIME      = 0x06
CMD_SYNC_NEXT_MESSAGE    = 0x0A

RESP_CODE_OK             = 0x00
RESP_CODE_SELF_INFO      = 0x05
PUSH_CODE_LOG_RX_DATA    = 0x88
PUSH_CODE_MSG_WAITING    = 0x83

RESP_NAMES = {
    RESP_CODE_OK:        "OK",
    RESP_CODE_SELF_INFO: "SELF_INFO",
    PUSH_CODE_LOG_RX_DATA: "RAW_PACKET",
    PUSH_CODE_MSG_WAITING: "MSG_WAITING",
}

# ---- Packet route / payload type constants ----
ROUTE_TYPES = {
    0x00: "TRANS_FLOOD",
    0x01: "FLOOD",
    0x02: "DIRECT",
    0x03: "TRANS_DIRECT",
}

PAYLOAD_TYPES = {
    0x00: "REQ",
    0x01: "RESPONSE",
    0x02: "TXT_MSG",
    0x03: "ACK",
    0x04: "ADVERT",
    0x05: "GRP_TXT",
    0x06: "SENSOR_DATA",
    0x07: "LOCATION",
    0x08: "REMOTE_ADMIN",
    0x09: "NEIGHBOR_INFO",
    0x0A: "ROUTE_REPLY",
    0x0B: "ROUTE_REQUEST",
    0x0C: "POSITION_REQUEST",
    0x0D: "POSITION_RESPONSE",
    0x0E: "REPEATER_ADV",
    0x0F: "RAW_CUSTOM",
}


def ts():
    return time.strftime("%H:%M:%S")


# ---- UART frame helpers ----
class CompanionSerial:
    """Wrapper for the MeshCore companion UART framing protocol.

    TX (PC→device): ['>'][len_lsb][len_msb][payload...]
    RX (device→PC): ['<'][len_lsb][len_msb][payload...]
    """
    def __init__(self, port, baud=115200, timeout=0.1):
        self.ser = serial.Serial(port, baud, timeout=timeout)
        self._rx_state = 0   # 0=idle, 1=hdr, 2=len1, 3=data
        self._rx_len = 0
        self._rx_buf = bytearray()
        self._lock = threading.Lock()

    def write_frame(self, payload: bytes):
        n = len(payload)
        hdr = bytes([ord('>'), n & 0xFF, (n >> 8) & 0xFF])
        with self._lock:
            self.ser.write(hdr + payload)

    def read_frame(self) -> bytes | None:
        """Non-blocking: returns next complete frame or None."""
        while True:
            b = self.ser.read(1)
            if not b:
                return None
            c = b[0]
            if self._rx_state == 0:
                # Accept both '<' and '>' as frame delimiters
                if c == ord('<') or c == ord('>'):
                    self._rx_state = 1
            elif self._rx_state == 1:
                self._rx_len = c          # LSB
                self._rx_state = 2
            elif self._rx_state == 2:
                self._rx_len |= c << 8    # MSB
                self._rx_buf = bytearray()
                self._rx_state = 3 if self._rx_len > 0 else 0
            else:
                self._rx_buf.append(c)
                if len(self._rx_buf) >= self._rx_len:
                    frame = bytes(self._rx_buf[:self._rx_len])
                    self._rx_state = 0
                    return frame

    def close(self):
        self.ser.close()


def parse_raw_packet(raw_data: bytes) -> str:
    """Parse raw LoRa packet header and return a human-readable description."""
    if len(raw_data) < 1:
        return "(empty packet)"

    header = raw_data[0]
    route_type = header & 0x03
    payload_type = (header >> 2) & 0x0F
    payload_ver = (header >> 6) & 0x03

    route_name = ROUTE_TYPES.get(route_type, f"UNKNOWN({route_type})")
    payload_name = PAYLOAD_TYPES.get(payload_type, f"UNKNOWN(0x{payload_type:02X})")

    result = f"route={route_name} payload={payload_name}(v{payload_ver})"

    offset = 1
    # Check if transport codes are present (for TRANSPORT_FLOOD and TRANSPORT_DIRECT)
    if route_type in (0x00, 0x03) and len(raw_data) > offset:
        result += f" transport_code=0x{raw_data[offset]:02X}"
        offset += 1

    # Path length + path
    if len(raw_data) > offset:
        path_len = raw_data[offset]
        offset += 1
        if path_len > 0 and len(raw_data) >= offset + path_len:
            path_hex = raw_data[offset:offset+path_len].hex()
            result += f" path_len={path_len} path={path_hex[:32]}{'...' if path_len > 16 else ''}"
            offset += path_len
        else:
            result += f" path_len={path_len} [truncated]"
    else:
        result += " [no path info]"

    # Remaining payload
    payload_remaining = raw_data[offset:]
    if payload_remaining:
        result += f" payload_len={len(payload_remaining)} payload={payload_remaining.hex()[:48]}{'...' if len(payload_remaining) > 24 else ''}"

    return result


def handle_raw_packet(frame: bytes):
    """Handle PUSH_CODE_LOG_RX_DATA frame."""
    # Format: [0x88][snr_x4][rssi][raw_packet...]
    if len(frame) < 3:
        print(f"  [!] Truncated RAW frame ({len(frame)} bytes): {frame.hex()}")
        return

    snr_x4 = struct.unpack_from('b', frame, 1)[0]  # signed int8
    rssi = struct.unpack_from('b', frame, 2)[0]    # signed int8
    snr = snr_x4 / 4.0
    raw_data = frame[3:]

    pkt_desc = parse_raw_packet(raw_data)

    print(f"  SNR={snr:+.1f} dB  RSSI={rssi} dBm  |  {pkt_desc}")


def handle_response(frame: bytes):
    """Handle non-RAW companion responses."""
    if not frame:
        return "(empty)"
    code = frame[0]
    name = RESP_NAMES.get(code, f"0x{code:02X}")

    if code == RESP_CODE_SELF_INFO and len(frame) >= 3:
        tx_power = frame[2] if len(frame) > 2 else '?'
        node_name = frame[min(len(frame)-1, 44):].decode('utf-8', errors='replace').rstrip('\x00')
        return f"  {name}: tx_power={tx_power}dBm name='{node_name}'"

    elif code == PUSH_CODE_MSG_WAITING:
        return f"  {name}: messages queued"

    else:
        return f"  {name}: {frame.hex()}"


def main():
    if len(sys.argv) < 2:
        print("Usage: python3 raw_packet_logger.py <serial_port>")
        print("Example: python3 raw_packet_logger.py /dev/ttyACM1")
        sys.exit(1)

    port = sys.argv[1]
    debug = '--debug' in sys.argv

    print(f"MeshCore Raw Packet Logger — port={port}")
    if debug:
        print("Режим отладки: вывод всех входящих фреймов")
    print("Ожидание сырых пакетов от устройства...")
    print("Нажмите Ctrl+C для остановки.\n")

    try:
        conn = CompanionSerial(port, baud=115200, timeout=0.1)
    except Exception as e:
        print(f"ERROR opening {port}: {e}")
        sys.exit(1)

    # Initialize connection
    print(f"[{ts()}] → Отправка CMD_APP_START...")
    payload = bytes([CMD_APP_START, 0x03]) + b'\x00' * 6 + b'raw_logger\x00'
    conn.write_frame(payload)

    # Set device time
    time.sleep(0.3)
    ts_val = int(time.time())
    payload = bytes([CMD_SET_DEVICE_TIME]) + struct.pack('<I', ts_val)
    conn.write_frame(payload)
    print(f"[{ts()}] → Время устройства установлено.")

    raw_count = 0
    other_count = 0
    stop_event = threading.Event()

    def poll_loop():
        nonlocal raw_count, other_count
        while not stop_event.is_set():
            frame = conn.read_frame()
            if frame is None:
                time.sleep(0.05)
                continue

            code = frame[0]
            
            if debug:
                print(f"\n[DEBUG] Frame code=0x{code:02X} len={len(frame)} hex={frame.hex()}")

            if code == PUSH_CODE_LOG_RX_DATA:
                raw_count += 1
                print(f"\n[#{raw_count}] [{ts()}] ← RAW PACKET ({len(frame)-3} bytes)")
                handle_raw_packet(frame)
            else:
                other_count += 1
                desc = handle_response(frame)
                print(f"[{ts()}] ← {desc}")

                # Auto-sync messages if waiting
                if code == PUSH_CODE_MSG_WAITING:
                    conn.write_frame(bytes([CMD_SYNC_NEXT_MESSAGE]))

    try:
        poll_loop()
    except KeyboardInterrupt:
        print(f"\n[{ts()}] Остановлено.")
    finally:
        stop_event.set()
        conn.close()
        print(f"\nСтатистика: сырых пакетов={raw_count}, других сообщений={other_count}")


if __name__ == '__main__':
    main()
