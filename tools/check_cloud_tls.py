"""Connection-only TLS/MQTT authentication checks. No telemetry is published."""
import argparse
import getpass
import os
import secrets
import socket
import ssl


def mqtt_string(value):
    data = value.encode("utf-8")
    if len(data) > 65535:
        raise ValueError("MQTT string too long")
    return len(data).to_bytes(2, "big") + data


def remaining_length(value):
    if not 0 <= value <= 268435455:
        raise ValueError("Invalid MQTT packet length")
    result = bytearray()
    while True:
        digit = value % 128
        value //= 128
        result.append(digit | (128 if value else 0))
        if not value:
            return bytes(result)


def connect_packet(client_id, token):
    # MQTT 3.1.1, clean session, username token, no password, keepalive 10 s.
    body = b"\x00\x04MQTT\x04\x82\x00\x0a" + mqtt_string(client_id) + mqtt_string(token)
    return b"\x10" + remaining_length(len(body)) + body


def read_exact(sock, length):
    result = bytearray()
    while len(result) < length:
        chunk = sock.recv(length - len(result))
        if not chunk:
            raise EOFError("Server closed without a complete CONNACK")
        result.extend(chunk)
    return bytes(result)


def read_connack(sock):
    if read_exact(sock, 1) != b"\x20":
        raise ValueError("Expected MQTT CONNACK")
    length = 0
    for shift in range(4):
        digit = read_exact(sock, 1)[0]
        length += (digit & 127) << (7 * shift)
        if not digit & 128:
            break
    else:
        raise ValueError("Malformed MQTT remaining length")
    if length != 2:
        raise ValueError("Unexpected CONNACK length")
    flags, code = read_exact(sock, 2)
    if flags & ~1 or code > 5:
        raise ValueError("Invalid MQTT CONNACK")
    return code


def trusted_context(cafile):
    return ssl.create_default_context(ssl.Purpose.SERVER_AUTH, cafile=cafile)


def tls_probe(host, port, context, server_name=None, timeout=8):
    with socket.create_connection((host, port), timeout) as raw:
        with context.wrap_socket(raw, server_hostname=server_name or host) as secure:
            return secure.version()


def mqtt_probe(host, port, context, token, timeout=8):
    with socket.create_connection((host, port), timeout) as raw:
        with context.wrap_socket(raw, server_hostname=host) as secure:
            client_id = "coldbox-e5-" + secrets.token_hex(6)
            secure.sendall(connect_packet(client_id, token))
            code = read_connack(secure)
            if code == 0:
                secure.sendall(b"\xe0\x00")
            return code


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, help="MQTT certificate hostname, without a URL scheme")
    parser.add_argument("--port", type=int, default=8883)
    parser.add_argument("--ca", required=True, help="Trusted public CA/self-signed certificate PEM")
    parser.add_argument("--negative-tests", action="store_true",
                        help="Also test untrusted CA, hostname mismatch and one invalid token")
    args = parser.parse_args(argv)
    try:
        context = trusted_context(args.ca)
        protocol = tls_probe(args.host, args.port, context)
        print(f"PASS: TLS certificate and hostname verified ({protocol})")
        token = os.environ.get("TB_ACCESS_TOKEN") or getpass.getpass("Gateway access token (hidden): ")
        if not token or len(token) > 256:
            raise ValueError("Missing or unsupported token length")
        code = mqtt_probe(args.host, args.port, context, token)
        if code != 0:
            print(f"FAIL: supplied credential rejected, CONNACK={code} (credential hidden)")
            return 1
        print("PASS: MQTT authentication accepted (no telemetry published)")
        if args.negative_tests:
            # Empty trust store, not CERT_NONE: peer verification stays mandatory.
            untrusted = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            try:
                tls_probe(args.host, args.port, untrusted)
            except ssl.SSLCertVerificationError:
                print("PASS: untrusted certificate rejected")
            else:
                raise ValueError("Untrusted certificate unexpectedly accepted")
            try:
                tls_probe(args.host, args.port, context, server_name="e5-name-mismatch.invalid")
            except ssl.SSLCertVerificationError as error:
                if error.verify_code not in (62, 64):
                    print("INCONCLUSIVE: certificate failed for a reason other than hostname")
                    return 2
                print("PASS: certificate hostname mismatch rejected")
            except ssl.SSLError:
                print("INCONCLUSIVE: server rejected SNI before a hostname check could be confirmed")
                return 2
            else:
                raise ValueError("Hostname mismatch unexpectedly accepted")
            invalid = "e5-invalid-" + secrets.token_hex(16)
            code = mqtt_probe(args.host, args.port, context, invalid)
            if code not in (4, 5):
                print(f"FAIL/INCONCLUSIVE: invalid credential CONNACK={code}")
                return 2
            print(f"PASS: invalid MQTT credential rejected, CONNACK={code}")
        return 0
    except ssl.SSLCertVerificationError as error:
        print(f"FAIL: certificate verification rejected, verify_code={error.verify_code}")
    except (OSError, EOFError):
        print("FAIL/INCONCLUSIVE: network/TLS failure or server closed; do not count as an auth-test pass")
    except ValueError as error:
        print(f"FAIL: {error}")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
