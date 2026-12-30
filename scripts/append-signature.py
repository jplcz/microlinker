#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
"""Puts a signature behind a library, for microlinker's `signed_by` (rtld/image_signature.hpp).

    openssl pkeyutl -sign -rawin -inkey key.pem -in libx.so -out libx.sig       # Ed25519: 64 bytes
    scripts/append-signature.py libx.so libx.sig libx-signed.so --key-name mine

It does no cryptography itself. Sign the file as the linker made it, after stripping it.
"""

import argparse
import pathlib
import struct
import sys

MAGIC = b"~MLSIG~\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("library", type=pathlib.Path)
    parser.add_argument("signature", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    parser.add_argument("--key-name", default="", help="which key made it, at most 65535 bytes")
    args = parser.parse_args()

    content = args.library.read_bytes()
    signature = args.signature.read_bytes()
    name = args.key_name.encode()
    if content[:4] != b"\x7fELF":
        sys.exit(f"{args.library} is not an ELF file")
    if content.endswith(MAGIC):
        sys.exit(f"{args.library} has a signature already")
    if not signature or len(name) > 0xFFFF:
        sys.exit("the signature is empty, or the key's name too long")
    args.output.write_bytes(content + name + signature + struct.pack("<IHH", len(signature), len(name), 1) + MAGIC)
    args.output.chmod(args.library.stat().st_mode & 0o7777)
    return 0


if __name__ == "__main__":
    sys.exit(main())
