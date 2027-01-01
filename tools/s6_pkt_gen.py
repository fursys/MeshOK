#!/usr/bin/env python3
"""Компилятор и обёртка стендового генератора пакетов s6gate (продакшен mc_protocol.c + OpenSSL)."""
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CACHE_DIR = ROOT / "build/tools"
BIN_PATH = CACHE_DIR / "gen_s6_packets"

ED_DIR = ROOT / "components/ed25519"


def _build_generator():
    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    srcs = [
        str(ROOT / "tools/gen_s6_packets.c"),
        str(ROOT / "main/meshcore/mc_protocol.c"),
        str(ROOT / "tests/host/mc_host_crypto.c"),
        str(ROOT / "main/mc_ring_proto.c"),
    ]
    for name in ["add_scalar.c", "fe.c", "ge.c", "key_exchange.c", "keypair.c", "sc.c", "sha512.c", "sign.c", "verify.c"]:
        srcs.append(str(ED_DIR / name))
    cmd = [
        "gcc", "-O2", "-Wall", "-std=gnu11",
        "-I", str(ROOT / "main"),
        "-I", str(ROOT / "main/include"),
        "-I", str(ROOT / "main/meshcore"),
        "-I", str(ROOT / "tests/host"),
        "-I", str(ROOT / "tests/host/fixtures"),
        "-I", str(ED_DIR),
        *srcs, "-lcrypto", "-o", str(BIN_PATH),
    ]
    subprocess.check_call(cmd)


def generate_packets(count, prefix="S6G ", seq_start=0, body_len=120, ts_base=1780000000, out_file=None):
    """Возвращает (packets_list_of_bytes, summary_dict)."""
    if not BIN_PATH.exists():
        _build_generator()
    if out_file is None:
        CACHE_DIR.mkdir(parents=True, exist_ok=True)
        out_file = CACHE_DIR / f"s6_gen_{seq_start}_{count}.bin"
    out_file = Path(out_file)
    proc = subprocess.run(
        [str(BIN_PATH), str(count), str(seq_start), prefix, str(body_len), str(out_file), str(ts_base)],
        check=True, capture_output=True, text=True,
    )
    summary = json.loads(proc.stdout.strip())
    blob = out_file.read_bytes()
    out_file.unlink(missing_ok=True)
    packets = []
    i = 0
    while i < len(blob):
        ln = blob[i]
        i += 1
        packets.append(blob[i:i + ln])
        i += ln
    if len(packets) != summary["count"]:
        raise RuntimeError(f"Generated count mismatch: {len(packets)} != {summary['count']}")
    return packets, summary


if __name__ == "__main__":
    pkts, summ = generate_packets(10, body_len=120)
    print("summary:", summ, "first len:", len(pkts[0]), "pkts ok:", all(0 < len(p) <= 200 for p in pkts))
