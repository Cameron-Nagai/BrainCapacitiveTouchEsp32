#!/usr/bin/env python3
"""Minimal OSC-over-UDP listener for the cores3-eth-test firmware.

Binds 0.0.0.0:9000 and decodes OSC 1.0 messages (padded address string,
type-tag string, and i/f/s arguments). Anything undecodable is dumped as
hex. Python 3 stdlib only.

Usage: python3 tools/osc_listen.py [port]
"""

import socket
import struct
import sys
from datetime import datetime

LISTEN_PORT = 9000


def read_padded_string(data, offset):
    """Read a NUL-terminated, 4-byte-aligned OSC string.

    Returns (text, next_offset) or raises ValueError.
    """
    end = data.find(b"\x00", offset)
    if end < 0:
        raise ValueError("unterminated OSC string")
    text = data[offset:end].decode("ascii", errors="replace")
    # advance past the NUL, rounded up to a multiple of 4
    next_offset = (end + 1 + 3) & ~3
    if next_offset > len(data):
        raise ValueError("string padding overruns packet")
    return text, next_offset


def decode_osc(data):
    """Decode one OSC message. Returns (address, [args]) or raises ValueError."""
    address, offset = read_padded_string(data, 0)
    if not address.startswith("/"):
        raise ValueError("address does not start with /")
    tags, offset = read_padded_string(data, offset)
    if not tags.startswith(","):
        raise ValueError("type tag string does not start with ,")

    args = []
    for tag in tags[1:]:
        if tag == "i":
            (value,) = struct.unpack_from(">i", data, offset)
            offset += 4
        elif tag == "f":
            (value,) = struct.unpack_from(">f", data, offset)
            offset += 4
        elif tag == "s":
            value, offset = read_padded_string(data, offset)
        else:
            raise ValueError("unsupported type tag %r" % tag)
        args.append(value)
    return address, args


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else LISTEN_PORT
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", port))
    print("listening on 0.0.0.0:%d (UDP)" % port, flush=True)

    while True:
        data, (src_ip, src_port) = sock.recvfrom(65535)
        stamp = datetime.now().strftime("%H:%M:%S.%f")[:-3]
        try:
            address, args = decode_osc(data)
            print("%s %s %s %s"
                  % (stamp, src_ip, address,
                     " ".join(str(a) for a in args)), flush=True)
        except ValueError as exc:
            print("%s %s undecodable (%s): %s"
                  % (stamp, src_ip, exc, data.hex()), flush=True)


if __name__ == "__main__":
    main()
