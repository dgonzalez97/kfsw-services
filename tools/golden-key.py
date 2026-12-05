#!/usr/bin/env python3
"""Export only the P-256 public key used by this image's MCUboot signer."""
import hashlib
import pathlib
import sys
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

key = serialization.load_pem_private_key(pathlib.Path(sys.argv[1]).read_bytes(), password=None)
key = key.public_key()
if not isinstance(key, ec.EllipticCurvePublicKey) or not isinstance(key.curve, ec.SECP256R1):
    raise SystemExit("Golden update requires the MCUboot ECDSA P-256 signing key")
key_hash = hashlib.sha256(key.public_bytes(serialization.Encoding.DER,
    serialization.PublicFormat.SubjectPublicKeyInfo)).digest()
data = key.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
pathlib.Path(sys.argv[2]).write_text(
    "/* Generated public verification key; no private material. */\n"
    "static const unsigned char golden_public_key[] = {" +
    ",".join(str(b) for b in data) + "};\n" +
    "static const unsigned char golden_key_hash[] = {" +
    ",".join(str(b) for b in key_hash) + "};\n")
