#!/usr/bin/env python3
"""ssh ProxyCommand: TCP connect to host:port pinned to one NIC (SO_BINDTODEVICE), then pipe stdin/stdout.
Usage (via lx.py): US48_SSH_NIC=enp5s0 -> ProxyCommand "ssh_via_nic.py <nic> %h %p". Used when the default-route NIC's link to the board is down (#197)."""
import os
import selectors
import socket
import sys

from _cli import help_guard

help_guard(__doc__)
nic, host, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, nic.encode())
s.settimeout(8)  # = ssh ConnectTimeout in lx.py
s.connect((host, port))
s.settimeout(None)
sel = selectors.DefaultSelector()
sel.register(s, selectors.EVENT_READ, "net")
sel.register(sys.stdin.buffer.fileno(), selectors.EVENT_READ, "in")
while True:
    for k, _ in sel.select():
        if k.data == "net":
            d = s.recv(65536)
            if not d:
                sys.exit(0)
            os.write(1, d)
        else:
            d = os.read(0, 65536)
            if not d:
                sys.exit(0)
            s.sendall(d)
