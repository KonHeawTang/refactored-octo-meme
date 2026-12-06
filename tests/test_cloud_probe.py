import importlib.util
import io
import re
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("cloud_probe", ROOT / "tools" / "check_cloud_tls.py")
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)


class CloudProbeTests(unittest.TestCase):
    def test_remaining_length_boundaries(self):
        for n, encoded in [(0, b"\0"), (127, b"\x7f"), (128, b"\x80\1"), (16384, b"\x80\x80\1")]:
            self.assertEqual(probe.remaining_length(n), encoded)
        for n in (-1, 268435456):
            with self.assertRaises(ValueError):
                probe.remaining_length(n)

    def test_connect_encoding(self):
        packet = probe.connect_packet("test", "dummy")
        self.assertEqual(packet[:2], b"\x10\x17")
        self.assertEqual(packet[2:12], b"\0\4MQTT\4\x82\0\x0a")
        self.assertEqual(packet[12:], b"\0\4test\0\5dummy")

    def test_connack_fragmentation_rejection_and_eof(self):
        class Fragmented:
            def __init__(self, value):
                self.data = io.BytesIO(value)
            def recv(self, count):
                return self.data.read(min(count, 1))
        for code in (0, 4, 5):
            self.assertEqual(probe.read_connack(Fragmented(bytes([0x20, 2, 0, code]))), code)
        with self.assertRaises(EOFError):
            probe.read_connack(Fragmented(b"\x20\2\0"))
        for packet in (b"\x10\2\0\0", b"\x20\3", b"\x20\2\2\0", b"\x20\2\0\6", b"\x20\xff\xff\xff\xff"):
            with self.assertRaises(ValueError):
                probe.read_connack(Fragmented(packet))

    def test_no_tracked_local_credentials_or_private_key_files(self):
        paths = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode().split("\0")
        forbidden = [name for name in paths if name and (
            name.endswith("/include/config.h") or name.endswith((".key", ".pfx", ".p12", ".pem"))
            or Path(name).name in ("secrets.h", "secrets.json")
            or (Path(name).name.startswith(".env") and not Path(name).name.endswith(".example")))]
        self.assertEqual(forbidden, [], "Local credential/key files must stay out of Git")

    def test_gateway_has_no_tls_bypass_or_plaintext_fallback(self):
        source = (ROOT / "gateway" / "src" / "main.cpp").read_text(encoding="utf-8")
        code = "\n".join(line.split("//", 1)[0] for line in source.splitlines())
        self.assertNotRegex(code, r"\.setInsecure\s*\(")
        self.assertNotRegex(code, r"\bWiFiClient\s+\w")
        self.assertIn("secureClient.setCACert(TB_CA_PEM)", code)


if __name__ == "__main__":
    unittest.main()
