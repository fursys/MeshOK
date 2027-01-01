#!/usr/bin/env python3
"""
MeshCore Filtered Packet Logger — фильтрует и выводит сырые LoRa пакеты.

Возможности:
  - Фильтрация по типу пакета (ADVERT, GRP_TXT, TXT_MSG, ACK, REQ, RESPONSE и др.)
  - Фильтрация по публичному ключу отправителя (--pubkey HEX_PREFIX)
  - Фильтрация по имени отправителя (для ADVERT — извлекается напрямую, для GRP_TXT — после расшифровки)
  - Расшифровка групповых сообщений (GRP_TXT) если известен секрет канала
  - Публичный канал по умолчанию: 8b3387e9c5cdea6ac9e5edbaa115cd72
  - Хештег каналы: sha256("#channel_name")[:16]

Usage:
  # Все ADVERT пакеты
  python3 filtered_logger.py /dev/ttyACM1 --type ADVERT

  # ADVERT от узла с pubkey начинающимся на 0xab12
  python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --pubkey ab12

  # Групповые сообщения публичного канала (с расшифровкой)
  python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --channel public

  # Хештег канал с заданным секретом
  python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --channel-secret 00112233445566778899aabbccddeeff

  # Несколько каналов
  python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT \\
      --channel public \\
      --channel-secret 00112233445566778899aabbccddeeff

  # Фильтр по имени (работает для ADVERT и расшифрованных GRP_TXT)
  python3 filtered_logger.py /dev/ttyACM1 --type ADVERT GRP_TXT --name "MyNode" \\
      --channel public

  # Показать все типы
  python3 filtered_logger.py /dev/ttyACM1
"""

import sys
import time
import struct
import hashlib
import threading
import argparse
import serial

# ---- Companion protocol constants ----
CMD_APP_START            = 0x01
CMD_SET_DEVICE_TIME      = 0x06
CMD_SYNC_NEXT_MESSAGE    = 0x0A

RESP_CODE_OK             = 0x00
RESP_CODE_SELF_INFO      = 0x05
PUSH_CODE_LOG_RX_DATA    = 0x88
PUSH_CODE_MSG_WAITING    = 0x83

# ---- Packet header constants ----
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

PAYLOAD_TYPE_CODES = {v: k for k, v in PAYLOAD_TYPES.items()}

# Advert flags
ADV_LATLON_MASK  = 0x10
ADV_FEATURE1_MASK = 0x20
ADV_FEATURE2_MASK = 0x40
ADV_NAME_MASK     = 0x80

ADV_TYPE_NAMES = {
    0x01: "CHAT",
    0x02: "REPEATER",
    0x03: "ROOM",
    0x04: "SENSOR",
}

# Default public channel secret
PUBLIC_CHANNEL_SECRET = bytes.fromhex("8b3387e9c5cdea6ac9e5edbaa115cd72")

# AES-128
try:
    from Crypto.Cipher import AES
    HAS_CRYPTO = True
except ImportError:
    HAS_CRYPTO = False


def ts():
    return time.strftime("%H:%M:%S")


# ---- AES-128 encrypt/decrypt (pure Python fallback) ----
def _aes_encrypt_block(key: bytes, block: bytes) -> bytes:
    """Encrypt single 16-byte block with AES-128."""
    if HAS_CRYPTO:
        cipher = AES.new(key, AES.MODE_ECB)
        return cipher.encrypt(block)
    else:
        raise RuntimeError("pycryptodome not installed. Run: pip install pycryptodome")


def _aes_decrypt_block(key: bytes, block: bytes) -> bytes:
    """Decrypt single 16-byte block with AES-128."""
    if HAS_CRYPTO:
        cipher = AES.new(key, AES.MODE_ECB)
        return cipher.decrypt(block)
    else:
        raise RuntimeError("pycryptodome not installed. Run: pip install pycryptodome")


def _sha256_hmac(key: bytes, data: bytes) -> bytes:
    """Compute HMAC-SHA256 (simplified, 2-byte truncated as used by MeshCore)."""
    import hmac
    import hashlib
    return hmac.new(key, data, hashlib.sha256).digest()[:2]


def decrypt_grp_txt(secret: bytes, encrypted_data: bytes) -> bytes | None:
    """Decrypt GRP_TXT payload. Returns plaintext or None if MAC check fails.

    Format: [MAC: 2 bytes][ciphertext...]
    """
    if len(encrypted_data) <= 2:
        return None

    mac_received = encrypted_data[:2]
    ciphertext = encrypted_data[2:]

    # Check MAC
    mac_computed = _sha256_hmac(secret, ciphertext)
    if mac_received != mac_computed:
        return None

    # Decrypt (AES-128 ECB, zero-padded)
    plaintext = b''
    for i in range(0, len(ciphertext), 16):
        block = ciphertext[i:i+16]
        if len(block) < 16:
            block = block + b'\x00' * (16 - len(block))
        plaintext += _aes_decrypt_block(secret, block)

    return plaintext


def parse_group_text(plaintext: bytes) -> dict:
    """Parse decrypted GRP_TXT plaintext.

    Format: [timestamp: 4 bytes LE][flags: 1 byte]["SenderName: message text"]
    """
    if len(plaintext) < 6:
        return {"error": "too short"}

    timestamp = struct.unpack_from('<I', plaintext, 0)[0]
    flags = plaintext[4]
    text_data = plaintext[5:]

    # Find null terminator
    null_pos = text_data.find(b'\x00')
    if null_pos >= 0:
        text_data = text_data[:null_pos]

    text_str = text_data.decode('utf-8', errors='replace')

    # Parse "SenderName: message"
    sender = None
    message = text_str
    sep = text_str.find(': ')
    if sep > 0:
        sender = text_str[:sep]
        message = text_str[sep+2:]

    return {
        "timestamp": timestamp,
        "flags": flags,
        "sender": sender,
        "message": message,
        "raw_text": text_str,
    }


# ---- UART frame helpers ----
class CompanionSerial:
    """Wrapper for the MeshCore companion UART framing protocol."""
    def __init__(self, port, baud=115200, timeout=0.1):
        self.ser = serial.Serial(port, baud, timeout=timeout)
        self._rx_state = 0
        self._rx_len = 0
        self._rx_buf = bytearray()
        self._lock = threading.Lock()

    def write_frame(self, payload: bytes):
        n = len(payload)
        hdr = bytes([ord('>'), n & 0xFF, (n >> 8) & 0xFF])
        with self._lock:
            self.ser.write(hdr + payload)

    def read_frame(self) -> bytes | None:
        while True:
            b = self.ser.read(1)
            if not b:
                return None
            c = b[0]
            if self._rx_state == 0:
                if c == ord('<') or c == ord('>'):
                    self._rx_state = 1
            elif self._rx_state == 1:
                self._rx_len = c
                self._rx_state = 2
            elif self._rx_state == 2:
                self._rx_len |= c << 8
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


# ---- Packet parsing ----
def parse_packet_header(raw_data: bytes) -> dict:
    """Parse raw LoRa packet header and return info dict."""
    if len(raw_data) < 1:
        return {"error": "empty"}

    info = {}
    header = raw_data[0]
    info["route_type"] = header & 0x03
    info["payload_type"] = (header >> 2) & 0x0F
    info["payload_ver"] = (header >> 6) & 0x03
    info["route_name"] = ROUTE_TYPES.get(info["route_type"], f"UNKNOWN({info['route_type']})")
    info["payload_name"] = PAYLOAD_TYPES.get(info["payload_type"], f"UNKNOWN(0x{info['payload_type']:02X})")

    offset = 1
    if info["route_type"] in (0x00, 0x03) and len(raw_data) > offset:
        info["transport_code"] = raw_data[offset]
        offset += 1

    if len(raw_data) > offset:
        info["path_len"] = raw_data[offset]
        offset += 1
        if info["path_len"] > 0 and len(raw_data) >= offset + info["path_len"]:
            info["path"] = raw_data[offset:offset + info["path_len"]]
            offset += info["path_len"]
        else:
            info["path"] = None
    else:
        info["path_len"] = 0
        info["path"] = None

    info["payload_offset"] = offset
    info["payload_data"] = raw_data[offset:]

    return info


def extract_advert_name(payload: bytes) -> str | None:
    """Extract node name from ADVERT payload (unencrypted)."""
    app_data_offset = 100
    if len(payload) <= app_data_offset:
        return None

    app_data = payload[app_data_offset:]
    if len(app_data) < 1:
        return None

    flags = app_data[0]
    i = 1
    if flags & ADV_LATLON_MASK:
        i += 8
    if flags & ADV_FEATURE1_MASK:
        i += 2
    if flags & ADV_FEATURE2_MASK:
        i += 2

    name_bytes = app_data[i:]
    if not name_bytes:
        return None

    try:
        name = name_bytes.split(b'\x00')[0].decode('utf-8', errors='replace')
        return name if name else None
    except Exception:
        return None


def extract_advert_type(payload: bytes) -> str | None:
    """Extract advert type from ADVERT payload."""
    if len(payload) <= 100:
        return None
    flags = payload[100]
    adv_type = flags & 0x0F
    return ADV_TYPE_NAMES.get(adv_type, f"UNKNOWN(0x{adv_type:02X})")


# ---- Channel secrets management ----
class ChannelStore:
    """Manages channel secrets for GRP_TXT decryption."""
    def __init__(self):
        # channel_hash (1 byte) -> secret (16 bytes)
        self.secrets = {}

    def add_secret(self, secret: bytes):
        """Add a channel secret and register its hash."""
        if len(secret) != 16:
            print(f"[!] Secret must be 16 bytes, got {len(secret)}")
            return
        ch_hash = hashlib.sha256(secret).digest()[0]
        self.secrets[ch_hash] = secret
        print(f"  [+] Channel hash=0x{ch_hash:02X} registered")

    def add_public(self):
        """Add default public channel."""
        self.secret_hash = hashlib.sha256(PUBLIC_CHANNEL_SECRET).digest()[0]
        self.secrets[self.secret_hash] = PUBLIC_CHANNEL_SECRET
        print(f"  [+] Public channel hash=0x{self.secret_hash:02X} registered")

    def add_hashtag(self, tag: str):
        """Add a hashtag channel like '#test'."""
        if not tag.startswith('#'):
            tag = '#' + tag
        secret = hashlib.sha256(tag.encode('utf-8')).digest()[:16]
        ch_hash = hashlib.sha256(secret).digest()[0]
        self.secrets[ch_hash] = secret
        print(f"  [+] Hashtag channel '{tag}' hash=0x{ch_hash:02X} registered")

    def get_secret(self, ch_hash: int) -> bytes | None:
        return self.secrets.get(ch_hash)


# ---- Filter ----
class PacketFilter:
    def __init__(self, types: list[str] | None = None, name: str | None = None,
                 channel_store: ChannelStore | None = None, pubkey_prefix: bytes | None = None):
        self.payload_types = set()
        if types:
            for t in types:
                t_upper = t.upper()
                if t_upper in PAYLOAD_TYPE_CODES:
                    self.payload_types.add(PAYLOAD_TYPE_CODES[t_upper])
                else:
                    print(f"[!] Warning: unknown payload type '{t}', ignoring")

        self.name_filter = name.lower() if name else None
        self.channels = channel_store or ChannelStore()
        self.pubkey_prefix = pubkey_prefix  # raw bytes prefix to match

    def matches(self, raw_data: bytes) -> tuple[bool, dict]:
        """Check if raw packet matches filter. Returns (match, extra_info)."""
        pkt = parse_packet_header(raw_data)
        if "error" in pkt:
            return False, {}

        extra = {"pkt": pkt}

        # Type filter
        if self.payload_types:
            if pkt["payload_type"] not in self.payload_types:
                return False, extra

        # Pubkey prefix filter (only works for ADVERT — pubkey is at payload[0:32])
        if self.pubkey_prefix:
            payload = pkt.get("payload_data", b'')
            if pkt["payload_name"] == "ADVERT" and len(payload) >= len(self.pubkey_prefix):
                extra["pubkey_prefix_hex"] = payload[:len(self.pubkey_prefix)].hex()
                if not payload.startswith(self.pubkey_prefix):
                    return False, extra
            else:
                # Can't check pubkey for non-ADVERT or too-short packets
                return False, extra

        # ADVERT name filter
        if self.name_filter and pkt["payload_name"] == "ADVERT":
            name = extract_advert_name(raw_data)
            extra["advert_name"] = name
            if name is None or self.name_filter not in name.lower():
                return False, extra

        # GRP_TXT: try to decrypt if we have channel secrets
        if pkt["payload_name"] == "GRP_TXT":
            payload = pkt.get("payload_data", b'')
            if len(payload) >= 3:  # channel_hash(1) + MAC(2) + encrypted
                ch_hash = payload[0]
                secret = self.channels.get_secret(ch_hash)
                extra["channel_hash"] = ch_hash

                if secret:
                    plaintext = decrypt_grp_txt(secret, payload[1:])
                    if plaintext:
                        parsed = parse_group_text(plaintext)
                        extra["decrypted"] = parsed
                        extra["sender"] = parsed.get("sender")

                        # Name filter on decrypted sender
                        if self.name_filter:
                            sender = parsed.get("sender", "")
                            if sender is None or self.name_filter not in sender.lower():
                                return False, extra
                    else:
                        extra["decrypt_failed"] = True
                else:
                    extra["no_secret"] = True

        # For non-ADVERT, non-GRP_TXT packets with name filter: skip
        if self.name_filter and pkt["payload_name"] not in ("ADVERT", "GRP_TXT"):
            return False, extra

        return True, extra


def format_packet_info(pkt: dict, extra: dict, raw_data: bytes) -> str:
    """Format packet info for display."""
    parts = []
    parts.append(f"{pkt['route_name']}")
    parts.append(f"{pkt['payload_name']}")
    parts.append(f"v{pkt['payload_ver']}")

    if pkt["payload_name"] == "ADVERT":
        pubkey_full = raw_data[0:32].hex() if len(raw_data) >= 32 else raw_data[0:].hex()
        pubkey_prefix_hex = extra.get("pubkey_prefix_hex", pubkey_full[:4])
        name = extra.get("advert_name") or extract_advert_name(raw_data)
        adv_type = extract_advert_type(raw_data)
        if name:
            parts.append(f"name='{name}'")
        if adv_type:
            parts.append(f"type={adv_type}")
        parts.append(f"pubkey={pubkey_prefix_hex}...")

    elif pkt["payload_name"] == "GRP_TXT":
        ch_hash = extra.get("channel_hash")
        if ch_hash is not None:
            parts.append(f"ch_hash=0x{ch_hash:02X}")

        decrypted = extra.get("decrypted")
        if decrypted:
            sender = decrypted.get("sender", "?")
            message = decrypted.get("message", "")
            parts.append(f"from='{sender}'")
            # Show message preview
            preview = message[:60] + ("..." if len(message) > 60 else "")
            parts.append(f"msg='{preview}'")
        elif extra.get("no_secret"):
            parts.append("[no channel secret]")
        elif extra.get("decrypt_failed"):
            parts.append("[decrypt failed]")
        else:
            payload = pkt.get("payload_data", b'')
            if payload:
                parts.append(f"encrypted_len={len(payload)-1}")

    else:
        if pkt.get("path_len", 0) > 0:
            parts.append(f"path_len={pkt['path_len']}")
        payload_data = pkt.get("payload_data", b'')
        if payload_data:
            parts.append(f"payload_len={len(payload_data)}")

    return "  ".join(parts)


# ---- Main ----
def main():
    parser = argparse.ArgumentParser(
        description='MeshCore Filtered Raw Packet Logger',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Types: ADVERT, TXT_MSG, GRP_TXT, REQ, RESPONSE, ACK, SENSOR_DATA,
       LOCATION, REMOTE_ADMIN, NEIGHBOR_INFO, ROUTE_REPLY,
       ROUTE_REQUEST, POSITION_REQUEST, POSITION_RESPONSE,
       REPEATER_ADV, RAW_CUSTOM

Channel secrets:
  --channel public          Default public channel
  --channel-secret HEX      16-byte secret in hex
  --hashtag TAG             Hashtag channel like 'test' (for #test)

Examples:
  %(prog)s /dev/ttyACM1 --type ADVERT
  %(prog)s /dev/ttyACM1 --type GRP_TXT --channel public
  %(prog)s /dev/ttyACM1 --type GRP_TXT --hashtag test
  %(prog)s /dev/ttyACM1 --type ADVERT GRP_TXT --name "MyNode" --channel public
  %(prog)s /dev/ttyACM1 --channel public --channel-secret 00112233445566778899aabbccddeeff
        """
    )
    parser.add_argument('port', help='Serial port (e.g. /dev/ttyACM1)')
    parser.add_argument('--type', nargs='+', metavar='TYPE',
                        help='Filter by payload type(s)')
    parser.add_argument('--name', metavar='NAME',
                        help='Filter by sender name (substring match)')
    parser.add_argument('--channel', action='append', metavar='NAME',
                        help='Channel: "public" or hashtag name (without #)')
    parser.add_argument('--channel-secret', action='append', metavar='HEX',
                        help='16-byte channel secret in hex')
    parser.add_argument('--hashtag', action='append', metavar='TAG',
                        help='Hashtag channel name (e.g. "test" for #test)')
    parser.add_argument('--pubkey', metavar='HEX',
                        help='Filter by sender public key prefix (hex, e.g. "ab12" for first 2 bytes)')
    parser.add_argument('--debug', action='store_true',
                        help='Show all frames (debug mode)')
    parser.add_argument('--hex', action='store_true',
                        help='Show full hex dump of packets')
    args = parser.parse_args()

    # Setup channel secrets
    channels = ChannelStore()
    has_channel_config = False

    if args.channel:
        for ch in args.channel:
            if ch.lower() == 'public':
                channels.add_public()
                has_channel_config = True
            else:
                channels.add_hashtag(ch)
                has_channel_config = True

    if args.channel_secret:
        for hex_secret in args.channel_secret:
            try:
                secret = bytes.fromhex(hex_secret)
                channels.add_secret(secret)
                has_channel_config = True
            except ValueError:
                print(f"[!] Invalid hex secret: {hex_secret}")

    if args.hashtag:
        for tag in args.hashtag:
            channels.add_hashtag(tag)
            has_channel_config = True

    # Parse pubkey prefix
    pubkey_prefix = None
    if args.pubkey:
        try:
            pubkey_prefix = bytes.fromhex(args.pubkey)
        except ValueError:
            print(f"[!] Invalid hex pubkey prefix: {args.pubkey}")
            sys.exit(1)

    # Build filter
    pkt_filter = PacketFilter(types=args.type, name=args.name, channel_store=channels, pubkey_prefix=pubkey_prefix)

    port = args.port
    type_desc = ', '.join(args.type) if args.type else 'ALL'
    name_desc = f' name~"{args.name}"' if args.name else ''

    print(f"MeshCore Filtered Packet Logger — port={port}")
    print(f"Фильтр: типы=[{type_desc}]{name_desc}")
    if has_channel_config:
        print(f"Каналы: {len(channels.secrets)} секретов загружено")
    else:
        print("Групповые сообщения НЕ будут расшифрованы (нет секретов каналов)")
    print("Нажмите Ctrl+C для остановки.\n")

    if not HAS_CRYPTO:
        print("[!] pycryptodome не установлен. Расшифровка GRP_TXT невозможна.")
        print("    Установите: pip install pycryptodome\n")

    try:
        conn = CompanionSerial(port, baud=115200, timeout=0.1)
    except Exception as e:
        print(f"ERROR opening {port}: {e}")
        sys.exit(1)

    # Initialize
    print(f"[{ts()}] → Отправка CMD_APP_START...")
    payload = bytes([CMD_APP_START, 0x03]) + b'\x00' * 6 + b'filtered_log\x00'
    conn.write_frame(payload)

    time.sleep(0.3)
    ts_val = int(time.time())
    payload = bytes([CMD_SET_DEVICE_TIME]) + struct.pack('<I', ts_val)
    conn.write_frame(payload)
    print(f"[{ts()}] → Инициализация завершена.\n")

    raw_count = 0
    filtered_count = 0
    other_count = 0
    stop_event = threading.Event()

    def poll_loop():
        nonlocal raw_count, filtered_count, other_count
        while not stop_event.is_set():
            frame = conn.read_frame()
            if frame is None:
                time.sleep(0.05)
                continue

            code = frame[0]

            if args.debug:
                print(f"\n[DEBUG] Frame 0x{code:02X} len={len(frame)} hex={frame.hex()[:80]}")

            if code == PUSH_CODE_LOG_RX_DATA:
                raw_count += 1
                raw_data = frame[3:]

                if len(raw_data) < 1:
                    continue

                snr_x4 = struct.unpack_from('b', frame, 1)[0]
                rssi = struct.unpack_from('b', frame, 2)[0]
                snr = snr_x4 / 4.0

                # Apply filter
                match, extra = pkt_filter.matches(raw_data)
                if not match:
                    continue

                filtered_count += 1
                pkt = extra.get("pkt", parse_packet_header(raw_data))
                info = format_packet_info(pkt, extra, raw_data)

                print(f"[#{filtered_count}] [{ts()}] SNR={snr:+.1f}dB  RSSI={rssi}dBm  |  {info}")

                if args.hex:
                    for i in range(0, len(raw_data), 16):
                        chunk = raw_data[i:i+16]
                        hex_str = ' '.join(f'{b:02x}' for b in chunk)
                        ascii_str = ''.join(chr(b) if 32 <= b < 127 else '.' for b in chunk)
                        print(f"  {i:04x}: {hex_str:<48s} {ascii_str}")

            else:
                other_count += 1
                if args.debug:
                    name_map = {RESP_CODE_OK: "OK", RESP_CODE_SELF_INFO: "SELF_INFO",
                                PUSH_CODE_MSG_WAITING: "MSG_WAITING"}
                    rname = name_map.get(code, f"0x{code:02X}")
                    print(f"  [RESP] {rname}: {frame.hex()[:60]}")

    try:
        poll_loop()
    except KeyboardInterrupt:
        print(f"\n[{ts()}] Остановлено.")
    finally:
        stop_event.set()
        conn.close()
        print(f"\n{'='*60}")
        print(f"Статистика:")
        print(f"  Сырых пакетов всего:  {raw_count}")
        print(f"  После фильтрации:     {filtered_count}")
        print(f"  Других сообщений:     {other_count}")
        print(f"{'='*60}")


if __name__ == '__main__':
    main()
