#!/usr/bin/env python3
"""Генератор бинарных фикстур старых форматов contacts.bin / channels.bin для host-тестов этапа 1.

Смещения заданы вручную по схеме полей (не sizeof структуры компилятора) и соответствуют
32-битному выравниванию RISC-V ESP32-P4:
  mc_contact_t (92 B): pub_key_prefix@0, pub_key@6, name@38, type@70, flags@71, path_len@72,
                       last_snr@73, last_seen@76, total_msgs@80, unread_count@82,
                       last_read_msg_index@84, has_location@88.
  mc_channel_t (112 B): index@0, name@1, psk@33, psk_len@65, hash@66, total_msgs@68,
                        unread_count@70, last_read_msg_index@72, scope@76, retention_sec@108.
"""
import os
import struct

OUT = os.path.join(os.path.dirname(__file__), "..", "tests", "host", "fixtures")
os.makedirs(OUT, exist_ok=True)


def make_contact_rec(rec_size, i):
    buf = bytearray(rec_size)
    prefix = bytes([(i * 7 + 1) & 0xFF for _ in range(6)])
    pub = bytes([(i + k) & 0xFF for k in range(32)])
    buf[0:6] = prefix
    buf[6:38] = pub
    name = f"Node{i}".encode()
    buf[38:38 + len(name)] = name
    buf[70] = 1  # MC_CONTACT_CHAT
    buf[71] = 1 if i % 2 else 0
    struct.pack_into("<b", buf, 72, i % 4)
    struct.pack_into("<b", buf, 73, -i)
    struct.pack_into("<I", buf, 76, 1700000000 + i * 60)
    struct.pack_into("<H", buf, 80, 10 + i)
    struct.pack_into("<H", buf, 82, i % 5)
    if rec_size >= 88:
        struct.pack_into("<I", buf, 84, 5 + i)
    if rec_size >= 89:
        buf[88] = i % 2
    return bytes(buf)


def write_contacts(name, rec_size, count):
    raw = struct.pack("<Ii", rec_size, count) + b"".join(
        make_contact_rec(rec_size, i) for i in range(count)
    )
    with open(os.path.join(OUT, name), "wb") as f:
        f.write(raw)


def make_channel_rec(rec_size, i):
    buf = bytearray(rec_size)
    buf[0] = i
    name = f"Chan{i}".encode()
    buf[1:1 + len(name)] = name
    psk = bytes([(0xA0 + i + k) & 0xFF for k in range(16)])
    buf[33:33 + 16] = psk
    buf[65] = 16
    buf[66] = (0x20 + i) & 0xFF
    struct.pack_into("<H", buf, 68, 20 + i)
    struct.pack_into("<H", buf, 70, 2 + i)
    if rec_size >= 76:
        struct.pack_into("<I", buf, 72, 15 + i)
    if rec_size >= 108:
        scope = f"#reg{i}".encode()
        buf[76:76 + len(scope)] = scope
    if rec_size >= 112:
        struct.pack_into("<I", buf, 108, 3600 * (i + 1))
    return bytes(buf)


def write_channels(name, rec_size, count):
    raw = struct.pack("<i", count) + b"".join(
        make_channel_rec(rec_size, i) for i in range(count)
    )
    with open(os.path.join(OUT, name), "wb") as f:
        f.write(raw)


write_contacts("contacts_rec84_v0.bin", 84, 7)
write_contacts("contacts_rec88_v1.bin", 88, 5)
write_contacts("contacts_rec92_current.bin", 92, 6)
with open(os.path.join(OUT, "contacts_rec12_bad.bin"), "wb") as f:
    f.write(struct.pack("<Ii", 12, 3) + b"\x11" * 36)

write_channels("channels_rec72_v0.bin", 72, 4)
write_channels("channels_rec76_v1.bin", 76, 3)
write_channels("channels_rec108_v2.bin", 108, 3)
write_channels("channels_rec112_current.bin", 112, 2)

print("fixtures written to", os.path.abspath(OUT))
