#!/usr/bin/env python3
"""Screenshot of the Elden tablet over Wi-Fi via unixnu-appinstd's GET /shot (v23c3d+).

The tablet renders its own display (CARenderServerRenderDisplay, the whole screen including other apps) and sends a JPEG/PNG,
so nothing goes over the USB console (elden-usb-shot.py streams base64 through the console log).

  elden-net-shot.py --log <usb capture log> --out shot.jpg [--div 2] [--png]
  elden-net-shot.py --host <tablet-ip> --token <YOUR_APPINSTD_TOKEN> --out shot.jpg

The LAN token is printed once per boot by appinstd ("APPINSTD: listening ... LAN token=XXXX"); --log reads the last one.
"""
import argparse
import os
import re
import sys
import time
import urllib.request
from pathlib import Path

TABLET = os.environ.get('ELDEN_TABLET_HOST', '')


def token_from_log(log: Path) -> str:
    found = re.findall(rb'APPINSTD: listening[^\n]*LAN token=([0-9A-F]+)', log.read_bytes())
    if not found:
        sys.exit(f'no appinstd LAN token in {log} (start the capture before boot)')
    return found[-1].decode()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--log', type=Path, help='USB capture log to read the LAN token from')
    ap.add_argument('--token', help='appinstd LAN token')
    ap.add_argument('--host', default=TABLET)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--div', type=int, default=1, help='downscale factor 1..8')
    ap.add_argument('--png', action='store_true', help='PNG instead of JPEG')
    a = ap.parse_args()
    token = a.token or (token_from_log(a.log) if a.log else None)
    if not a.host:
        sys.exit('need --host or ELDEN_TABLET_HOST')
    if not token:
        sys.exit('need --token or --log')
    url = f'http://{a.host}:8080/shot?div={a.div}' + ('&fmt=png' if a.png else '')
    t0 = time.time()
    data = urllib.request.urlopen(urllib.request.Request(url, headers={'X-Token': token}), timeout=30).read()
    a.out.write_bytes(data)
    print(f'NET SHOT OK: {len(data)} B -> {a.out} in {time.time() - t0:.2f}s')


if __name__ == '__main__':
    main()
