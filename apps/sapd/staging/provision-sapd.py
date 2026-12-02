#!/usr/bin/env python3
"""Provision /private/var/elden-sapd/ on tablet via authenticated unixnu-appinstd /sapd/provision."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import time
import urllib.request
from pathlib import Path

SAPD_OUT = Path(os.environ.get('SAPD_OUT', str(Path(__file__).resolve().parent.parent / 'out')))


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def upload_file(base_url: str, token: str, name: str, path: Path) -> dict:
    data = path.read_bytes()
    digest = sha256_bytes(data)
    url = f'{base_url.rstrip("/")}/sapd/provision?name={name}'
    req = urllib.request.Request(
        url,
        data=data,
        method='POST',
        headers={
            'Authorization': f'Bearer {token}',
            'Content-Type': 'application/octet-stream',
            'X-Expected-SHA256': digest,
        },
    )
    with urllib.request.urlopen(req, timeout=120) as resp:
        return json.loads(resp.read().decode())


def get_status(base_url: str, token: str) -> dict:
    req = urllib.request.Request(
        f'{base_url.rstrip("/")}/sapd/status',
        method='GET',
        headers={'Authorization': f'Bearer {token}'},
    )
    with urllib.request.urlopen(req, timeout=15) as resp:
        return json.loads(resp.read().decode())


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--host', default=os.environ.get('ELDEN_HOST', 'http://127.0.0.1:8080'), help='unixnu-appinstd base URL')
    ap.add_argument('--token', required=True, help='unixnu-appinstd bearer token')
    ap.add_argument('--skip-assets', action='store_true',
                    help='Skip uploading the 4 CoreFP cache files (let sapd-ios self-fetch over Wi-Fi)')
    args = ap.parse_args()

    # Upload CoreFP cache files BEFORE sapd-ios so sapd starts immediately with local cache ready!
    if not args.skip_assets:
        cache_dir = SAPD_OUT / 'sap-cache/apple-assets-v2'
        for name in ('CommerceCore', 'CommerceKit', 'CoreFP.icxs', 'CoreFP'):
            fp = cache_dir / name
            print(f'Uploading {name} ({fp.stat().st_size:,} B)...')
            r = upload_file(args.host, args.token, name, fp)
            assert r.get('ok'), r
            print(f'  OK: {r["sha256"][:16]}...')

    bin_path = SAPD_OUT / 'sapd-ios'
    print(f'Uploading sapd-ios ({bin_path.stat().st_size:,} B)...')
    r = upload_file(args.host, args.token, 'sapd-ios', bin_path)
    assert r.get('ok'), r
    print(f'  OK: {r["sha256"][:16]}... (launchd KeepAlive.PathState auto-starts sapd-ios)')

    for _ in range(15):
        time.sleep(1.0)
        st = get_status(args.host, args.token)
        if st.get('listening'):
            print('sapd is LIVE:', json.dumps(st, indent=2))
            return 0
    print('Final status:', json.dumps(get_status(args.host, args.token), indent=2))
    return 1


if __name__ == '__main__':
    raise SystemExit(main())
