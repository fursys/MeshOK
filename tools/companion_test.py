#!/usr/bin/env python3
"""
MeshCore companion radio test tool.

Usage:
  python3 companion_test.py [--port /dev/ttyACM1] [--monitor-esp /dev/ttyACM0]
  
  --port        Companion radio USB serial port (default /dev/ttyACM1)
  --monitor-esp Also read and print ESP32-P4 serial log (default /dev/ttyACM0)
  --send-advert Make the companion send its own ADVERT flood
  --send-msg CH TEXT  Send TEXT to channel index CH (0=public)
"""

import sys
import time
import struct
import threading
import argparse
import serial

# ---- Companion protocol constants ----
CMD_APP_START                = 0x01
CMD_SEND_TXT_MSG             = 0x02
CMD_SEND_CHANNEL_TXT_MSG     = 0x03
CMD_GET_CONTACTS             = 0x04
CMD_SET_DEVICE_TIME          = 0x06
CMD_SEND_SELF_ADVERT         = 0x07
CMD_SYNC_NEXT_MESSAGE        = 0x0A

RESP_CODE_OK                 = 0x00
RESP_CODE_ERR                = 0x01
RESP_CODE_SELF_INFO          = 0x05
RESP_CODE_SENT               = 0x06
RESP_CODE_CONTACT_MSG_RECV   = 0x07
RESP_CODE_CHANNEL_MSG_RECV   = 0x08
RESP_CODE_NO_MORE_MESSAGES   = 0x0A
RESP_CODE_CONTACT_MSG_RECV_V3= 0x10
RESP_CODE_CHANNEL_MSG_RECV_V3= 0x11

PUSH_CODE_ADVERT             = 0x80
PUSH_CODE_PATH_UPDATED       = 0x81
PUSH_CODE_SEND_CONFIRMED     = 0x82
PUSH_CODE_MSG_WAITING        = 0x83
PUSH_CODE_LOGIN_SUCCESS      = 0x85
PUSH_CODE_LOG_RX_DATA        = 0x88
PUSH_CODE_NEW_ADVERT         = 0x8A

RESP_NAMES = {
    RESP_CODE_OK:                  "OK",
    RESP_CODE_ERR:                 "ERROR",
    RESP_CODE_SELF_INFO:           "SELF_INFO",
    RESP_CODE_SENT:                "SENT",
    RESP_CODE_CONTACT_MSG_RECV:    "CONTACT_MSG",
    RESP_CODE_CHANNEL_MSG_RECV:    "CHANNEL_MSG",
    RESP_CODE_NO_MORE_MESSAGES:    "NO_MORE_MSGS",
    RESP_CODE_CONTACT_MSG_RECV_V3: "CONTACT_MSG_V3",
    RESP_CODE_CHANNEL_MSG_RECV_V3: "CHANNEL_MSG_V3",
    PUSH_CODE_ADVERT:              "PUSH:ADVERT(known)",
    PUSH_CODE_PATH_UPDATED:        "PUSH:PATH_UPDATED",
    PUSH_CODE_SEND_CONFIRMED:      "PUSH:SEND_CONFIRMED",
    PUSH_CODE_MSG_WAITING:         "PUSH:MSG_WAITING",
    PUSH_CODE_LOGIN_SUCCESS:       "PUSH:LOGIN_OK",
    PUSH_CODE_LOG_RX_DATA:         "PUSH:LOG_RX",
    PUSH_CODE_NEW_ADVERT:          "PUSH:NEW_ADVERT",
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
        self._rx_state = 0   # 0=idle,1=hdr,2=len1,3=data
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
                if c == ord('<'):
                    self._rx_state = 1
            elif self._rx_state == 1:
                self._rx_len = c         # LSB
                self._rx_state = 2
            elif self._rx_state == 2:
                self._rx_len |= c << 8   # MSB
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


def send_app_start(conn):
    """CMD_APP_START: [cmd=1][ver=3][0x00 * 7][app_name]"""
    payload = bytes([CMD_APP_START, 0x03]) + b'\x00' * 6 + b'mc_test\x00'
    conn.write_frame(payload)

def send_set_time(conn):
    """CMD_SET_DEVICE_TIME: [cmd][ts_le4]"""
    ts_val = int(time.time())
    payload = bytes([CMD_SET_DEVICE_TIME]) + struct.pack('<I', ts_val)
    conn.write_frame(payload)

def send_self_advert(conn, flood=True):
    """CMD_SEND_SELF_ADVERT: [cmd][flood=1]"""
    payload = bytes([CMD_SEND_SELF_ADVERT, 1 if flood else 0])
    conn.write_frame(payload)

def send_channel_msg(conn, channel_idx, text):
    """CMD_SEND_CHANNEL_TXT_MSG: [cmd][txt_type=0][chan_idx][ts_le4][text]"""
    ts_val = int(time.time())
    payload = (bytes([CMD_SEND_CHANNEL_TXT_MSG, 0x00, channel_idx]) +
               struct.pack('<I', ts_val) +
               text.encode('utf-8'))
    conn.write_frame(payload)

def sync_next_message(conn):
    """CMD_SYNC_NEXT_MESSAGE: [cmd]"""
    conn.write_frame(bytes([CMD_SYNC_NEXT_MESSAGE]))


def decode_frame(frame: bytes) -> str:
    if not frame:
        return "(empty)"
    code = frame[0]
    name = RESP_NAMES.get(code, f"0x{code:02X}")
    
    if code == RESP_CODE_SELF_INFO and len(frame) >= 3:
        # [code][adv_type][tx_power][max_power][pub_key:32][lat:4][lon:4]...[name]
        tx_power = frame[2] if len(frame) > 2 else '?'
        name_start = 11 + 32  # after pub_key(32) + lat(4) + lon(4) + some fields
        pub_key = frame[4:36].hex() if len(frame) >= 36 else '?'
        node_name = frame[min(len(frame)-1, 44):].decode('utf-8', errors='replace').rstrip('\x00')
        return f"{name}: pub_key_prefix={pub_key[:12]}... tx_power={tx_power}dBm name='{node_name}'"
    
    elif code in (PUSH_CODE_NEW_ADVERT, PUSH_CODE_ADVERT) and len(frame) >= 33:
        pub_key_hex = frame[1:7].hex()
        # Try to extract name if present
        extra = frame[33:].decode('utf-8', errors='replace').rstrip('\x00') if len(frame) > 33 else ''
        return f"{name}: pub_key={pub_key_hex}... name='{extra}'"
    
    elif code == PUSH_CODE_MSG_WAITING:
        return f"{name}: messages queued, sending CMD_SYNC_NEXT_MESSAGE"
    
    elif code == PUSH_CODE_SEND_CONFIRMED and len(frame) >= 9:
        trip_ms = struct.unpack_from('<I', frame, 5)[0]
        return f"{name}: ack confirmed, trip={trip_ms}ms"
    
    elif code == RESP_CODE_SENT:
        sent_ok = len(frame) > 1 and frame[1] == 0
        return f"{name}: {'success' if sent_ok else 'FAILED'}"
    
    elif code in (RESP_CODE_CHANNEL_MSG_RECV, RESP_CODE_CHANNEL_MSG_RECV_V3):
        if code == RESP_CODE_CHANNEL_MSG_RECV_V3 and len(frame) >= 5:
            snr = struct.unpack_from('b', frame, 1)[0] / 4.0
            text = frame[5:].decode('utf-8', errors='replace').rstrip('\x00')
            return f"{name}: snr={snr:.1f}dB text='{text}'"
        else:
            text = frame[1:].decode('utf-8', errors='replace').rstrip('\x00')
            return f"{name}: text='{text}'"
    
    elif code in (RESP_CODE_CONTACT_MSG_RECV, RESP_CODE_CONTACT_MSG_RECV_V3):
        if code == RESP_CODE_CONTACT_MSG_RECV_V3 and len(frame) >= 20:
            snr = struct.unpack_from('b', frame, 1)[0] / 4.0
            sender = frame[4:10].hex()
            text = frame[20:].decode('utf-8', errors='replace').rstrip('\x00')
            return f"{name}: from={sender} snr={snr:.1f}dB text='{text}'"
        elif len(frame) >= 13:
            sender = frame[1:7].hex()
            text = frame[13:].decode('utf-8', errors='replace').rstrip('\x00')
            return f"{name}: from={sender} text='{text}'"
    
    # Fallback: hex dump
    return f"{name}: {frame.hex()}"


def monitor_companion(conn, send_advert, send_msg_args, stop_event):
    """Background thread: poll companion for frames and print them."""
    initialized = False
    msgs_pending = False
    app_started = False
    advert_sent = False
    msg_sent = False

    print(f"[{ts()}] Connecting to companion radio...")

    while not stop_event.is_set():
        frame = conn.read_frame()
        
        if frame is not None:
            decoded = decode_frame(frame)
            code = frame[0] if frame else -1
            print(f"[{ts()}] COMPANION ← {decoded}")
            
            # After app start response, set time
            if code == RESP_CODE_SELF_INFO and not app_started:
                app_started = True
                print(f"[{ts()}] → Setting device time...")
                send_set_time(conn)
            
            if code == RESP_CODE_OK and not app_started:
                app_started = True
        
        if not initialized:
            initialized = True
            print(f"[{ts()}] → Sending CMD_APP_START...")
            send_app_start(conn)
            time.sleep(0.5)

        elif app_started and send_advert and not advert_sent:
            advert_sent = True
            print(f"[{ts()}] → Sending SELF_ADVERT from companion...")
            send_self_advert(conn, flood=True)

        elif app_started and send_msg_args and not msg_sent:
            msg_sent = True
            ch, text = send_msg_args
            print(f"[{ts()}] → Sending channel message to ch={ch}: '{text}'")
            send_channel_msg(conn, ch, text)

        # Poll for messages when MSG_WAITING received
        if frame is not None and frame[0] == PUSH_CODE_MSG_WAITING:
            print(f"[{ts()}] → Syncing next message...")
            sync_next_message(conn)
        
        if frame is None:
            time.sleep(0.05)


def monitor_esp(port, stop_event):
    """Background thread: read ESP32-P4 serial log."""
    try:
        s = serial.Serial(port, 115200, timeout=0.1)
        buf = b''
        while not stop_event.is_set():
            data = s.read(256)
            if data:
                buf += data
                while b'\n' in buf:
                    line, buf = buf.split(b'\n', 1)
                    txt = line.decode('utf-8', errors='replace').rstrip('\r')
                    if txt:
                        print(f"[{ts()}] ESP32-P4: {txt}")
        s.close()
    except Exception as e:
        print(f"[{ts()}] ESP32-P4 monitor error: {e}")


def main():
    parser = argparse.ArgumentParser(description='MeshCore companion radio test tool')
    parser.add_argument('--port', default='/dev/ttyACM1', help='Companion radio port')
    parser.add_argument('--monitor-esp', default='/dev/ttyACM0', metavar='PORT',
                        help='Also monitor ESP32-P4 serial log')
    parser.add_argument('--send-advert', action='store_true',
                        help='Make companion send its own ADVERT flood')
    parser.add_argument('--send-msg', nargs=2, metavar=('CHANNEL_IDX', 'TEXT'),
                        help='Send TEXT to channel index (0=public)')
    args = parser.parse_args()

    send_msg_args = None
    if args.send_msg:
        send_msg_args = (int(args.send_msg[0]), args.send_msg[1])

    stop_event = threading.Event()

    print(f"MeshCore companion test — port={args.port}")
    print("Press Ctrl+C to stop.\n")

    try:
        conn = CompanionSerial(args.port, baud=115200, timeout=0.1)
    except Exception as e:
        print(f"ERROR opening {args.port}: {e}")
        sys.exit(1)

    threads = []

    # ESP32-P4 monitor thread
    if args.monitor_esp:
        t = threading.Thread(target=monitor_esp, args=(args.monitor_esp, stop_event), daemon=True)
        t.start()
        threads.append(t)

    # Companion monitor (main loop in thread so we can handle Ctrl+C)
    t = threading.Thread(
        target=monitor_companion,
        args=(conn, args.send_advert, send_msg_args, stop_event),
        daemon=True
    )
    t.start()
    threads.append(t)

    try:
        while True:
            time.sleep(0.1)
    except KeyboardInterrupt:
        print("\n[Stopped]")
    finally:
        stop_event.set()
        conn.close()


if __name__ == '__main__':
    main()
