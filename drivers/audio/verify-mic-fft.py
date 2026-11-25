#!/usr/bin/env python3
"""Autonomous MacBook Pro microphone acoustic verification for TB322FC Dual AW88461 speaker tones (440 Hz / 660 Hz).

Records raw 48 kHz mono 16-bit PCM from "MacBook Pro麦克风" using /opt/homebrew/bin/ffmpeg and runs
a Goertzel narrowband SNR analysis at 440 Hz & 660 Hz vs adjacent noise bins (350/530/750 Hz).
"""
import argparse
import math
import struct
import subprocess
import tempfile
from pathlib import Path


def goertzel_power(samples, fs, freq_hz):
    n = len(samples)
    k = int(0.5 + (n * freq_hz) / fs)
    w = (2.0 * math.pi * k) / n
    coeff = 2.0 * math.cos(w)
    s0 = s1 = s2 = 0.0
    for x in samples:
        s0 = x + coeff * s1 - s2
        s2 = s1
        s1 = s0
    return (s1 * s1 + s2 * s2 - coeff * s1 * s2) / (n * n)


def analyze_pcm(pcm_bytes, fs=48000, window_ms=250):
    samples = struct.unpack(f'<{len(pcm_bytes) // 2}h', pcm_bytes)
    step = int(fs * window_ms / 1000)
    best = {440: (0.0, 0.0), 660: (0.0, 0.0)}
    for start in range(0, max(1, len(samples) - step + 1), step // 2):
        seg = [s / 32768.0 for s in samples[start:start + step]]
        if not seg:
            continue
        noise = (goertzel_power(seg, fs, 350.0) + goertzel_power(seg, fs, 530.0) + goertzel_power(seg, fs, 750.0)) / 3.0 + 1e-12
        for f in (440, 660):
            p = goertzel_power(seg, fs, float(f))
            snr_db = 10.0 * math.log10((p + 1e-12) / noise)
            if snr_db > best[f][0]:
                best[f] = (snr_db, start / float(fs))
    return best


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--seconds', type=float, default=4.0)
    ap.add_argument('--device', default=':MacBook Pro麦克风')
    ap.add_argument('--wav-out', type=Path)
    ap.add_argument('--self-test', action='store_true', help='Verify Goertzel detector on synthetic 440/660 Hz PCM')
    args = ap.parse_args()

    if args.self_test:
        fs = 48000
        pcm = bytearray()
        for i in range(fs):
            x = int(4000.0 * math.sin(2.0 * math.pi * 440.0 * i / fs))
            pcm += struct.pack('<h', x)
        for i in range(fs):
            x = int(4000.0 * math.sin(2.0 * math.pi * 660.0 * i / fs))
            pcm += struct.pack('<h', x)
        best = analyze_pcm(bytes(pcm), fs)
        assert best[440][0] > 30.0 and best[660][0] > 30.0, best
        print(f'PASS: verify-mic-fft self-test 440Hz={best[440][0]:.1f}dB@{best[440][1]:.2f}s 660Hz={best[660][0]:.1f}dB@{best[660][1]:.2f}s')
        return

    with tempfile.NamedTemporaryFile(suffix='.raw') as tmp:
        cmd = ['/opt/homebrew/bin/ffmpeg', '-y', '-loglevel', 'error', '-f', 'avfoundation',
               '-i', args.device, '-t', str(args.seconds), '-ar', '48000', '-ac', '1',
               '-f', 's16le', tmp.name]
        subprocess.run(cmd, check=True)
        raw = Path(tmp.name).read_bytes()
        if args.wav_out:
            subprocess.run(['/opt/homebrew/bin/ffmpeg', '-y', '-loglevel', 'error',
                            '-f', 's16le', '-ar', '48000', '-ac', '1', '-i', tmp.name, str(args.wav_out)], check=True)
    best = analyze_pcm(raw)
    print(f'MIC-FFT: 440Hz peak SNR={best[440][0]:.1f} dB (t={best[440][1]:.2f}s) | 660Hz peak SNR={best[660][0]:.1f} dB (t={best[660][1]:.2f}s)')
    if best[440][0] < 12.0:
        raise SystemExit('FAIL: 440 Hz tone peak not detected above 12 dB SNR')
    print('PASS: 440 Hz acoustic speaker tone verified!')


if __name__ == '__main__':
    main()
