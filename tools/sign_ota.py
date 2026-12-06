#!/usr/bin/env python3
"""Sign an OTA firmware image for the board (ECDSA P-256, as os/ota.c verifies it).

    tools/sign_ota.py firmware/build/amoled216.bin

Signs the app image with keys/ota_private.pem (`openssl dgst -sha256 -sign`, so the signature is
a DER SEQUENCE of two INTEGERs, 68..72 bytes — the format the firmware expects) and writes
`<stem>.sig` next to it (ota.bin → ota.sig). Prints the SHA-256 of the image. Release the .bin as `ota.bin` and the
.sig as `ota.sig` on the GitHub release tagged `fw-vX.Y.Z`, where X.Y.Z is PROJECT_VER in
firmware/CMakeLists.txt: the board compares that tag with the running version, and after the
download it reads the image's own version and refuses an image whose version does not match.

The private key never goes into the repository (keys/ is gitignored): in CI it arrives as the
secret OTA_PRIVATE_KEY and `--key` points at the file written from it.
"""
import argparse
import hashlib
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_KEY = os.path.join(ROOT, "keys/ota_private.pem")
PUBLIC_KEY = os.path.join(ROOT, "keys/ota_public.pem")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", help="the app image to sign (firmware/build/amoled216.bin), not the merged flash image")
    ap.add_argument("--key", default=DEFAULT_KEY, help="P-256 private key in PEM (default: keys/ota_private.pem)")
    ap.add_argument("-o", "--output", default=None, help="signature path (default: <image>.sig)")
    args = ap.parse_args()

    if not os.path.isfile(args.image):
        sys.exit(f"no such image: {args.image}")
    if not os.path.isfile(args.key):
        sys.exit(f"no such key: {args.key} (the OTA private key is not in the repository)")
    # <stem>.sig so an image named ota.bin yields ota.sig, the asset name the firmware downloads
    stem = args.image[:-4] if args.image.endswith(".bin") else args.image
    out = args.output or stem + ".sig"

    with open(args.image, "rb") as f:
        digest = hashlib.sha256(f.read()).hexdigest()
    subprocess.run(["openssl", "dgst", "-sha256", "-sign", args.key, "-out", out, args.image], check=True)
    sig_len = os.path.getsize(out)

    # The signature the firmware will check must verify against the public half it carries
    if os.path.isfile(PUBLIC_KEY):
        check = subprocess.run(["openssl", "dgst", "-sha256", "-verify", PUBLIC_KEY, "-signature", out, args.image],
                               capture_output=True, text=True)
        if check.returncode != 0:
            os.unlink(out)
            sys.exit(f"signature does not verify with {PUBLIC_KEY}: {check.stdout.strip()} {check.stderr.strip()}")

    print(f"image     {args.image} ({os.path.getsize(args.image)} bytes)")
    print(f"sha256    {digest}")
    print(f"signature {out} ({sig_len} bytes, DER ECDSA P-256)")
    if os.path.isfile(PUBLIC_KEY):
        print(f"verified  {PUBLIC_KEY}")


if __name__ == "__main__":
    main()
