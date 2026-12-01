"""Reject malformed linker records and verify independently relocated references."""
import struct
from types import SimpleNamespace
import unittest

from fileset_layout import split_references, encode_uleb, relocate_native, relocate_original_stubs, Layout
from kc_image import signed


def records(groups):
    result = bytearray(b'\x7f') + encode_uleb(len(groups))
    for source, target, targets in groups:
        for value in (source, target, len(targets)):
            result.extend(encode_uleb(value))
        for delta, kinds in targets:
            for value in (delta, len(kinds)):
                result.extend(encode_uleb(value))
            for kind, deltas in kinds:
                for value in (kind, len(deltas), *deltas):
                    result.extend(encode_uleb(value))
    return bytes(result)


def image_fixture(blob):
    return SimpleNamespace(data=struct.pack('<4I', 0x1e, 16, 16, len(blob))+blob,
                           command=lambda _: (0, 16), sections=[{}, {}])


class SplitSegmentTests(unittest.TestCase):
    def test_native_data_extends_into_vacated_writable_metadata(self):
        def fixture(native_size=0x10000, info_prot=3, extra=()):
            layout = Layout.__new__(Layout)
            commands = bytearray(144)
            struct.pack_into('<III', commands, 56, 3, 3, 0)
            struct.pack_into('<II', commands, 128, info_prot, info_prot)
            layout.cache = SimpleNamespace(base=0x10000, data=commands)
            layout.roots = {
                '__DATA': dict(va=0x30000, fileoff=0x20000, size=0x10000, filesize=0x10000, command_offset=0),
                '__PRELINK_INFO': dict(va=0x20000, fileoff=0x10000, size=0x10000, filesize=0x10000, command_offset=72),
            }
            layout.native = SimpleNamespace(segments=[dict(name='__DATA', size=native_size)])
            layout.occupied = [(0x38000, 0x3c000), *extra]
            layout.placements = {}
            return layout

        layout = fixture()
        layout.place_data(0x24000)
        self.assertEqual(layout.placements['__DATA'], 0x28000)
        data = layout.roots['__DATA']
        self.assertEqual((data['va'], data['fileoff'], data['size'], data['filesize']),
                         (0x28000, 0x18000, 0x18000, 0x18000))
        self.assertEqual(data['va'] + data['size'], 0x40000)
        fits = fixture(native_size=0x8000)
        fits.place_data(0x24000)
        self.assertEqual(fits.placements['__DATA'], 0x30000)
        for rejected, code_end in ((fixture(info_prot=1), 0x24000), (fixture(), 0x2c000),
                                   (fixture(extra=[(0x2c000, 0x30000)]), 0x24000)):
            with self.assertRaisesRegex(ValueError, 'overlapping a protected range'):
                rejected.place_data(code_end)
            self.assertEqual(rejected.roots['__DATA']['va'], 0x30000)

    def original_stub(self, target=0x8000, moved=0x20000, branch_target=None):
        stub = 0x1000
        actual = target if branch_target is None else branch_target
        blob = struct.pack('<2I', 0xd503245f, 0x14000000 | (((actual-stub-4)//4) & 0x3ffffff))
        native = SimpleNamespace(symbols=lambda: {stub: ['_constructor']},
                                 absolute_symbols=lambda: {'_constructor.original': target,
                                                           '_metaclass': 0x9000},
                                 read=lambda a, n: blob)
        return SimpleNamespace(native=native, cache=SimpleNamespace(base=0),
                               retained_code=[(0x8000, 0x9000, 'kept.kext')],
                               translate=lambda a: moved + a - stub)

    def test_absolute_original_branch_keeps_target_when_native_text_moves(self):
        for moved in (0x4000, 0x20000):
            output = bytearray(0x21000)
            records = relocate_original_stubs(output, self.original_stub(moved=moved))
            word, = struct.unpack_from('<I', output, moved + 4)
            self.assertEqual(moved + 4 + signed(word & 0x3ffffff, 26) * 4, 0x8000)
            self.assertEqual(records, [dict(symbol='_constructor', source=hex(moved+4),
                                            target='0x8000', owner='kept.kext')])

    def test_original_branch_rejects_stale_compensation_or_omitted_component(self):
        with self.assertRaisesRegex(ValueError, 'not retained executable'):
            relocate_original_stubs(bytearray(0x21000), self.original_stub(target=0x7000))
        layout = self.original_stub()
        layout.retained_code = []
        with self.assertRaisesRegex(ValueError, 'not retained executable'):
            relocate_original_stubs(bytearray(0x21000), layout)

    def test_original_branch_checks_declared_target_and_branch_range(self):
        with self.assertRaisesRegex(ValueError, 'disagrees'):
            relocate_original_stubs(bytearray(0x21000), self.original_stub(branch_target=0x8004))
        with self.assertRaisesRegex(ValueError, 'out of range'):
            relocate_original_stubs(bytearray(), self.original_stub(moved=0x9000000))

    def test_offsets_accumulate_per_target_but_reset_per_kind(self):
        blob = records([(1, 2, [(8, [(5, [4, 12]), (6, [8, 12])]),
                               (16, [(5, [32])])])])
        self.assertEqual(list(split_references(image_fixture(blob))),
                         [(5, 1, 4, 2, 8), (5, 1, 16, 2, 8),
                          (6, 1, 8, 2, 8), (6, 1, 20, 2, 8), (5, 1, 32, 2, 24)])

    def test_truncation_overflow_invalid_kind_and_section_are_rejected(self):
        valid = records([(1, 2, [(0, [(7, [0])])])])
        for blob in (valid[:-1], b'\x7f'+b'\xff'*10, b'\x01', valid+b'\x01',
                     records([(1, 3, [])]), records([(1, 2, [(0, [(14, [0])])])])):
            with self.subTest(blob=blob), self.assertRaises(ValueError):
                list(split_references(image_fixture(blob)))

    def test_section_ordinal_distinguishes_empty_marker_from_data(self):
        layout = Layout.__new__(Layout)
        layout.native = SimpleNamespace(base=0x10000, segments=[
            dict(name='__LAST', va=0x20000, size=0),
            dict(name='__DATA', va=0x20000, size=0x4000)], sections=[
            dict(segment='__LAST', va=0x20000, size=0),
            dict(segment='__DATA', va=0x20000, size=0x100)])
        layout.placements = {'__LAST': 0x80000, '__DATA': 0xa0000}
        self.assertEqual(layout.section_address(1, 0, True), 0x80000)
        self.assertEqual(layout.section_address(2, 0, True), 0xa0000)
        self.assertEqual(layout.translate(0x20000), 0xa0000)

    def test_native_branch_relocation_checks_old_target_and_signed_range(self):
        source, target = 0x10000, 0x20000
        blob = records([(1, 2, [(0, [(7, [0])])])])
        native = image_fixture(blob)
        native.sections = [dict(va=source), dict(va=target)]
        native.fixups = lambda: {}
        word = 0x94000000 | ((target-source)//4)
        native.read = lambda a, n: struct.pack('<I', word)
        layout = SimpleNamespace(native=native, cache=SimpleNamespace(base=0),
                                 section_address=lambda i, o, new=False:
                                 ([source, target] if not new else [0x100, 0x80])[i-1]+o)
        output = bytearray(0x200)
        pointers, counts = relocate_native(output, layout)
        self.assertEqual(struct.unpack_from('<I', output, 0x100)[0], 0x97ffffe0)
        self.assertEqual(counts['kind_7'], 1)
        self.assertEqual(pointers, {})
        word ^= 1
        with self.assertRaisesRegex(ValueError, 'disagrees'):
            relocate_native(output, layout)

    def retained_data_fixture(self, instructions, second_register=9):
        source, section = 0x10000, 0x20000
        anchor = section + 0xa8
        target = 0x8000a8
        movement = 0x30000
        records_blob = records([(1, 2, [(0xa8, instructions + [(13, [8]), (2, [16])])])])
        native = image_fixture(records_blob)
        native.sections = [dict(va=source, size=32),
                           dict(segment='__DATA_CONST', name='__origdata', va=section, size=0x1000)]
        native.fixups = lambda: {source + 8: (anchor, 1, 2, 0x1111, 1),
                                 source + 16: (anchor, 0, 0, 0, 0),
                                 source + 24: (anchor, 1, 3, 0x2222, 0)}
        adrp = 0x90000000 | (4 << 5) | 9
        add = 0x91000000 | (0xa8 << 10) | (second_register << 5) | 9
        source_bytes = struct.pack('<II3Q', adrp, add, 0, 0, 0)
        native.read = lambda a, n: source_bytes[a-source:a-source+n]
        layout = SimpleNamespace(native=native, cache=SimpleNamespace(base=0),
                                 section_address=lambda i, o, new=False:
                                 [source, section][i-1] + o + (movement if new else 0),
                                 translate=lambda address: address + movement)
        return layout, bytearray(source + movement + 32), source + movement, anchor, target

    def test_retained_data_retargets_linker_references_and_preserves_authentication(self):
        layout, output, source, anchor, target = self.retained_data_fixture([(5, [0]), (6, [4])])
        pointers, counts = relocate_native(output, layout, {anchor: (target, '_foreign_data')})
        adrp, add = struct.unpack_from('<II', output, source)
        pages = signed((((adrp >> 5) & 0x7ffff) << 2) | ((adrp >> 29) & 3), 21)
        self.assertEqual((source & ~0xfff) + pages * 0x1000 + ((add >> 10) & 0xfff), target)
        self.assertEqual(pointers, {source + 8: (target, 1, 2, 0x1111, 1),
                                    source + 16: (target, 0, 0, 0, 0),
                                    source + 24: (target, 1, 3, 0x2222, 0)})
        self.assertEqual(counts['original_data_references'], 5)

    def test_retained_data_requires_review_and_coherent_page_pair(self):
        layout, output, _, anchor, target = self.retained_data_fixture([(5, [0]), (6, [4])])
        with self.assertRaisesRegex(ValueError, 'Unreviewed retained data reference'):
            relocate_native(output, layout)
        with self.assertRaisesRegex(ValueError, 'no relocation use'):
            relocate_native(output, layout, {anchor: (target, '_foreign_data'),
                                              anchor + 8: (target + 8, '_unused_data')})
        for instructions, reg, error in (([(5, [0])], 9, 'no adjacent page pair'),
                                         ([(5, [0]), (6, [4])], 8, 'different registers')):
            with self.subTest(error=error):
                layout, output, _, anchor, target = self.retained_data_fixture(instructions, reg)
                with self.assertRaisesRegex(ValueError, error):
                    relocate_native(output, layout, {anchor: (target, '_foreign_data')})



class TextPlacementTests(unittest.TestCase):
    """Native __TEXT is placed by its sections and mapped as whole 4 KiB pages below the next retained segment."""
    def layout(self, section_end, next_kext):
        layout = object.__new__(Layout)
        layout.native = SimpleNamespace(
            segments=[{'name': '__TEXT', 'va': 0x7004000, 'size': 0x1dc000, 'fileoff': 0, 'filesize': 0x1dc000},
                      {'name': '__DATA', 'va': 0x9000000, 'size': 0x8000, 'fileoff': 0x200000, 'filesize': 0x8000}],
            sections=[{'segment': '__TEXT', 'name': '__const', 'va': 0x7005a40, 'size': 0x100},
                      {'segment': '__TEXT', 'name': '__eh_frame', 'va': 0x7004000 + section_end - 0x10, 'size': 0x10},
                      {'segment': '__DATA', 'name': '__data', 'va': 0x9000000, 'size': 0x10}])
        layout.roots = {'__PRELINK_TEXT': {'va': 0x100000, 'size': 0x400000}}
        layout.occupied = [(0x100000, 0x104000), (0x104000 + next_kext, 0x300000)]
        layout.placements, layout.mapped = {}, {}
        return layout

    def place(self, layout):
        used = layout.used('__TEXT')
        layout.reserve('__TEXT', layout.hole('__PRELINK_TEXT', used))
        room = layout.room('__PRELINK_TEXT', layout.placements['__TEXT'])
        layout.mapped = {'__TEXT': min(layout.segment('__TEXT')['size'], room // 0x1000 * 0x1000)}
        return used, room

    def test_sections_fit_where_the_padded_segment_does_not(self):
        layout = self.layout(section_end=0x1d80a8, next_kext=0x1db750)
        used, room = self.place(layout)
        self.assertEqual((used, room), (0x1d80a8, 0x1db750))
        self.assertEqual(layout.placements['__TEXT'], 0x104000)
        self.assertEqual(layout.span('__TEXT'), 0x1db000)          # whole pages, below the kext
        self.assertEqual(layout.end('__TEXT'), 0x104000 + 0x1db000)
        self.assertEqual(layout.span('__DATA'), 0x8000)            # other segments keep their size
        self.assertEqual(layout.used('__DATA'), 0x10)

    def test_a_segment_with_room_keeps_its_linked_size(self):
        layout = self.layout(section_end=0x1d80a8, next_kext=0x1e0000)
        self.place(layout)
        self.assertEqual(layout.span('__TEXT'), 0x1dc000)

    def test_sections_past_the_free_run_are_refused(self):
        layout = self.layout(section_end=0x1db800, next_kext=0x1db750)
        layout.roots['__PRELINK_TEXT']['size'] = 0x200000   # nothing free after the retained kext
        with self.assertRaisesRegex(ValueError, 'No room'):
            layout.hole('__PRELINK_TEXT', layout.used('__TEXT'))

class TextSplitTests(unittest.TestCase):
    """--split-text-const: __TEXT,__const leaves the segment only when the whole segment fits no hole."""
    def layout(self, occupied=((0x10f0000, 0x10f3f00), (0x1300000, 0x1800000))):
        layout = object.__new__(Layout)
        layout.cache = SimpleNamespace(base=0x1000000 - 0x8000)
        layout.native = SimpleNamespace(
            base=0x7004000,
            segments=[{'name': '__TEXT', 'va': 0x7004000, 'size': 0x24c000, 'fileoff': 0, 'filesize': 0x24c000}],
            sections=[{'segment': '__TEXT', 'name': '__const', 'va': 0x70059e0, 'size': 0xd09f8},
                      {'segment': '__TEXT', 'name': '__cstring', 'va': 0x70d63d8, 'size': 0x170000},
                      {'segment': '__TEXT', 'name': '__eh_frame', 'va': 0x72463e0, 'size': 0x10}])
        layout.roots = {'__PRELINK_TEXT': {'va': 0x1000000, 'size': 0x800000}}
        # Default free runs: 0xf0000 at the root start, 0x20c000 after a small kext; the sections need 0x2423f0.
        layout.occupied = list(occupied)
        layout.placements, layout.mapped = {}, {}
        return layout

    def test_without_the_option_nothing_changes(self):
        with self.assertRaisesRegex(ValueError, 'No room for 0x2423f0 bytes'):
            self.layout().place_text()
        self.assertIsNone(self.layout().text_split)

    def test_const_moves_and_the_rest_moves_down_by_whole_pages(self):
        layout = self.layout()
        layout.place_text(split_text_const=True)
        self.assertEqual(layout.text_split['shift'], 0xd0000)
        self.assertEqual(layout.placements['__TEXT'], 0x10f4000)             # the rest: 0x1723f0 bytes in the second run
        self.assertEqual(layout.text_split['address'], 0x10019e0)            # __const: first run, same page offset
        self.assertEqual(layout.span('__TEXT'), 0x17c000)
        self.assertEqual(layout.translate(0x7004010), 0x10f4010)              # header
        self.assertEqual(layout.translate(0x70059e0 + 8), 0x10019e8)          # __const
        self.assertEqual(layout.translate(0x70d63d8), 0x10f63d8)              # __cstring, 0xd0000 lower
        self.assertEqual(layout.section_address(1, 0xd09f8, True), 0x10019e0 + 0xd09f8)   # end of __const stays with it
        self.assertEqual(layout.section_address(2, 0, True), 0x10f63d8)
        self.assertEqual(layout.section_address(0, 0x20, True), 0x10f4020)
        for ordinal in (0, 1, 2, 3):
            self.assertEqual(layout.section_delta(ordinal) % 0x4000, 0)
        base = layout.cache.base
        self.assertEqual(layout.text_pieces(), [(0, 0x19e0, 0x10f4000 - base),
                                                (0x19e0, 0xd23d8, 0x10019e0 - base),
                                                (0xd23d8, 0x24c000, 0x10f63d8 - base)])
        self.assertEqual(layout.file(0x19e0, 0x10), 0x10019e0 - base)
        with self.assertRaisesRegex(ValueError, 'crosses the __TEXT split'):
            layout.file(0x19d0, 0x20)

    def test_const_hole_avoids_the_rest_of_text(self):
        # Runs: 0x180000 (holds the rest, or __const, not both), then 0xdc000.
        layout = self.layout([(0x1180000, 0x1184000), (0x1260000, 0x1800000)])
        layout.place_text(split_text_const=True)
        self.assertEqual(layout.placements['__TEXT'], 0x1000000)
        self.assertEqual(layout.pieces, [(0x11859e0, 0x11859e0 + 0xd09f8)])
        self.assertEqual(layout.span('__TEXT'), 0x17c000)
        self.assertLessEqual(layout.placements['__TEXT'] + layout.span('__TEXT'), 0x1180000)

    def test_no_hole_for_const_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'No room for 0xd23d8 bytes'):
            self.layout([(0x1180000, 0x1184000), (0x1250000, 0x1800000)]).place_text(split_text_const=True)


def _pack_segment(name, va, size, fileoff, filesize, maxprot, initprot, sections=()):
    cmdsize = 72 + 80 * len(sections)
    blob = bytearray(struct.pack('<II16sQQQQIIII', 0x19, cmdsize, name.encode().ljust(16, b'\0'),
                                 va, size, fileoff, filesize, maxprot, initprot, len(sections), 0))
    for sname, segname, sva, ssize, soff in sections:
        blob.extend(struct.pack('<16s16sQQIIIIIIII',
                                sname.encode().ljust(16, b'\0'), segname.encode().ljust(16, b'\0'),
                                sva, ssize, soff, 0, 0, 0, 0, 0, 0, 0))
    return bytes(blob)


def _pack_unixthread(pc):
    blob = bytearray(288)
    struct.pack_into('<IIII', blob, 0, 0x5, 288, 6, 68)
    struct.pack_into('<Q', blob, 272, pc)
    return bytes(blob)


def _pack_fileset_entry(name, va, fileoff):
    raw_name = name.encode() + b'\0'
    cmdsize = (32 + len(raw_name) + 7) & ~7
    blob = bytearray(cmdsize)
    struct.pack_into('<IIQQII', blob, 0, 0x80000035, cmdsize, va, fileoff, 32, 0)
    blob[32:32 + len(raw_name)] = raw_name
    return bytes(blob)


def _build_macho(filetype, commands, size=None):
    payload = b''.join(commands)
    header = struct.pack('<8I', 0xfeedfacf, 0x100000c, 0xc0000002, filetype, len(commands), len(payload), 0, 0)
    buf = bytearray(size if size is not None else max(0x4000, 32 + len(payload)))
    buf[:32 + len(payload)] = header + payload
    return buf


class ExpandNativeSegmentsTests(unittest.TestCase):
    """--expand-native-segments: Tier 1 (ROOT __KRN_DATA) and Tier 2 (+ ROOT __KRN_TEXT_EXEC)."""

    def _make_images(self, te_size=0x8000, kld_size=0x4000, data_size=0x8000,
                     data_prot=3, data_nsects=0, extra_kext_data=None, full_bytes=True):
        """Construct a minimal valid MH_FILESET cache and MH_EXECUTE native kernel."""
        from kc_image import Image
        base = 0xfffffff007004000
        # Compact root geometry (every segment fileoff == va - base):
        # __TEXT:          0x00000..0x04000 (header)
        # __PRELINK_TEXT:  0x04000..0x18000 (kext header at 0x04000..0x08000, free hole 0x08000..0x18000)
        # __DATA_CONST:    0x18000..0x24000 (native gets 0x18000..0x20000, kext at 0x20000..0x24000)
        # __TEXT_EXEC:     0x24000..0x34000 (kept kext 0x24000..0x28000 -> code_start = base + 0x28000)
        # __TEXT_BOOT_EXEC:0x34000..0x38000 (popped)
        # __PRELINK_INFO:  0x38000..0x3c000 (relocated)
        # __DATA:          0x3c000..0x54000 (old kernel data 0x3c000..0x4c000 -> 0x10000 room; kept kext 0x4c000..0x54000)
        # __LINKEDIT:      0x54000..0x58000
        # => old code room (data.va - code_start) = 0x3c000 - 0x28000 = 0x14000 (max __TEXT_EXEC = 0x10000 with 0x4000 __KLD)
        # => tier1 code room (first_kext_data - code_start) = 0x4c000 - 0x28000 = 0x24000 (max __TEXT_EXEC = 0x20000)
        # => old data room (first_kext_data - data.va) = 0x4c000 - 0x3c000 = 0x10000
        total_cache = 0x58000
        data_sections = (('__dummy', '__DATA', base + 0x3c000, 0x10, 0x3c000),) if data_nsects else ()
        root_cmds = [
            _pack_segment('__TEXT', base, 0x4000, 0, 0x4000, 1, 1),
            _pack_segment('__PRELINK_TEXT', base + 0x4000, 0x14000, 0x4000, 0x14000, 1, 1),
            _pack_segment('__DATA_CONST', base + 0x18000, 0xc000, 0x18000, 0xc000, 1, 1),
            _pack_segment('__TEXT_EXEC', base + 0x24000, 0x10000, 0x24000, 0x10000, 5, 5),
            _pack_segment('__TEXT_BOOT_EXEC', base + 0x34000, 0x4000, 0x34000, 0x4000, 5, 5),
            _pack_segment('__PRELINK_INFO', base + 0x38000, 0x4000, 0x38000, 0x4000, 3, 3),
            _pack_segment('__DATA', base + 0x3c000, 0x18000, 0x3c000, 0x18000, data_prot, data_prot, data_sections),
            _pack_segment('__LINKEDIT', base + 0x54000, 0x4000, 0x54000, 0x4000, 1, 1),
            _pack_fileset_entry('com.apple.kernel', base + 0x8000, 0x8000),
            _pack_fileset_entry('com.example.kept', base + 0x4000, 0x4000),
            _pack_unixthread(base + 0x28000),
        ]
        cache_buf = _build_macho(12, root_cmds, size=total_cache)
        # Fill donor vacated area (0x28000..0x4c000) with sentinel bytes to verify zeroing.
        cache_buf[0x28000:0x4c000] = b'\xa5' * (0x4c000 - 0x28000)
        # Fill retained kext code (0x24000..0x28000) and data (0x4c000..0x54000) with distinct sentinels.
        cache_buf[0x24000:0x28000] = b'\x5a' * 0x4000
        cache_buf[0x4c000:0x54000] = b'\x3c' * 0x8000
        # Build retained kext Mach-O at offset 0x4000.
        kext_data_va = base + 0x4c000 if extra_kext_data is None else base + extra_kext_data
        kext_data_off = kext_data_va - base
        kext_cmds = [
            _pack_segment('__TEXT', base + 0x4000, 0x4000, 0x4000, 0x4000, 1, 1),
            _pack_segment('__DATA_CONST', base + 0x20000, 0x4000, 0x20000, 0x4000, 1, 1),
            _pack_segment('__TEXT_EXEC', base + 0x24000, 0x4000, 0x24000, 0x4000, 5, 5),
            _pack_segment('__DATA', kext_data_va, 0x4000, kext_data_off, 0x4000, 3, 3),
        ]
        kext_hdr = _build_macho(11, kext_cmds, size=0x1000)
        cache_buf[0x4000:0x5000] = kext_hdr
        # Minimal donor kernel entry at 0x8000.
        old_kern_hdr = _build_macho(2, [_pack_segment('__TEXT', base + 0x8000, 0x4000, 0x8000, 0x4000, 1, 1)], size=0x1000)
        cache_buf[0x8000:0x9000] = old_kern_hdr

        # Build native kernel Mach-O.
        nbase = base
        off = 0
        def next_seg(name, sz, maxprot, initprot, file_backed=True, sections=()):
            nonlocal off
            foff = off if (sz and file_backed) else 0
            fsz = sz if (sz and file_backed) else 0
            va = nbase + off
            if sz:
                off += sz
            return _pack_segment(name, va, sz, foff, fsz, maxprot, initprot, sections), va, foff, fsz

        native_cmds = []
        cmd, te_va_text, _, _ = next_seg('__TEXT', 0x4000, 1, 1, True, (('__const', '__TEXT', nbase + 0x1000, 0x100, 0x1000),))
        native_cmds.append(cmd)
        cmd, _, _, _ = next_seg('__DATA_CONST', 0x4000, 1, 1)
        native_cmds.append(cmd)
        cmd, _, _, _ = next_seg('__LASTDATA_CONST', 0x4000, 1, 1)
        native_cmds.append(cmd)
        cmd, te_va, te_off, _ = next_seg('__TEXT_EXEC', te_size, 5, 5)
        native_cmds.append(cmd)
        cmd, kld_va, kld_off, _ = next_seg('__KLD', kld_size, 5, 5)
        native_cmds.append(cmd)
        native_cmds.append(_pack_segment('__LAST', kld_va + kld_size, 0, 0, 0, 5, 5))
        cmd, _, _, _ = next_seg('__KLDDATA', 0x4000, 3, 3)
        native_cmds.append(cmd)
        # Native __DATA has filesize < vmsize (zero-filled BSS tail), just like real XNU!
        data_va, data_off = nbase + off, off
        data_fsz = min(data_size, 0x4000)
        off += data_size
        native_cmds.append(_pack_segment('__DATA', data_va, data_size, data_off, data_fsz, 3, 3))
        cmd, _, _, _ = next_seg('__BOOTDATA', 0x4000, 3, 3)
        native_cmds.append(cmd)
        native_cmds.append(_pack_segment('__PRELINK_DATA', nbase + off, 0, 0, 0, 3, 3))
        native_cmds.append(_pack_segment('__PLK_TEXT_EXEC', nbase + off, 0, 0, 0, 3, 3))
        cmd, _, _, _ = next_seg('__LINKINFO', 0x4000, 1, 1)
        native_cmds.append(cmd)
        cmd, _, _, _ = next_seg('__LINKEDIT', 0x4000, 1, 1)
        native_cmds.append(cmd)
        native_cmds.append(_pack_unixthread(te_va))

        native_buf = _build_macho(2, native_cmds, size=off if full_bytes else 0x4000)
        if full_bytes:
            native_buf[te_off:te_off + 16] = b'NATIVE_TEXT_EXEC'
            native_buf[kld_off:kld_off + 10] = b'NATIVE_KLD'
            native_buf[data_off:data_off + 11] = b'NATIVE_DATA'

        cache = Image(bytes(cache_buf))
        native = Image(bytes(native_buf))
        return cache, native, base

    def test_default_flag_false_preserves_existing_behavior_and_rejects_overflow(self):
        cache, native, base = self._make_images(te_size=0x8000, data_size=0x8000)
        l_default = Layout(cache, native, {'com.example.kept'})
        l_optin = Layout(cache, native, {'com.example.kept'}, expand_native_segments=True)
        # When everything fits in-place, expand_native_segments=True produces the exact same layout.
        self.assertFalse(l_default.relocated_data)
        self.assertFalse(l_default.relocated_code)
        self.assertEqual(l_default.vacated, [])
        self.assertEqual(l_default.placements, l_optin.placements)
        self.assertEqual(l_default.roots, l_optin.roots)
        self.assertEqual(l_default.placements['__PRELINK_DATA'], l_default.end('__DATA'))
        self.assertNotIn('__KRN_DATA', l_default.roots)
        self.assertNotIn('__KRN_TEXT_EXEC', l_default.roots)

        # Overflow without the flag is still refused with the original error.
        cache_ov, native_ov, _ = self._make_images(te_size=0x14000, data_size=0x8000)
        with self.assertRaisesRegex(ValueError, 'Native code would collide with collection data'):
            Layout(cache_ov, native_ov, {'com.example.kept'}, expand_native_segments=False)

    def test_tier1_expands_text_exec_and_appends_krn_data_and_zeros_vacated(self):
        from fileset_segmented import SegmentedEmit
        from kc_image import Image
        # te_size=0x18000 + kld=0x4000 = 0x1c000 > old room 0x14000, <= tier1 room 0x24000;
        # data_size=0x14000 > old data room 0x10000.
        cache, native, base = self._make_images(te_size=0x18000, data_size=0x14000)
        layout = Layout(cache, native, {'com.example.kept'}, expand_native_segments=True)
        code_start = base + 0x28000
        first_kext_data = base + 0x4c000
        self.assertTrue(layout.relocated_data)
        self.assertFalse(layout.relocated_code)
        self.assertEqual(layout.placements['__TEXT_EXEC'], code_start)
        self.assertEqual(layout.placements['__KLD'], code_start + 0x18000)
        self.assertEqual(layout.placements['__LAST'], code_start + 0x1c000)
        self.assertEqual(layout.roots['__TEXT_EXEC']['size'], (code_start + 0x1c000) - (base + 0x24000))
        self.assertEqual(layout.roots['__DATA']['va'], first_kext_data)
        self.assertEqual(layout.roots['__DATA']['fileoff'], first_kext_data - base)
        self.assertEqual(layout.roots['__DATA']['size'], 0x8000)
        self.assertEqual(layout.roots['__DATA']['filesize'], 0x8000)
        self.assertEqual(layout.placements['__PRELINK_DATA'], first_kext_data)
        self.assertIn('__KRN_DATA', layout.roots)
        self.assertNotIn('__KRN_TEXT_EXEC', layout.roots)
        self.assertEqual(layout.roots['__KRN_DATA']['va'], layout.placements['__DATA'])
        self.assertEqual(layout.roots['__KRN_DATA']['size'], 0x14000)
        self.assertEqual(layout.roots['__KRN_DATA']['filesize'], 0x14000)
        self.assertGreaterEqual(layout.roots['__KRN_DATA']['va'],
                                layout.roots['__BOOTDATA']['va'] + layout.roots['__BOOTDATA']['size'])
        self.assertEqual(layout.vacated, [(code_start + 0x1c000, first_kext_data)])

        # Verify SegmentedEmit zeros vacated bytes, preserves kext bytes, and writes prot=3/3 __KRN_DATA.
        emit = SegmentedEmit(cache, native, {}, {'com.example.kept'})
        emit.expand_native_segments = True
        emit.place_kernel()
        emit.fixups_at, emit.fixups_size = emit.layout.table_begin, 0
        emit.patch_headers()
        vac_lo, vac_hi = (code_start + 0x1c000) - base, first_kext_data - base
        self.assertEqual(emit.data[vac_lo:vac_hi], bytes(vac_hi - vac_lo))
        self.assertEqual(emit.data[0x24000:0x28000], b'\x5a' * 0x4000)   # retained kext code intact
        self.assertEqual(emit.data[0x4c000:0x54000], b'\x3c' * 0x8000)   # retained kext data intact
        krn_data_off = layout.roots['__KRN_DATA']['fileoff']
        self.assertEqual(emit.data[krn_data_off:krn_data_off + 11], b'NATIVE_DATA')
        self.assertEqual(emit.data[krn_data_off + 0x4000:krn_data_off + 0x14000], bytes(0x10000))
        out_img = Image(bytes(emit.data))
        krn_data_seg = next(s for s in out_img.segments if s['name'] == '__KRN_DATA')
        maxprot, initprot, nsects, flags = struct.unpack_from('<IIII', out_img.data, krn_data_seg['command_offset'] + 56)
        self.assertEqual((maxprot, initprot, nsects, flags), (3, 3, 0, 0))

    def test_tier1_triggered_by_data_overflow_alone(self):
        # Code fits before old data.va (0x8000+0x4000=0xc000 <= 0x14000), but __DATA overflows (0x14000 > 0x10000).
        cache, native, base = self._make_images(te_size=0x8000, data_size=0x14000)
        layout = Layout(cache, native, {'com.example.kept'}, expand_native_segments=True)
        self.assertTrue(layout.relocated_data)
        self.assertFalse(layout.relocated_code)
        self.assertIn('__KRN_DATA', layout.roots)
        self.assertNotIn('__KRN_TEXT_EXEC', layout.roots)
        self.assertEqual(layout.vacated, [(base + 0x28000 + 0xc000, base + 0x4c000)])
        self.assertEqual(layout.placements['__PRELINK_DATA'], base + 0x4c000)

    def test_tier2_relocates_both_data_and_text_exec_with_prot_5_5_and_zeros_gap(self):
        from fileset_segmented import SegmentedEmit
        from kc_image import Image
        # te_size=0x28000 + kld=0x4000 = 0x2c000 > tier1 room 0x24000 -> Tier 2!
        cache, native, base = self._make_images(te_size=0x28000, data_size=0x14000)
        layout = Layout(cache, native, {'com.example.kept'}, expand_native_segments=True)
        code_start = base + 0x28000
        first_kext_data = base + 0x4c000
        self.assertTrue(layout.relocated_data)
        self.assertTrue(layout.relocated_code)
        self.assertEqual(layout.roots['__TEXT_EXEC']['size'], code_start - (base + 0x24000))
        self.assertEqual(layout.roots['__TEXT_EXEC']['filesize'], 0x4000)
        self.assertEqual(layout.roots['__DATA']['va'], first_kext_data)
        self.assertEqual(layout.placements['__PRELINK_DATA'], first_kext_data)
        self.assertIn('__KRN_DATA', layout.roots)
        self.assertIn('__KRN_TEXT_EXEC', layout.roots)
        krn_code = layout.roots['__KRN_TEXT_EXEC']
        self.assertGreaterEqual(krn_code['va'],
                                layout.roots['__KRN_DATA']['va'] + layout.roots['__KRN_DATA']['size'])
        self.assertEqual(layout.placements['__TEXT_EXEC'], krn_code['va'])
        self.assertEqual(layout.placements['__KLD'], krn_code['va'] + 0x28000)
        self.assertEqual(layout.placements['__LAST'], krn_code['va'] + 0x2c000)
        self.assertEqual((krn_code['size'], krn_code['filesize']), (0x2c000, 0x2c000))
        self.assertEqual(layout.vacated, [(code_start, first_kext_data)])

        emit = SegmentedEmit(cache, native, {}, {'com.example.kept'})
        emit.expand_native_segments = True
        emit.place_kernel()
        emit.fixups_at, emit.fixups_size = emit.layout.table_begin, 0
        emit.patch_headers()
        self.assertEqual(emit.data[0x28000:0x4c000], bytes(0x4c000 - 0x28000))  # entire vacated gap zeroed
        self.assertEqual(emit.data[0x24000:0x28000], b'\x5a' * 0x4000)          # retained kext code intact
        self.assertEqual(emit.data[0x4c000:0x54000], b'\x3c' * 0x8000)          # retained kext data intact
        krn_code_off = krn_code['fileoff']
        self.assertEqual(emit.data[krn_code_off:krn_code_off + 16], b'NATIVE_TEXT_EXEC')
        self.assertEqual(emit.data[krn_code_off + 0x28000:krn_code_off + 0x28000 + 10], b'NATIVE_KLD')
        out_img = Image(bytes(emit.data))
        krn_data_seg = next(s for s in out_img.segments if s['name'] == '__KRN_DATA')
        krn_code_seg = next(s for s in out_img.segments if s['name'] == '__KRN_TEXT_EXEC')
        self.assertEqual(struct.unpack_from('<IIII', out_img.data, krn_data_seg['command_offset'] + 56), (3, 3, 0, 0))
        self.assertEqual(struct.unpack_from('<IIII', out_img.data, krn_code_seg['command_offset'] + 56), (5, 5, 0, 0))

    def test_exact_24b156_ceiling_thresholds_tier1_and_tier2(self):
        # Verify exact 24B156 ceiling math: old __TEXT_EXEC=0xb90000, Tier 1=0xd78000, Tier 2>0xd78000, __DATA=0x250000.
        from kc_image import Image
        base = 0xfffffff007004000
        # Build header-only cache with exact 24B156 root offsets.
        root_cmds = [
            _pack_segment('__TEXT', base, 0x8000, 0, 0x8000, 1, 1),
            _pack_segment('__PRELINK_TEXT', base + 0x8000, 0xdec000, 0x8000, 0xdec000, 1, 1),
            _pack_segment('__DATA_CONST', base + 0xdf4000, 0x6d4000, 0xdf4000, 0x6d4000, 1, 1),
            _pack_segment('__TEXT_EXEC', base + 0x1514000, 0x30f8000, 0x1514000, 0x30f8000, 5, 5),
            _pack_segment('__TEXT_BOOT_EXEC', base + 0x460c000, 0x8000, 0x460c000, 0x8000, 5, 5),
            _pack_segment('__PRELINK_INFO', base + 0x4614000, 0x274000, 0x4614000, 0x274000, 3, 3),
            _pack_segment('__DATA', base + 0x4888000, 0x35c000, 0x4888000, 0x35c000, 3, 3),
            _pack_segment('__LINKEDIT', base + 0x4be4000, 0xc8000, 0x4be4000, 0xc8000, 1, 1),
            _pack_fileset_entry('com.apple.kernel', base + 0x8000, 0x8000),
            _pack_fileset_entry('com.example.kept', base + 0x10000, 0x10000),
        ]
        cache_buf = _build_macho(12, root_cmds, size=0x14000)
        # Kept kext ends at 0xfffffff00acf8000 in __TEXT_EXEC and starts at 0xfffffff00ba74000 in __DATA.
        kext_cmds = [
            _pack_segment('__TEXT', base + 0x10000, 0x4000, 0x10000, 0x4000, 1, 1),
            _pack_segment('__DATA_CONST', base + 0x1200000, 0x4000, 0x1200000, 0x4000, 1, 1),
            _pack_segment('__TEXT_EXEC', base + 0x1514000, 0x27e0000, 0x1514000, 0x27e0000, 5, 5),
            _pack_segment('__DATA', 0xfffffff00ba74000, 0x4000, 0xfffffff00ba74000 - base, 0x4000, 3, 3),
        ]
        cache_buf[0x10000:0x11000] = _build_macho(11, kext_cmds, size=0x1000)
        cache = Image(bytes(cache_buf))

        def make_native(te_size, data_size):
            cmds = [
                _pack_segment('__TEXT', base, 0x4000, 0, 0x4000, 1, 1),
                _pack_segment('__DATA_CONST', base + 0x4000, 0x4000, 0x4000, 0x4000, 1, 1),
                _pack_segment('__LASTDATA_CONST', base + 0x8000, 0x4000, 0x8000, 0x4000, 1, 1),
                _pack_segment('__TEXT_EXEC', base + 0xc000, te_size, 0xc000, te_size, 5, 5),
                _pack_segment('__KLD', base + 0xc000 + te_size, 0x4000, 0xc000 + te_size, 0x4000, 5, 5),
                _pack_segment('__LAST', base + 0x10000 + te_size, 0, 0, 0, 5, 5),
                _pack_segment('__KLDDATA', base + 0x10000 + te_size, 0x4000, 0x10000 + te_size, 0x4000, 3, 3),
                _pack_segment('__DATA', base + 0x14000 + te_size, data_size, 0x14000 + te_size, 0x4000, 3, 3),
                _pack_segment('__BOOTDATA', base + 0x14000 + te_size + data_size, 0x4000, 0, 0x4000, 3, 3),
                _pack_segment('__PRELINK_DATA', base + 0x18000 + te_size + data_size, 0, 0, 0, 3, 3),
                _pack_segment('__LINKINFO', base + 0x18000 + te_size + data_size, 0x4000, 0, 0x4000, 1, 1),
                _pack_segment('__LINKEDIT', base + 0x1c000 + te_size + data_size, 0x4000, 0, 0x4000, 1, 1),
            ]
            return Image(bytes(_build_macho(2, cmds, size=0x4000)))

        # Tier 1: __TEXT_EXEC=0xb94000 and 0xd78000 (exact Tier 1 ceiling), __DATA=0x250000
        for te_size in (0xb94000, 0xd00000, 0xd78000):
            lay = Layout(cache, make_native(te_size, 0x250000), {'com.example.kept'}, expand_native_segments=True)
            self.assertTrue(lay.relocated_data)
            self.assertFalse(lay.relocated_code)
            self.assertEqual(lay.placements['__TEXT_EXEC'], 0xfffffff00acf8000)
            self.assertEqual(lay.roots['__DATA']['va'], 0xfffffff00ba74000)
            self.assertEqual(lay.placements['__PRELINK_DATA'], 0xfffffff00ba74000)
            self.assertIn('__KRN_DATA', lay.roots)
            self.assertNotIn('__KRN_TEXT_EXEC', lay.roots)
            if te_size == 0xd78000:
                self.assertEqual(lay.vacated, [])
            else:
                self.assertEqual(lay.vacated, [(0xfffffff00acf8000 + te_size + 0x4000, 0xfffffff00ba74000)])

        # Tier 2: __TEXT_EXEC=0xe00000 > 0xd78000
        lay2 = Layout(cache, make_native(0xe00000, 0x250000), {'com.example.kept'}, expand_native_segments=True)
        self.assertTrue(lay2.relocated_data)
        self.assertTrue(lay2.relocated_code)
        self.assertEqual(lay2.roots['__TEXT_EXEC']['va'] + lay2.roots['__TEXT_EXEC']['size'], 0xfffffff00acf8000)
        self.assertEqual(lay2.roots['__DATA']['va'], 0xfffffff00ba74000)
        self.assertEqual(lay2.placements['__PRELINK_DATA'], 0xfffffff00ba74000)
        self.assertIn('__KRN_DATA', lay2.roots)
        self.assertIn('__KRN_TEXT_EXEC', lay2.roots)
        self.assertEqual(lay2.roots['__KRN_TEXT_EXEC']['size'], 0xe04000)
        self.assertEqual(lay2.vacated, [(0xfffffff00acf8000, 0xfffffff00ba74000)])

    def test_expand_rejects_violated_data_invariants(self):
        for kwargs in (dict(data_prot=1), dict(data_nsects=1)):
            cache, native, _ = self._make_images(te_size=0x18000, data_size=0x14000, **kwargs)
            with self.assertRaisesRegex(ValueError, 'Cannot expand native segments'):
                Layout(cache, native, {'com.example.kept'}, expand_native_segments=True)
        # Occupied range overlapping [code_start, old data.va) (e.g. a kext using vacated __PRELINK_INFO).
        cache, native, _ = self._make_images(te_size=0x18000, data_size=0x14000, extra_kext_data=0x38000)
        with self.assertRaisesRegex(ValueError, 'Cannot expand native segments'):
            Layout(cache, native, {'com.example.kept'}, expand_native_segments=True)


if __name__ == '__main__':
    unittest.main()
