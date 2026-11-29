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


if __name__ == '__main__':
    unittest.main()
