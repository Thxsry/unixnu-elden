#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only USB log summary for native recording and first-frame cover diagnosis.

Each input should be a capture from one boot (session IDs reset at boot).
Only VPU/VT state and integer media metadata are copied into the JSON report.
In particular, an emitted decoder frame is NOT proof of a Photos thumbnail.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
from typing import Any

ENC_OPEN = re.compile(r"ELDEN-IRIS: enc_open OK sid=(\d+) codec=(\w+) (\d+)x(\d+) br=(\d+) gop=(\d+)")
ENC_FRAME = re.compile(r"ELDEN-IRIS: enc_frame sid=(\d+) f=(\d+) forceKey=(\d+) outIdr=(\d+) outLen=(\d+)")
ENC_CLOSE = re.compile(r"ELDEN-IRIS: enc_close sid=(\d+) encoded=(\d+)")
DEC_OPEN = re.compile(r"ELDEN-IRIS: dec_open OK sid=(\d+) codec=(\w+) (\d+)x(\d+) extra=(\d+)B nalSz=(\d+)")
DEC_INPUT = re.compile(r"ELDEN-IRIS: sid=(\d+) queued BITSTREAM #(\d+) frameId=(\d+) dflags=(0x[0-9a-fA-F]+) avcc=(\d+) annex=(\d+) idr=(\d+) q=(\d+)")
DEC_EMIT = re.compile(r"ELDEN-IRIS: sid=(\d+) emitted frame #(\d+) \(frameId=(\d+) bytes=(\d+) (\d+)x(\d+) zc=(\d+)\)")
DEC_CLOSE = re.compile(r"ELDEN-IRIS: dec_close sid=(\d+) submitted=(\d+) emitted=(\d+)")
IDLE = re.compile(r"ELDEN-VTPV: session idle 3s proc=([^ ]+) codec='(\w+)' in=(\d+) emitted=(\d+) outstanding=(\d+) held=(\d+) lastDemt=(\d+)ms demtSlow=(\d+)")
COVER_ENC = re.compile(r"ELDEN-COVER: enc first proc=([^ ]+) frame=(\d+) sync=(\d+) fdsc=(\d+) cfg=(\d+) bytes=(\d+) pts=(-?\d+)/(-?\d+) flags=(0x[0-9a-fA-F]+|0) duration=(-?\d+)/(-?\d+) flags=(0x[0-9a-fA-F]+|0) reply=(\d+) guestErr=(-?\d+)")
COVER_DEMT = re.compile(r"ELDEN-COVER: Demt first proc=([^ ]+) frame=(\d+) err=(-?\d+) info=(0x[0-9a-fA-F]+|0) ([\w?-]+) rttUs=(\d+) guestErr=(-?\d+)")
COVER_DFIN = re.compile(r"ELDEN-COVER: Dfin done proc=([^ ]+) in=(\d+) out=(\d+) outstanding=(\d+) err=(-?\d+)")


def keyed_sessions(log: str) -> dict[str, Any]:
    enc: dict[int, dict[str, Any]] = {}
    dec: dict[int, dict[str, Any]] = {}
    idle, cover_enc, cover_demt, cover_dfin = [], [], [], []
    for line in log.splitlines():
        if m := ENC_OPEN.search(line):
            sid, codec, w, h, br, gop = m.groups()
            enc[int(sid)] = dict(sid=int(sid), codec=codec, width=int(w), height=int(h), bitrate=int(br), gop=int(gop))
        if m := ENC_FRAME.search(line):
            sid, f, forced, idr, size = map(int, m.groups())
            s = enc.setdefault(sid, {"sid": sid})
            if f == 1:
                s["first_frame"] = dict(sync=bool(idr), forced=bool(forced), bytes=size)
        if m := ENC_CLOSE.search(line):
            sid, frames = map(int, m.groups())
            enc.setdefault(sid, {"sid": sid})["encoded_on_close"] = frames
        if m := DEC_OPEN.search(line):
            sid, codec, w, h, extra, nal = m.groups()
            dec[int(sid)] = dict(sid=int(sid), codec=codec, width=int(w), height=int(h), config_bytes=int(extra), nal_length_size=int(nal))
        if m := DEC_INPUT.search(line):
            sid, n, fid, flags, avcc, annex, idr, q = m.groups()
            s = dec.setdefault(int(sid), {"sid": int(sid)})
            if int(n) == 1:
                s["first_input"] = dict(frame=int(fid), sync=bool(int(idr)), flags=int(flags, 16), avcc_bytes=int(avcc), annex_bytes=int(annex), deferred_input=bool(int(q)))
        if m := DEC_EMIT.search(line):
            sid, n, fid, size, w, h, zc = map(int, m.groups())
            s = dec.setdefault(sid, {"sid": sid})
            if n == 1:
                s["first_output"] = dict(frame=fid, bytes=size, width=w, height=h, zero_copy=bool(zc))
            s["last_observed_output_count"] = max(n, s.get("last_observed_output_count", 0))
        if m := DEC_CLOSE.search(line):
            sid, submitted, emitted = map(int, m.groups())
            dec.setdefault(sid, {"sid": sid})["on_close"] = dict(submitted=submitted, emitted=emitted)
        if m := IDLE.search(line):
            process, codec, n, em, outstanding, held, rtt, slow = m.groups()
            # VTPV does not print a session ID in this legacy log. Do not guess
            # which concurrent VPU session it belongs to.
            idle.append(dict(process=process, codec=codec, submitted=int(n), emitted=int(em), outstanding=int(outstanding), held=int(held), demt_rtt_ms=int(rtt), demt_slow=int(slow)))
        if m := COVER_ENC.search(line):
            process, frame, sync, fdsc, cfg, size, pts, pts_scale, pts_flags, dur, dur_scale, dur_flags, reply, err = m.groups()
            cover_enc.append(dict(process=process, frame=int(frame), sync=bool(int(sync)), fdsc=bool(int(fdsc)), config_bytes=int(cfg), bytes=int(size),
                                  pts=dict(value=int(pts), scale=int(pts_scale), flags=int(pts_flags, 0)), duration=dict(value=int(dur), scale=int(dur_scale), flags=int(dur_flags, 0)), replied=bool(int(reply)), guest_error=int(err)))
        if m := COVER_DEMT.search(line):
            process, frame, err, info, why, rtt, guest_err = m.groups()
            cover_demt.append(dict(process=process, frame=int(frame), error=int(err), info=int(info, 0), reply_status=why, rtt_us=int(rtt), guest_error=int(guest_err)))
        if m := COVER_DFIN.search(line):
            process, n, em, outstanding, err = m.groups()
            cover_dfin.append(dict(process=process, submitted=int(n), emitted=int(em), outstanding=int(outstanding), error=int(err)))
    return {
        "encodes": list(enc.values()), "decodes": list(dec.values()), "vtpv_idle": idle,
        "cover_first_encode": cover_enc, "cover_first_demt": cover_demt, "cover_dfin": cover_dfin,
        "evidence": {
            "encoded_first_sync_sessions": sum(s.get("first_frame", {}).get("sync", False) for s in enc.values()),
            "decoded_first_sync_and_output_sessions": sum(bool(s.get("first_input", {}).get("sync") and s.get("first_output", {}).get("bytes", 0)) for s in dec.values()),
            "one_frame_sessions_on_close": sum(s.get("on_close") == {"submitted": 1, "emitted": 1} for s in dec.values()),
            "native_cover_verified": False,
        },
        "limitations": ["USB logs cannot prove Photos generated a thumbnail or that decoder pixels are valid.",
                        "Missing fields are unknown, not evidence of success or failure.",
                        "Legacy VTPV idle rows and opt-in cover rows do not identify a VPU SID; no concurrent-session correlation is inferred.",
                        "Inspect the deliberately selected recording using the native VideoCoverProbe (PhotoKit, AVAssetReader, AVAssetImageGenerator)."],
    }


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--log", type=Path, required=True, help="One-boot USB capture")
    p.add_argument("--out", type=Path, required=True, help="JSON report (no media content)")
    args = p.parse_args()
    report = keyed_sessions(args.log.read_text(encoding="utf-8", errors="replace"))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report["evidence"], indent=2))
