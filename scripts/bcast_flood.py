#!/usr/bin/env python3
"""bcast_flood — UDP broadcast burst out of one NIC (storm-control test, #221). Usage: bcast_flood.py IFACE SECONDS [PAYLOAD_B]"""
import socket
import sys
import time

iface, secs = sys.argv[1], float(sys.argv[2])
size = int(sys.argv[3]) if len(sys.argv) > 3 else 1000
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, iface.encode())
buf = b"x" * size
n = 0
end = time.monotonic() + secs
while time.monotonic() < end:
    for _ in range(200):
        s.sendto(buf, ("255.255.255.255", 9))
    n += 200
print(f"sent {n} pkts of {size + 42} B in {secs} s = {n * (size + 42) * 8 / secs / 1e6:.1f} Mbit/s")
