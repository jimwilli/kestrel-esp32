#!/usr/bin/env python3
"""Sealed settings (docs/provisioning.md): a reference implementation and test vectors.

    tools/box_vectors.py            writes docs/box-test-vectors.json and main/box_vectors.h

seal() and fingerprint() are what the administration page does; open_() is
what the gateway does (main/box.c). The vectors use fixed keys and nonces so
that both sides can check against them; real messages use fresh random ones.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import sys

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

LABEL_KEY = b"kestrel-gw-key-v1"
LABEL_SEAL = b"kestrel-gw-provision-v1"
RAW = serialization.Encoding.Raw


def b64u(b: bytes) -> str:
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()


def unb64u(s: str) -> bytes:
    return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))


def pub_bytes(k: X25519PublicKey) -> bytes:
    return k.public_bytes(RAW, serialization.PublicFormat.Raw)


def fingerprint(gateway: str, pub: bytes) -> str:
    """The 16-character fingerprint, XXXX-XXXX-XXXX-XXXX."""
    if len(pub) != 32:
        raise ValueError("pub must be 32 bytes")
    h = hashlib.sha256(LABEL_KEY + b"\0" + gateway.encode() + b"\0" + pub).digest()
    c = base64.b32encode(h[:10]).decode()
    return "-".join(c[i:i + 4] for i in range(0, 16, 4))


def same_fingerprint(typed: str, fp: str) -> bool:
    """Compares a typed fingerprint, ignoring case, spaces and dashes."""
    norm = lambda s: "".join(ch for ch in s.upper() if ch not in " -")
    return norm(typed) == norm(fp)


def aad(gateway: str, request_id: str) -> bytes:
    return LABEL_SEAL + b"\0" + gateway.encode() + b"\0" + request_id.encode()


def key(shared: bytes, epk: bytes, board_pub: bytes) -> bytes:
    if shared == bytes(32):
        raise ValueError("all-zero shared secret")
    return HKDF(hashes.SHA256(), 32, salt=epk + board_pub, info=LABEL_SEAL).derive(shared)


def seal(gateway: str, board_pub: bytes, request_id: str, settings: dict,
         eph: X25519PrivateKey | None = None, nonce: bytes | None = None) -> dict:
    """The config/set message carrying settings sealed to the board."""
    if len(board_pub) != 32:
        raise ValueError("board_pub must be 32 bytes")
    eph = eph or X25519PrivateKey.generate()
    nonce = nonce or os.urandom(12)
    epk = pub_bytes(eph.public_key())
    k = key(eph.exchange(X25519PublicKey.from_public_bytes(board_pub)), epk, board_pub)
    plain = json.dumps(settings, separators=(",", ":")).encode()
    ct = AESGCM(k).encrypt(nonce, plain, aad(gateway, request_id))
    return {"id": request_id, "sealed": {"v": 1, "epk": b64u(epk), "nonce": b64u(nonce), "ct": b64u(ct)}}


def open_(gateway: str, board: X25519PrivateKey, message: dict) -> bytes:
    s = message["sealed"]
    epk, nonce, ct = unb64u(s["epk"]), unb64u(s["nonce"]), unb64u(s["ct"])
    if s.get("v") != 1 or len(epk) != 32 or len(nonce) != 12:
        raise ValueError("bad sealed object")
    board_pub = pub_bytes(board.public_key())
    k = key(board.exchange(X25519PublicKey.from_public_bytes(epk)), epk, board_pub)
    return AESGCM(k).decrypt(nonce, ct, aad(gateway, message["id"]))


def fixed_key(label: str) -> X25519PrivateKey:
    return X25519PrivateKey.from_private_bytes(hashlib.sha256(b"box test " + label.encode()).digest())


def vectors() -> dict:
    gw = "a0b1c2d3e4f5"
    board = fixed_key("board")
    board_pub = pub_bytes(board.public_key())
    eph = fixed_key("ephemeral")
    nonce = hashlib.sha256(b"box test nonce").digest()[:12]
    settings = {"user": "gw-a0b1c2d3e4f5", "pass": "example-password-0123456789", "topic": "balloon1"}
    plain = json.dumps(settings, separators=(",", ":"))
    good = seal(gw, board_pub, "approve-0001", settings, eph, nonce)

    wrong_id = json.loads(json.dumps(good))
    wrong_id["id"] = "approve-0002"
    other_gw = seal("a0b1c2d3e4f6", board_pub, "approve-0001", settings, eph, nonce)
    tampered = json.loads(json.dumps(good))
    ct = bytearray(unb64u(tampered["sealed"]["ct"]))
    ct[0] ^= 1
    tampered["sealed"]["ct"] = b64u(bytes(ct))

    tests = [
        {"name": "good", "message": good, "plaintext": plain},
        {"name": "wrong request id in the message", "message": wrong_id, "plaintext": None},
        {"name": "sealed for another gateway", "message": other_gw, "plaintext": None},
        {"name": "ciphertext changed", "message": tampered, "plaintext": None},
    ]
    for t in tests:  # check the reference against itself
        try:
            got = open_(gw, board, t["message"]).decode()
        except Exception:
            got = None
        assert got == t["plaintext"], t["name"]
    return {
        "gateway": gw,
        "board_private": b64u(board.private_bytes(RAW, serialization.PrivateFormat.Raw,
                                                   serialization.NoEncryption())),
        "board_pub": b64u(board_pub),
        "fingerprint": fingerprint(gw, board_pub),
        "ephemeral_private": b64u(eph.private_bytes(RAW, serialization.PrivateFormat.Raw,
                                                    serialization.NoEncryption())),
        "nonce": b64u(nonce),
        "tests": tests,
    }


def c_str(s: str) -> str:
    return json.dumps(s)  # JSON string escapes are valid C here (ASCII only)


def main() -> int:
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    v = vectors()
    with open(os.path.join(root, "docs", "box-test-vectors.json"), "w") as f:
        json.dump({"note": "Test vectors for sealed settings (docs/provisioning.md). "
                           "Test keys only: never use them for real boards.", **v}, f, indent=2)
        f.write("\n")
    lines = ["/* Generated by tools/box_vectors.py from the test vectors in docs/box-test-vectors.json. */",
             f"#define BOX_TEST_GATEWAY {c_str(v['gateway'])}",
             f"#define BOX_TEST_PRIV {c_str(v['board_private'])}",
             f"#define BOX_TEST_FP {c_str(v['fingerprint'])}",
             "static const struct { const char *name, *message, *plaintext; } BOX_TESTS[] = {"]
    for t in v["tests"]:
        msg = json.dumps(t["message"], separators=(",", ":"))
        pt = c_str(t["plaintext"]) if t["plaintext"] is not None else "NULL"
        lines.append(f"    {{{c_str(t['name'])}, {c_str(msg)}, {pt}}},")
    lines.append("};")
    with open(os.path.join(root, "main", "box_vectors.h"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"fingerprint of the test board key: {v['fingerprint']}; {len(v['tests'])} tests written")
    return 0


if __name__ == "__main__":
    sys.exit(main())
