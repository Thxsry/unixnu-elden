#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate a directly connected Elden's Wi-Fi association and LAN readiness.

Supply its own USB boot log. The optional ping/health checks target only the
address reported by that device (or an explicit address supplied by its owner).
No network scans, credential collection, or wireless transmission experiments.
"""
from __future__ import annotations
import argparse
import ipaddress
import json
import re
import subprocess
import urllib.request
from pathlib import Path


def wifi_log_metrics(raw: bytes):
    states = [int(s) for s in re.findall(rb'ELDEN-WIFI-P3: tick[^\r\n]*?\bst=(\d+)', raw)]
    addresses = re.findall(rb'wifi-net: en0 (\d+\.\d+\.\d+\.\d+)\s', raw)
    # An en0 address from an earlier boot must never validate a later failed join.
    last_state = states[-1] if states else None
    rows = re.findall(rb'wifi-net: en0 \d+\.\d+\.\d+\.\d+[^\r\n]*', raw)
    counters = {k.decode():int(v) for k,v in re.findall(rb'(rx_err|tx_ref|nobuf|stalls|fail)=(\d+)', rows[-1])} if rows else {}
    return {'authentication_attempts': raw.count(b'authenticate with'),
            'authentication_denials': raw.count(b'denied authentication'),
            'associations': raw.count(b'wlan0: associated'),
            'dhcp_acks': len(re.findall(rb'dhcp in type 5\b', raw)),
            'last_sta_state': last_state,
            'address': addresses[-1].decode() if addresses and last_state == 6 else None,
            'net_counters': counters}


def check_lan(host, port=8080):
    addr = ipaddress.ip_address(host)
    if not addr.is_private or addr.is_loopback or addr.is_unspecified or addr.is_multicast:
        raise ValueError('expected the originating device’s private LAN address')
    ping = subprocess.run(['ping','-c','30','-i','0.2',str(addr)], capture_output=True,text=True,timeout=20)
    m = re.search(r'(\d+(?:\.\d+)?)% packet loss',ping.stdout)
    loss = float(m[1]) if m else None
    health = []
    for _ in range(10):
        try:
            with urllib.request.urlopen(f'http://{addr}:{port}/health',timeout=3) as response:
                health.append(response.status == 200)
        except OSError:
            health.append(False)
    return {'ping_loss_pct': loss,'ping_ok':ping.returncode==0 and loss==0,
            'health_pass':sum(health),'health_total':len(health)}


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--boot-log',type=Path,required=True)
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--runtime-log',type=Path,help='optional later USB capture from the same boot')
    p.add_argument('--host',help='explicit private IP address of the same tablet; default reads its serial report')
    p.add_argument('--port',type=int,default=8080)
    p.add_argument('--offline',action='store_true',help='analyse association log without making LAN requests')
    a=p.parse_args()
    raw=a.boot_log.read_bytes()
    # The boot helper can log the previous running OS before reboot; use the
    # last XNU connection for this RAM boot when available.
    raw=raw.rsplit(b'[USB XNU connected]',1)[-1]
    if a.runtime_log:raw+=b'\n'+a.runtime_log.read_bytes()
    result=wifi_log_metrics(raw)
    result['association_ok']=result['last_sta_state']==6 and bool(result['associations']) and bool(result['dhcp_acks'])
    if not a.offline and (a.host or result['address']):
        result['lan']=check_lan(a.host or result['address'],a.port)
    proven=result['association_ok'] and (a.offline or (result.get('lan',{}).get('ping_ok') and result['lan']['health_pass']==10))
    result['status']='PASS' if proven else 'FAIL'
    a.out.parent.mkdir(parents=True,exist_ok=True)
    a.out.write_text(json.dumps(result,indent=2)+'\n')
    # Keep the private LAN address in the local report, not console output.
    print(json.dumps({k:v for k,v in result.items() if k!='address'},indent=2))
    return 0 if proven else 1

if __name__ == '__main__':
    raise SystemExit(main())
