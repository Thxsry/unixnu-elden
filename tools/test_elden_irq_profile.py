# SPDX-License-Identifier: BSD-2-Clause-Patent
import struct
import tempfile
import unittest
import uuid
from pathlib import Path

from elden_irq_profile import load_kernel_symbols, panics, report, snapshot_delta, snapshots, table_marker_estimate


def live_snapshot(total, count, *, complete=True, timeout=12000):
    raw = f'ELDEN-IRQSTAT: timeout={timeout} ticks (625 us) putc_irqoff_skip=7 spikes_total={total}\n'
    for cpu in range(8):
        raw += f'ELDEN-IRQSTAT: cpu={cpu} off_max=500 us (0x1/0x2/0x3) h=10/20/30/{count}/0/0 | irq_max=200 us (0x4/0x5) h=10/20/30/0/0/0\n'
    raw += f'ELDEN-IRQSTAT: spike[{total-1}] cpu=2 dur=500 us flg=0x0 tid=190 t=100 ms pc=0x1/0x2/0x3\n'
    if complete:
        raw += 'ELDEN-IRQSTAT: end\n'
    return raw.encode()


def synthetic_kernel(path, identity, text=0x100000, name=b'_native_lock'):
    """Fixture with a real embedded LC_SYMTAB, not host nm output."""
    image = bytearray(1024)
    child = 160
    entry = bytearray(64)
    struct.pack_into('<IIQQII', entry, 0, 0x80000035, len(entry), 0, child, 32, 0)
    entry[32:49] = b'com.apple.kernel\0'
    struct.pack_into('<IiiIIIII', image, 0, 0xfeedfacf, 1, 0, 0xc, 1, len(entry), 0, 0)
    image[32:32+len(entry)] = entry
    id_command = struct.pack('<II', 0x1b, 24) + identity.bytes
    seg = bytearray(152)
    struct.pack_into('<II16sQQQQiiII', seg, 0, 0x19, 152, b'__TEXT_EXEC', text, 0x100, 0, 0, 0, 0, 1, 0)
    struct.pack_into('<16s16sQQIIIIIIII', seg, 72, b'__text', b'__TEXT_EXEC', text, 0x100, 0, 0, 0, 0, 0, 0, 0, 0)
    sym = struct.pack('<IIIIII', 2, 24, 600, 1, 800, len(name)+2)
    commands = id_command + seg + sym
    struct.pack_into('<IiiIIIII', image, child, 0xfeedfacf, 1, 0, 2, 3, len(commands), 0, 0)
    image[child+32:child+32+len(commands)] = commands
    struct.pack_into('<IBBHQ', image, 600, 1, 0x0e, 1, 0, text+0x10)
    image[800:800+len(name)+2] = b'\0' + name + b'\0'
    path.write_bytes(image)


class IRQProfileTests(unittest.TestCase):
    def test_snapshot_delta(self):
        a, b = snapshots(live_snapshot(2, 1) + live_snapshot(22, 4))
        self.assertTrue(a['complete'])
        self.assertEqual(b['spikes'][0]['at_ms'], 100)
        delta = snapshot_delta(a,b)
        self.assertTrue(delta['valid'])
        self.assertEqual(delta['spikes_ge300'], 20)
        self.assertEqual(delta['off_ge400'], 24)
        self.assertEqual(delta['irq_ge400'], 0)
        self.assertEqual(delta['spikes_missing_from_ring'], 19)
        self.assertFalse(snapshot_delta(b,a)['valid'])
        self.assertFalse(snapshot_delta(a, snapshots(live_snapshot(22, 4, timeout=13000))[0])['valid'])
        incomplete = snapshots(live_snapshot(2, 1, complete=False) + live_snapshot(22,4))
        self.assertFalse(incomplete[0]['complete'])
        self.assertTrue(incomplete[1]['complete'])

    def test_panic_and_exact_embedded_symbol_id(self):
        identity = uuid.UUID('12345678-1234-1234-1234-123456789abc')
        raw = (f'ELDEN-PANEL-FRAMES: ready startUs=500\nELDEN-PRESENT: hid-acceptedUs=900\n'
               f'ELDEN PANIC BEGIN\nELDEN PANIC IRQSTAT putc_skip=7 spikes=2\n'
               f'  cpu=6 off_max=700 us (0x200020/0x200021/0x200022) irq_max=200 us (0x200023)\n'
               f'  spike[1] cpu=6 dur=700 us flg=0x0 tid=1 pc=0x200020/0x200021/0x200022\n'
               f'panic(cpu 6 caller 0x200022): Interrupts held disabled timed out: 700 us >= 625 us (start: 0, end: 19200)\n'
               f'Kernel UUID: {identity}\nKernel text exec base:  0x200000\n'
               f'Panicked task 0x123: 100 pages, 40 threads: pid 3: backboardd\n'
               f'Panicked thread: 0x42 backtrace: 0x43, tid: 1\n lr: 0x200020 fp: 0x0\n'
               f'ELDEN PANIC END\n').encode()
        p = panics(raw)[0]
        self.assertEqual(p['at_us'], 1000)
        self.assertEqual(p['last_panel_ready_us'], 500)
        self.assertEqual(p['last_hid_us'], 900)
        self.assertEqual(p['task'], 'backboardd')
        self.assertEqual(p['cpus'][0]['irq_max_us'], 200)
        self.assertFalse(panics(raw.replace(b'ELDEN PANIC END', b''))[0]['complete'])
        with tempfile.TemporaryDirectory() as directory:
            m = Path(directory)/'kernel.macho'
            synthetic_kernel(m, identity)
            symbols = load_kernel_symbols(m)
            parsed = report(raw, symbols)['panics'][0]
            self.assertTrue(parsed['symbols_verified'])
            self.assertEqual(parsed['backtrace_symbols'], ['_native_lock+0x10'])
            self.assertIsNone(symbols.name(0x200100, 0x200000))
            with self.assertRaises(ValueError):
                report(raw.replace(str(identity).encode(), str(uuid.UUID(int=1)).encode()), symbols)
            m.write_bytes(b'bad')
            with self.assertRaises(ValueError):
                load_kernel_symbols(m)

    def test_observed_marker_diff(self):
        raw = (b'ELDEN-PRESENT: sample nowUs=100\nELDEN-METAL-ROW: 00 abcd\n'
               b'ELDEN-METAL-ROW: 01 abc\nELDEN-PRESENT: end\n'
               b'ELDEN-PRESENT: sample nowUs=200\nELDEN-METAL-ROW: 00 abcdef\n'
               b'ELDEN-PRESENT: end\nELDEN-PRESENT: sample nowUs=300\n'
               b'ELDEN-METAL-ROW: 00 abcdef\nELDEN-PRESENT: end\n')
        p = table_marker_estimate(raw)
        self.assertEqual([r['marker_calls_from_observed_diff'] for r in p], [6,5,0])
        self.assertEqual([r['changed_rows'] for r in p], [2,2,0])
        self.assertTrue(p[0]['initial_snapshot'])


if __name__ == '__main__':
    unittest.main()
