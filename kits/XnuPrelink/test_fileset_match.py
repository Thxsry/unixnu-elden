"""Require table identity and the full PAC layout before matching virtual methods."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

from fileset_match import Matcher, reviewed_fixture_files
from kc_image import Image, LC_UUID, MH_DSYM, MH_EXECUTE


class ReviewedFixtureTests(unittest.TestCase):
    def test_native_pin_only_adds_reviews_for_the_exact_link(self):
        donor = dict(kernelcache_sha256='a' * 64, entry='com.apple.kernel')
        qualified = dict(donor, native_sha256='b' * 64)
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            generic = directory / 'fileset-a-symbols.json'
            exact = directory / 'fileset-b-symbols.json'
            for path, inputs in ((generic, donor), (exact, qualified)):
                path.write_text(json.dumps(dict(inputs=inputs, functions=[])))

            def selected(inputs):
                return [path for path, _ in reviewed_fixture_files(inputs, directory)]

            self.assertEqual(selected(qualified), [generic, exact])
            self.assertEqual(selected(dict(donor, native_sha256='c' * 64)), [generic])
            self.assertEqual(selected(donor), [generic])
            self.assertEqual(selected(dict(qualified, kernelcache_sha256='d' * 64)), [])


def side(base, targets, diversities, *, extra=()):
    fixups = {base + 16 + 8 * i: (target, 1, 0, diversity, 1)
              for i, (target, diversity) in enumerate(zip(targets, diversities))}
    for other in extra:
        fixups.update({other + 16 + 8 * i: value for i, value in enumerate(fixups.values())})
    def read(address, length):
        if address in (base, *extra) and length == 16:
            return bytes(16)
        raise ValueError('not backed')
    return SimpleNamespace(fixups=fixups, image=SimpleNamespace(read=read),
                           symbol_names={base: ['__ZTV7Example']},
                           in_exec=lambda address: address in targets,
                           in_mapped=lambda address: base <= address < base + 0x800)


class ReferenceDebugSymbolsTests(unittest.TestCase):
    def image(self, kind, uuid, *, subtype=2):
        image = Image.__new__(Image)
        image.kind, image.at = kind, 0
        image.data = b'\0' * 8 + subtype.to_bytes(4, 'little') + b'\0' * 28 + uuid
        image.commands = [(LC_UUID, 32, 24)]
        image.sections = [{'segment': '__TEXT_EXEC', 'name': '__text', 'va': 0x1000, 'size': 0x100}]
        return image

    def test_matching_companion_adds_symbols_from_matching_sections(self):
        uuid = bytes(range(16))
        reference = self.image(MH_EXECUTE, uuid)
        debug = self.image(MH_DSYM, uuid)
        reference.symbols = lambda: {0x1010: ['_existing']}
        debug.symbols = lambda: {0x1010: ['_existing', '_alias'], 0x1020: ['_local'], 0x2000: ['_outside']}
        self.assertEqual(reference.symbols_with_debug(debug),
                         {0x1010: ['_alias', '_existing'], 0x1020: ['_local']})
        debug.sections[0]['size'] -= 1
        self.assertEqual(reference.symbols_with_debug(debug), {0x1010: ['_existing']})

    def test_companion_rejects_mismatched_uuid_architecture_or_kind(self):
        uuid = bytes(range(16))
        reference = self.image(MH_EXECUTE, uuid)
        for debug in (self.image(MH_DSYM, uuid[::-1]), self.image(MH_DSYM, uuid, subtype=0),
                      self.image(MH_EXECUTE, uuid)):
            with self.subTest(kind=debug.kind, uuid=debug.uuid()), self.assertRaisesRegex(ValueError, 'UUID and architecture'):
                reference.symbols_with_debug(debug)


class VtableMatchingTests(unittest.TestCase):
    def test_named_table_matches_slots_with_duplicate_global_discriminators(self):
        matcher = Matcher(side(0x1000, [0x9000, 0x9010], [5, 6]),
                          side(0x2000, [0xa000, 0xa010], [5, 6]))
        self.assertEqual(matcher.anchor_vtables({0x1000: (0x2000, 'refs')}), 2)
        self.assertEqual(matcher.pairs, {0x9000: 0xa000, 0x9010: 0xa010})
        self.assertEqual(matcher.anchor_vtables({0x1000: (0x2000, 'refs')}), 0)

    def test_matching_prefix_does_not_accept_changed_slot_or_extent(self):
        for targets, diversities in (([0xa000, 0xa010], [5, 7]),
                                     ([0xa000, 0xa010, 0xa020], [5, 6, 7])):
            matcher = Matcher(side(0x1000, [0x9000, 0x9010], [5, 6]),
                              side(0x2000, targets, diversities))
            self.assertEqual(matcher.anchor_vtables({0x1000: (0x2000, 'refs')}), 0)
            self.assertFalse(matcher.pairs)

    def test_table_location_requires_two_distinct_methods(self):
        matcher = Matcher(side(0x1000, [0x9000, 0x9010], [5, 6]),
                          side(0x2000, [0xa000, 0xa010], [5, 6]))
        known = {}
        matcher.bind(0x9000, 0xa000, 'shape')
        self.assertEqual(matcher.pair_vtables(known), 0)
        matcher.bind(0x9010, 0xa010, 'shape')
        self.assertEqual(matcher.pair_vtables(known), 1)
        self.assertEqual(known, {0x1000: (0x2000, 'vtable-layout')})

    def test_shared_inherited_methods_do_not_choose_between_identical_tables(self):
        matcher = Matcher(side(0x1000, [0x9000, 0x9010], [5, 6], extra=(0x1100,)),
                          side(0x2000, [0xa000, 0xa010], [5, 6]))
        matcher.bind(0x9000, 0xa000, 'shape')
        matcher.bind(0x9010, 0xa010, 'shape')
        self.assertEqual(matcher.pair_vtables({}), 0)


if __name__ == '__main__':
    unittest.main()

class FunctionMatchingTests(unittest.TestCase):
    def make_side(self, functions, names=None):
        from collections import defaultdict
        return SimpleNamespace(functions=functions, symbol_names=names or {},
                               string_owners={}, named_functions={}, callees=defaultdict(set))

    def test_unique_shape_means_unique_across_all_functions(self):
        fn = {'digest': 'same', 'length': 4}
        matcher = Matcher(self.make_side({1: fn, 2: fn}), self.make_side({10: fn, 20: fn}))
        matcher.bind(1, 10, 'vtable')
        self.assertEqual(matcher.anchor_shapes(), 0)
        self.assertNotIn(2, matcher.pairs)

    def test_cold_string_anchors_parent_and_cannot_bind_nonmatching_body(self):
        a = self.make_side({1: {'digest': 'body', 'length': 50}})
        b = self.make_side({10: {'digest': 'parent', 'length': 45}, 20: {'digest': 'panic', 'length': 8}},
                           {10: ['_example'], 20: ['_example.cold.1']})
        a.string_owners = {'unique panic': {1}}
        b.string_owners = {'unique panic': {20}}
        b.named_functions = {'_example': 10, '_example.cold.1': 20}
        b.callees[10].add(20)
        matcher = Matcher(a, b)
        self.assertFalse(matcher.bind(1, 20, 'calls'))
        self.assertEqual(matcher.anchor_strings(), 1)
        self.assertEqual(matcher.pairs, {1: 10})

    def test_adrp_provenance_ends_at_register_overwrite(self):
        import struct
        from kc_image import scan
        # adrp x8, page; ldr x8, [x8,#16]; ldr x0,[x8,#24].
        code = struct.pack('<3I', 0x90000008, 0xf9400908, 0xf9400d00)
        self.assertEqual(scan(code, 0x10000)[1], [(0x10004, 0x10010, 'ldst')])
        # mov x8,x0 between the page and the load invalidates it as well.
        code = struct.pack('<3I', 0x90000008, 0xaa0003e8, 0xf9400d00)
        self.assertEqual(scan(code, 0x10000)[1], [])

    def test_internal_branch_geometry_is_not_erased_from_function_shape(self):
        import struct
        from kc_image import scan
        first = struct.pack('<3I', 0x14000001, 0xd503201f, 0xd65f03c0)
        second = struct.pack('<3I', 0x14000002, 0xd503201f, 0xd65f03c0)
        self.assertNotEqual(scan(first, 0x10000)[2], scan(second, 0x20000)[2])

    def test_repeated_local_symbol_names_remain_distinct_graph_nodes(self):
        matcher = Matcher(self.make_side({}), self.make_side({}, {10: ['_helper'],20: ['_helper']}))
        self.assertNotEqual(matcher.canon(10),matcher.canon(20))

    def test_reference_transfers_code_identity_to_actual_native_symbol(self):
        original = self.make_side({1: {'digest':'a'}})
        native = self.make_side({20: {'digest':'b'}})
        native.named_functions = {'_named_api':20}
        reference = SimpleNamespace(symbol_names={10:['_named_api']},named_functions={'_named_api':10})
        matcher = Matcher(original,native)
        pairing = {'functions':{'0x1':{'native':'0xa','how':'pac-checked-shape'}}}
        self.assertEqual(matcher.anchor_reference(reference,pairing),1)
        self.assertEqual(matcher.pairs,{1:20})

    def test_reference_rejects_weak_guesses_and_split_aliases(self):
        original,native = self.make_side({1:{}}),self.make_side({20:{},30:{}})
        native.named_functions = {'_api':20,'_alias':30}
        reference = SimpleNamespace(symbol_names={10:['_api','_alias']},
                                    named_functions={'_api':10,'_alias':10})
        for how in ('calls','string','pac-checked-shape'):
            matcher=Matcher(original,native)
            pairing={'functions':{'0x1':{'native':'0xa','how':how}}}
            self.assertEqual(matcher.anchor_reference(reference,pairing),0)

    def test_reference_does_not_transfer_compiler_generated_names(self):
        original,native = self.make_side({1:{}}),self.make_side({20:{}})
        native.named_functions = {'_OUTLINED_FUNCTION_0':20}
        reference = SimpleNamespace(symbol_names={10:['_OUTLINED_FUNCTION_0']},
                                    named_functions={'_OUTLINED_FUNCTION_0':10})
        matcher = Matcher(original,native)
        self.assertEqual(matcher.anchor_reference(reference, {'functions':{
            '0x1':{'native':'0xa','how':'pac-checked-shape'}}}),0)

class MetaclassIdentityTests(unittest.TestCase):
    def make_matcher(self):
        a = side(0x1000,[0x9000,0x9010],[5,6])
        b = side(0x2000,[0xa000,0xa010],[5,6])
        a.functions = {0x9010: {'digest':'getter','refs':[(8,0x3000)]}}
        b.functions = {0xa010: {'digest':'getter','refs':[(8,0x4000)]}}
        b.symbol_names.update({0xa010:['__ZNK7Example12getMetaClassEv'],
                               0x4000:['__ZN7Example10gMetaClassE']})
        matcher = Matcher(a,b)
        matcher.bind(0x9010,0xa010,'reference-shape')
        return matcher

    def test_class_specific_getter_identifies_table_without_generic_method_anchors(self):
        matcher = self.make_matcher()
        known = {0x3000:(0x4000,'refs')}
        self.assertEqual(matcher.pair_metaclass_vtables(known),1)
        self.assertEqual(known[0x1000],(0x2000,'metaclass-vtable'))

    def test_getter_requires_matching_metaobject_and_complete_pac_layout(self):
        matcher = self.make_matcher()
        self.assertEqual(matcher.pair_metaclass_vtables({0x3000:(0x4010,'refs')}),0)
        matcher.native.fixups[0x2010] = (0xa000,1,0,7,1)
        self.assertEqual(matcher.pair_metaclass_vtables({0x3000:(0x4000,'refs')}),0)

    def test_identified_table_corrects_weak_string_identity(self):
        matcher = self.make_matcher()
        matcher.bind(0x9000,0xb000,'string')
        matcher.anchor_vtables({0x1000:(0x2000,'metaclass-vtable')})
        self.assertEqual(matcher.pairs[0x9000],0xa000)
        self.assertNotIn(0xb000,matcher.reverse)
        self.assertEqual(matcher.conflicts[-1]['kind'],'vtable-correction')
