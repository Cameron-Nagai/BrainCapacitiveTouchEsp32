import argparse
import hashlib
import pathlib
import socket
import struct
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent
DEFAULT_KEY = pathlib.Path.home() / ".local/share/brain-burning-man/firmware-signing.pem"


def osc_packet(target, command, value=None):
    def string(text):
        raw = text.encode("ascii") + b"\0"
        return raw + b"\0" * (-len(raw) % 4)
    if command == "recalibrate":
        if value is not None:
            raise ValueError("recalibrate takes no value")
        return string(f"/crt/{target}/{command}") + string(",")
    low, high = (1, 32) if command == "sensitivity" else (0, 5000)
    if value is None or not low <= value <= high:
        raise ValueError(f"{command} needs an integer in {low}..{high}")
    return string(f"/crt/{target}/{command}") + string(",i") + struct.pack("!i", value)


def receive(sock, count):
    data = bytearray()
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise RuntimeError("board disconnected")
        data.extend(chunk)
    return bytes(data)


def response(sock):
    result = bytearray()
    while len(result) < 128:
        result.extend(receive(sock, 1))
        if result.endswith(b"\n"):
            return result.decode("ascii").strip()
    raise RuntimeError("invalid board response")


def upload(node, host, key, pio):
    env = f"node{node}_cap"
    subprocess.run([str(pio), "run", "-e", env], cwd=ROOT, check=True)
    image = (ROOT / ".pio/build" / env / "firmware.bin").read_bytes()
    with socket.create_connection((host, 9002), timeout=15) as sock:
        hello = receive(sock, 38)
        if hello[:6] != b"BBU1" + bytes([node, 1]):
            raise RuntimeError("wrong board identity or firmware variant")
        manifest = (hello[:6] + struct.pack("!I", len(image)) +
                    hashlib.sha256(image).digest() + hello[6:])
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "manifest"
            signature = pathlib.Path(directory) / "signature"
            source.write_bytes(manifest)
            subprocess.run(["openssl", "dgst", "-sha256", "-sign", str(key),
                            "-out", str(signature), str(source)], check=True)
            signed = signature.read_bytes()
        if len(signed) != 256:
            raise RuntimeError("requires the provisioned 2048-bit RSA signing key")
        sock.sendall(manifest + signed)
        ready = response(sock)
        if ready != "READY":
            raise RuntimeError(ready)
        sock.sendall(image)
        result = response(sock)
        if result != "OK rebooting":
            raise RuntimeError(result)
        print(f"Node {node}: verified image installed; reboot requested.")


def main():
    parser = argparse.ArgumentParser(description="CAP1203 board Ethernet control")
    sub = parser.add_subparsers(dest="action", required=True)
    ota = sub.add_parser("upload", help="build, sign and upload one or all boards")
    ota.add_argument("--node", choices=["all"] + list("123456"), required=True)
    ota.add_argument("--host", help="actual board IP; only for a single node")
    ota.add_argument("--key", type=pathlib.Path, default=DEFAULT_KEY)
    ota.add_argument("--pio", type=pathlib.Path,
                     default=pathlib.Path.home() / ".platformio/penv/bin/pio")
    osc = sub.add_parser("osc", help="send a single OSC message on UDP 9001")
    osc.add_argument("--node", choices=["all"] + list("123456"), required=True)
    osc.add_argument("--host", help="board IP or subnet broadcast address (default 192.168.0.20N)")
    osc.add_argument("command", choices=["sensitivity", "release_hold", "recalibrate"])
    osc.add_argument("value", type=int, nargs="?")
    args = parser.parse_args()
    if args.action == "upload":
        if args.node == "all" and args.host:
            parser.error("--host requires a single node")
        nodes = range(1, 7) if args.node == "all" else [int(args.node)]
        for node in nodes:
            upload(node, args.host or f"192.168.0.{200 + node}", args.key, args.pio)
    else:
        try:
            packet = osc_packet(args.node, args.command, args.value)
        except ValueError as error:
            parser.error(str(error))
        host = args.host or ("192.168.0.255" if args.node == "all"
                             else f"192.168.0.{200 + int(args.node)}")
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            sock.sendto(packet, (host, 9001))
        print(f"Sent /crt/{args.node}/{args.command} to {host}:9001 (UDP, unacknowledged)")


if __name__ == "__main__":
    main()
