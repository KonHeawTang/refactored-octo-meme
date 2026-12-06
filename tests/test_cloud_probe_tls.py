"""Local TLS fixture tests; no connection to the user's ThingsBoard server."""
import importlib.util
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import threading
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("cloud_probe_tls", ROOT / "tools" / "check_cloud_tls.py")
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)
FIXTURE = os.environ.get("E5_TLS_FIXTURE_DIR")


@unittest.skipUnless(FIXTURE, "Set E5_TLS_FIXTURE_DIR to temporary localhost cert/key fixtures")
class LocalTlsTests(unittest.TestCase):
    def setUp(self):
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(str(Path(FIXTURE) / "cert.pem"), str(Path(FIXTURE) / "key.pem"))
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(8)
        self.listener.settimeout(0.2)
        self.port = self.listener.getsockname()[1]
        self.stop = threading.Event()
        self.errors = []
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()
        self.client = probe.trusted_context(str(Path(FIXTURE) / "cert.pem"))

    def tearDown(self):
        self.stop.set()
        self.thread.join(3)
        self.listener.close()
        self.assertFalse(self.thread.is_alive(), "Local fixture server did not stop")
        self.assertEqual(self.errors, [])

    def serve(self):
        while not self.stop.is_set():
            try:
                raw, _ = self.listener.accept()
            except socket.timeout:
                continue
            try:
                with raw:
                    raw.settimeout(2)
                    with self.context.wrap_socket(raw, server_side=True) as secure:
                        first = secure.recv(1)
                        if not first:  # TLS-only probe closes without MQTT.
                            continue
                        if first != b"\x10":
                            raise ValueError("Expected CONNECT from fixture client")
                        remaining = 0
                        for shift in range(4):
                            digit = probe.read_exact(secure, 1)[0]
                            remaining += (digit & 127) << (7 * shift)
                            if not digit & 128:
                                break
                        if not 10 <= remaining <= 1024:
                            raise ValueError("Unexpected CONNECT size")
                        body = probe.read_exact(secure, remaining)
                        if body[:10] != b"\0\4MQTT\4\x82\0\x0a":
                            raise ValueError("Invalid fixture CONNECT header")
                        client_length = int.from_bytes(body[10:12], "big")
                        offset = 12 + client_length
                        token_length = int.from_bytes(body[offset:offset + 2], "big")
                        username = body[offset + 2:offset + 2 + token_length]
                        code = 0 if username == b"unit-test-token" else 5
                        secure.sendall(bytes([0x20, 2, 0, code]))
                        if code == 0:
                            probe.read_exact(secure, 2)  # DISCONNECT.
            except (ssl.SSLError, EOFError, ConnectionError, socket.timeout):
                # Expected client certificate rejection/connection shutdown.
                continue
            except Exception as error:
                self.errors.append(type(error).__name__)

    def test_actual_tls_trust_and_hostname_rejections(self):
        self.assertIn(probe.tls_probe("localhost", self.port, self.client), ("TLSv1.2", "TLSv1.3"))
        with self.assertRaises(ssl.SSLCertVerificationError):
            probe.tls_probe("localhost", self.port, ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT))
        with self.assertRaises(ssl.SSLCertVerificationError) as caught:
            probe.tls_probe("localhost", self.port, self.client, "e5-name-mismatch.invalid")
        self.assertEqual(caught.exception.verify_code, 62)

    def test_actual_mqtt_auth_over_tls(self):
        self.assertEqual(probe.mqtt_probe("localhost", self.port, self.client, "unit-test-token"), 0)
        self.assertEqual(probe.mqtt_probe("localhost", self.port, self.client, "wrong-test-token"), 5)

    def test_cli_negative_checks_never_print_token(self):
        env = dict(os.environ, TB_ACCESS_TOKEN="unit-test-token")
        result = subprocess.run([sys.executable, str(ROOT / "tools" / "check_cloud_tls.py"),
                                 "--host", "localhost", "--port", str(self.port),
                                 "--ca", str(Path(FIXTURE) / "cert.pem"), "--negative-tests"],
                                env=env, capture_output=True, text=True, timeout=25)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count("PASS:"), 5)
        self.assertNotIn("unit-test-token", result.stdout + result.stderr)
        self.assertNotIn("e5-invalid-", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
