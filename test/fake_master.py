"""Fake master server to test the xp_bugfix master check-in (MasterCheckIn.cpp).

Usage: python fake_master.py <mode> [port] [--timeout SECONDS]
  port defaults to 6121.
  With --timeout, the script is a test: it exits with 0 as soon as the server did
  what the mode expects, and with 1 on ANOMALY or when the time is over.
  Without it, it runs until interrupted.

Modes:
  silent        old master that never answers (the server logs "no answer")
                expects: a BMST
  ack           old master that only answers BMSR, never sends BMRQ
                expects: a BMST
  skywing-real  behaves like Skywing's NWNMasterServer on BMST: sends BNXI to the
                sender and to ip:game port, then BMSR. Prints the BNXR received
                (and from which port), which is what lists the server
                expects: a BNXR coming from the game port
  new           NWN2-Server-List master: BMSR + BMRQ(token), then decodes the BMRP
                expects: a valid BMRP (needs MasterExtraMetadata in xp_bugfix.ini)

In xp_bugfix.ini:
    MasterServerHosts = 127.0.0.1:6121
(use the same port as the one given to this script)
The server must be public (GameSpy Enabled = 1 in nwn2player.ini, or -publicserver 1).
Every packet received is decoded, and malformed ones are printed as ANOMALY.
"""
import os
import socket
import struct
import sys
import time

args = sys.argv[1:]
timeout = None
if "--timeout" in args:
    i = args.index("--timeout")
    timeout = float(args[i + 1])
    del args[i:i + 2]

mode = args[0] if len(args) > 0 else "silent"
port = int(args[1]) if len(args) > 1 else 6121

if mode not in ("silent", "ack", "skywing-real", "new"):
    sys.exit(__doc__)

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", port))
print(f"[{mode}] listening on UDP {port}", flush=True)

deadline = None if timeout is None else time.time() + timeout
anomalies = 0

tokens = {}


def str8(buf, i):
    if i >= len(buf):
        raise ValueError("missing string length")
    n = buf[i]
    start = i + 1
    end = start + n
    if end > len(buf):
        raise ValueError("truncated string")
    return buf[start:end].decode("latin1"), end


def anomaly(text):
    global anomalies
    anomalies += 1
    print(f"   ANOMALY: {text}", flush=True)


def success():
    """Called when the server did what the mode expects."""
    if deadline is not None:
        print(f"[{mode}] OK, expected packets received" if anomalies == 0 else f"[{mode}] FAILED, {anomalies} anomaly", flush=True)
        sys.exit(0 if anomalies == 0 else 1)


while True:
    if deadline is not None:
        remaining = deadline - time.time()
        if remaining <= 0:
            print(f"[{mode}] FAILED, timeout without the expected packets", flush=True)
            sys.exit(1)
        s.settimeout(remaining)

    try:
        data, addr = s.recvfrom(2048)
    except socket.timeout:
        continue

    tag = data[:4]
    print(f"<- {addr} {len(data)}B {data[:16].hex()}", flush=True)

    if tag == b"BMST":
        if len(data) != 6:
            anomaly("BMST must be 6 bytes (tag + little-endian port)")
            continue
        dport = struct.unpack("<H", data[4:6])[0]
        print(f"   BMST game port = {dport}", flush=True)

        if mode == "silent":
            print("   -> no answer (silent mode)")
            success()

        if mode == "skywing-real":
            bnxi = b"BNXI" + struct.pack("<H", port)
            s.sendto(bnxi, addr)
            if dport != addr[1]:
                s.sendto(bnxi, (addr[0], dport))
            s.sendto(b"BMSR" + struct.pack("<I", 0x40), addr)
            print(f"   -> BNXI to {addr}" + (f" and {(addr[0], dport)}" if dport != addr[1] else "") + " + BMSR")
        elif mode == "ack":
            s.sendto(b"BMSR" + struct.pack("<I", 0x40), addr)
            success()
        elif mode == "new":
            s.sendto(b"BMSR" + struct.pack("<I", 0x40), addr)
            tokens[addr] = os.urandom(8)
            s.sendto(b"BMRQ" + tokens[addr], addr)
            print(f"   -> BMSR + BMRQ {tokens[addr].hex()}")

    elif tag == b"BMRP":
        if len(data) < 14:
            anomaly("BMRP packet too short")
            continue
        if addr not in tokens or data[4:12] != tokens[addr]:
            anomaly("BMRP with a wrong token")
            continue
        gport = struct.unpack("<H", data[12:14])[0]
        i, pairs = 14, {}
        try:
            while i < len(data):
                k, i = str8(data, i)
                v, i = str8(data, i)
                pairs[k] = v
            print(f"   BMRP OK port={gport} {pairs}")
            if pairs.get("edition") != "1.23":
                anomaly("edition missing or not 1.23")
            success()
        except ValueError as e:
            anomaly(f"malformed key/value pairs ({e})")

    elif tag == b"BNXR":
        if len(data) < 6:
            anomaly("BNXR packet too short")
            continue
        bport = struct.unpack("<H", data[4:6])[0]
        print(f"   BNXR from {addr} (game port {bport}) -> server would be listed")
        if addr[1] != bport:
            anomaly("BNXR must come from the game port")
        success()

    else:
        print("   unknown tag, ignored")
