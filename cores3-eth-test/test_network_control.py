import hashlib
import pathlib
import socket
import struct
import subprocess
import tempfile
import threading
import unittest
from unittest.mock import patch

import network_control as control


class OscTests(unittest.TestCase):
    def test_encoding_and_validation(self):
        packet = control.osc_packet("2", "sensitivity", 16)
        self.assertEqual(packet, b"/crt/2/sensitivity\0\0,i\0\0\0\0\0\x10")
        self.assertEqual(control.osc_packet("all", "recalibrate")[-4:], b",\0\0\0")
        for command, value in [("sensitivity", 0), ("sensitivity", 33),
                               ("release_hold", -1), ("release_hold", 5001),
                               ("recalibrate", 1)]:
            with self.assertRaises(ValueError):
                control.osc_packet("2", command, value)

    def test_firmware_parser(self):
        packets = [control.osc_packet("2", "sensitivity", 16),
                   control.osc_packet("all", "release_hold", 5000),
                   control.osc_packet("all", "recalibrate"),
                   control.osc_packet("3", "sensitivity", 16)]
        declarations = "\n".join(
            f"uint8_t p{i}[] = {{{','.join(map(str, p))}}};"
            for i, p in enumerate(packets))
        source = '#include "osc_control.h"\n#include <assert.h>\nint main(){\n'
        source += declarations
        source += '''
OscControl out;
assert(parseOscControl(p0,sizeof(p0),2,out) && out.value == 16);
assert(parseOscControl(p1,sizeof(p1),2,out) && out.value == 5000);
assert(parseOscControl(p2,sizeof(p2),2,out) && out.action == OscControl::Recalibrate);
assert(!parseOscControl(p3,sizeof(p3),2,out));
for(size_t n=0;n<sizeof(p0);n++) assert(!parseOscControl(p0,n,2,out));
p0[sizeof(p0)-1]=255; assert(!parseOscControl(p0,sizeof(p0),2,out));
p0[sizeof(p0)-1]=16; p0[18]=1; assert(!parseOscControl(p0,sizeof(p0),2,out));
uint8_t bundle[] = {'#','b','u','n','d','l','e',0};
assert(!parseOscControl(bundle,sizeof(bundle),2,out));
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = pathlib.Path(directory) / "test.cpp"
            binary = pathlib.Path(directory) / "test"
            cpp.write_text(source)
            subprocess.run(["c++", "-std=c++11", "-fsanitize=address,undefined", "-I",
                            str(control.ROOT / "src"), str(cpp), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


class UploadTests(unittest.TestCase):
    def test_signed_upload(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            key, public = root / "key.pem", root / "public.pem"
            subprocess.run(["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt",
                            "rsa_keygen_bits:2048", "-out", str(key)],
                           check=True, stderr=subprocess.DEVNULL)
            subprocess.run(["openssl", "pkey", "-in", str(key), "-pubout", "-out", str(public)],
                           check=True)
            image = b"\xe9" + bytes(range(256)) * 50
            build = root / ".pio/build/node2_cap"
            build.mkdir(parents=True)
            (build / "firmware.bin").write_bytes(image)
            errors = []
            listener = socket.socket()
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            port = listener.getsockname()[1]

            def board():
                try:
                    with listener, listener.accept()[0] as client:
                        client.settimeout(10)
                        nonce = bytes(range(32))
                        client.sendall(b"BBU1\x02\x01" + nonce)
                        header = control.receive(client, 330)
                        self.assertEqual(header[:10], b"BBU1\x02\x01" + struct.pack("!I", len(image)))
                        self.assertEqual(header[10:42], hashlib.sha256(image).digest())
                        self.assertEqual(header[42:74], nonce)
                        manifest, signature = root / "manifest", root / "signature"
                        manifest.write_bytes(header[:74])
                        signature.write_bytes(header[74:])
                        verify = ["openssl", "dgst", "-sha256", "-verify", str(public),
                                  "-signature", str(signature), str(manifest)]
                        subprocess.run(verify, check=True, stdout=subprocess.DEVNULL)
                        manifest.write_bytes(header[:42] + b"x" * 32)
                        self.assertNotEqual(subprocess.run(verify, stdout=subprocess.DEVNULL,
                                                          stderr=subprocess.DEVNULL).returncode, 0)
                        client.sendall(b"READY\r\n")
                        self.assertEqual(control.receive(client, len(image)), image)
                        client.sendall(b"OK rebooting\r\n")
                except BaseException as error:
                    errors.append(error)

            thread = threading.Thread(target=board)
            thread.start()
            connect = socket.create_connection
            run = subprocess.run

            def build_or_run(command, **kwargs):
                if command[0] == "fake-pio":
                    return subprocess.CompletedProcess(command, 0)
                return run(command, **kwargs)

            with patch.object(control, "ROOT", root), patch.object(control.subprocess, "run", build_or_run), \
                 patch.object(control.socket, "create_connection",
                              lambda address, timeout: connect(("127.0.0.1", port), timeout)):
                control.upload(2, "127.0.0.1", key, "fake-pio")
            thread.join(15)
            self.assertFalse(thread.is_alive())
            if errors:
                raise errors[0]


if __name__ == "__main__":
    unittest.main()
