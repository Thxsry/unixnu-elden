"""Segment placement and linker-authored split-segment relocations for filesets.

The v2 record grammar is documented by Apple's dyld mach_o/SplitSeg.cpp.
Section zero denotes the Mach-O header; other ordinals follow load-command order.
"""
from collections import Counter
import struct

PAGE = 0x4000
MASK64 = (1 << 64) - 1
ORIGINAL_DATA_SECTION = ('__DATA_CONST', '__origdata')
ORIGINAL_DATA_SUFFIX = '.original_data'


def align(value, alignment=PAGE):
    return (value + alignment - 1) & -alignment


def split_references(image):
    found = image.command(0x1e)
    if found is None:
        raise ValueError('Native image has no split-segment relocation information')
    offset, size = struct.unpack_from('<II', image.data, found[0] + 8)
    blob = image.data[offset:offset + size]
    if len(blob) != size or not blob or blob[0] != 0x7f:
        raise ValueError('Expected complete split-segment v2 information')
    at = 1

    def uleb():
        nonlocal at
        result = 0
        for shift in range(0, 70, 7):
            if at >= len(blob):
                raise ValueError('Truncated split-segment ULEB')
            byte = blob[at]
            at += 1
            result |= (byte & 127) << shift
            if not byte & 128:
                if result > MASK64:
                    raise ValueError('Overflowing split-segment ULEB')
                return result
        raise ValueError('Overflowing split-segment ULEB')

    for _ in range(uleb()):
        source, target, count = uleb(), uleb(), uleb()
        if max(source, target) > len(image.sections):
            raise ValueError('Split-segment section ordinal is out of bounds')
        target_offset = 0
        for _ in range(count):
            target_offset += uleb()
            for _ in range(uleb()):
                kind, count_sources = uleb(), uleb()
                if not 1 <= kind <= 13:
                    raise ValueError(f'Invalid split-segment kind {kind}')
                source_offset = 0
                for _ in range(count_sources):
                    source_offset += uleb()
                    yield kind, source, source_offset, target, target_offset
    if any(blob[at:]):
        raise ValueError('Unexpected bytes after split-segment records')


def encode_uleb(value):
    if value < 0:
        raise ValueError('Negative ULEB')
    result = bytearray()
    while value >= 128:
        result.append((value & 127) | 128)
        value >>= 7
    result.append(value)
    return result


class Layout:
    """Fit native segments around retained kexts, preserving their relative addresses."""
    text_split, pieces = None, ()   # set only by split_text_const (opt-in)
    vacated = ()
    relocated_data = False
    relocated_code = False

    def __init__(self, cache, native, closure, split_text_const=False, expand_native_segments=False):
        from kc_image import Image
        self.cache, self.native = cache, native
        self.text_split, self.pieces = None, []
        self.vacated = []
        self.relocated_data = False
        self.relocated_code = False
        self.roots = {s['name']: dict(s) for s in cache.segments}
        self.occupied = []
        self.retained_code = []
        for name, (_, offset) in cache.entries.items():
            if name == 'com.apple.kernel' or closure is not None and name not in closure:
                continue
            for segment in Image(cache.data, offset).segments:
                if segment['size'] and segment['name'] != '__LINKEDIT':
                    self.occupied.append((segment['va'], segment['va'] + segment['size']))
                if segment['name'] == '__TEXT_EXEC' and segment['filesize']:
                    self.retained_code.append((segment['va'], segment['va'] + segment['filesize'], name))
        self.placements = {}
        self.cursor = align(max(len(cache.data), max(s['va'] + s['size'] - cache.base
                                                  for s in cache.segments)))
        # Native __TEXT (the entry's header, constants and strings) goes into a hole of the original __PRELINK_TEXT. The linker
        # pads the segment to a 16 KiB multiple, and a retained kext may begin inside that padding: the hole only has to hold the
        # segment's sections, and the segment is then mapped as the whole 4 KiB pages below the next retained segment.
        self.place_text(split_text_const)
        const = self.roots['__DATA_CONST']
        self.reserve('__DATA_CONST', const['va'])
        self.reserve('__LASTDATA_CONST', align(self.end('__DATA_CONST')))
        # All native code follows selected kext code; XNU derives the kext-code
        # range from the start of native __TEXT_EXEC.
        code = self.roots['__TEXT_EXEC']
        data = self.roots['__DATA']
        end_kept = max([code['va']] + [end for begin, end in self.occupied
                                      if code['va'] <= begin < code['va'] + code['size']])
        code_start = align(end_kept)
        kept_data = [begin for begin, end in self.occupied
                     if data['va'] <= begin < data['va'] + data['size']]
        first_kext_data = (min(kept_data) if kept_data else data['va'] + data['size']) & -PAGE
        te_size = self.segment('__TEXT_EXEC')['size']
        kld_size = self.segment('__KLD')['size']
        code_needed = align(te_size) + kld_size
        data_size = self.segment('__DATA')['size']
        needs_expand = (expand_native_segments and
                        (code_start + code_needed > data['va']
                         or data_size > first_kext_data - data['va']))
        if needs_expand:
            data_flags = struct.unpack_from('<III', cache.data, data['command_offset'] + 56)
            if (data_flags != (3, 3, 0)
                    or data['filesize'] != data['size']
                    or data['fileoff'] != data['va'] - cache.base
                    or code['filesize'] != code['size']
                    or code['fileoff'] != code['va'] - cache.base
                    or first_kext_data < data['va']
                    or code_start > data['va']
                    or any(begin < first_kext_data and code_start < end for begin, end in self.occupied)):
                raise ValueError('Cannot expand native segments: collection __DATA layout invariants violated')
            reclaimed = first_kext_data - data['va']
            data.update(va=first_kext_data, fileoff=data['fileoff'] + reclaimed,
                        size=data['size'] - reclaimed, filesize=data['filesize'] - reclaimed)
            self.relocated_data = True
            if code_start + code_needed <= first_kext_data:
                # Tier 1: grow ROOT __TEXT_EXEC into vacated low __DATA up to first_kext_data.
                self.reserve('__TEXT_EXEC', code_start)
                self.reserve('__KLD', align(self.end('__TEXT_EXEC')))
                self.reserve('__LAST', self.end('__KLD'))
                code_end = self.end('__KLD')
                code['size'] = code['filesize'] = code_end - code['va']
                if code_end < first_kext_data:
                    self.vacated.append((code_end, first_kext_data))
            else:
                # Tier 2: shrink ROOT __TEXT_EXEC to retained kexts and append ROOT __KRN_TEXT_EXEC.
                code['size'] = code['filesize'] = code_start - code['va']
                if code_start < first_kext_data:
                    self.vacated.append((code_start, first_kext_data))
                self.relocated_code = True
            self.roots.pop('__TEXT_BOOT_EXEC', None)
        else:
            self.reserve('__TEXT_EXEC', code_start)
            self.reserve('__KLD', align(self.end('__TEXT_EXEC')))
            self.reserve('__LAST', self.end('__KLD'))
            code_end = self.end('__KLD')
            # The old kernel boot segment and prelink XML are replaceable, provided
            # no retained kext uses them. Move XML into its own mapping below.
            if code_end > data['va']:
                raise ValueError('Native code would collide with collection data')
            self.roots.pop('__TEXT_BOOT_EXEC', None)
            code['size'] = code['filesize'] = code_end - code['va']
            self.place_data(code_end)
        link = self.roots['__LINKEDIT']
        for name in ('__LINKINFO', '__LINKEDIT'):
            self.reserve(name, self.allocate(self.segment(name)['size']))
        link['size'] = link['filesize'] = self.cursor - link['fileoff']
        # Reserve enough root-linkedit space for new starts/fixups tables. This
        # is derived from site counts, not a bound tied to one release.
        fixup_count = len(cache.fixups()) + len(native.fixups())
        self.table_begin = self.cursor
        self.allocate(align(fixup_count * 2 + len(native.function_starts()) * 10 + 0x10000))
        self.table_end = self.cursor
        link['size'] = link['filesize'] = self.cursor - link['fileoff']
        info = self.roots['__PRELINK_INFO']
        info['va'] = self.allocate(info['size'])
        info['fileoff'] = info['va'] - cache.base
        for name in ('__KLDDATA', '__BOOTDATA'):
            segment = self.segment(name)
            address = self.allocate(segment['size'])
            self.reserve(name, address)
            self.roots[name] = dict(segment, va=address, fileoff=address-cache.base,
                                    filesize=segment['size'])
        if self.relocated_data:
            segment = self.segment('__DATA')
            address = self.allocate(segment['size'])
            self.reserve('__DATA', address)
            self.roots['__KRN_DATA'] = dict(segment, name='__KRN_DATA', source_segment='__DATA',
                                            va=address, fileoff=address - cache.base,
                                            filesize=segment['size'])
        if self.relocated_code:
            seg_te = self.segment('__TEXT_EXEC')
            seg_kld = self.segment('__KLD')
            kld_offset = align(seg_te['size'])
            total = align(kld_offset + seg_kld['size'])
            address = self.allocate(total)
            self.reserve('__TEXT_EXEC', address)
            self.reserve('__KLD', address + kld_offset)
            self.reserve('__LAST', address + kld_offset + seg_kld['size'])
            self.roots['__KRN_TEXT_EXEC'] = dict(seg_te, name='__KRN_TEXT_EXEC',
                                                 source_segment='__TEXT_EXEC',
                                                 va=address, size=total,
                                                 fileoff=address - cache.base,
                                                 filesize=total)
        # Zero-sized markers have distinct semantics even when their old
        # addresses alias a real segment. Relocate them by section ordinal.
        for segment in native.segments:
            if segment['name'] in self.placements:
                continue
            if segment['size']:
                raise ValueError(f'Unclassified native segment {segment["name"]}')
            if segment['name'] == '__PRELINK_DATA':
                address = self.roots['__DATA']['va'] if self.relocated_data else self.end('__DATA')
            else:
                address = self.end('__KLD')
            self.reserve(segment['name'], address)
        self.size = self.cursor
        self.validate()

    def place_text(self, split_text_const=False):
        used = self.used('__TEXT')
        try:
            self.reserve('__TEXT', self.hole('__PRELINK_TEXT', used))
        except ValueError:
            # Opt-in only (emit_prelink.py --split-text-const): a collection whose retained kexts leave no hole for the whole
            # segment gets __TEXT,__const in a hole of its own, so the default layout of every other image is unchanged.
            if not split_text_const:
                raise
            used = self.split_text_const(used)
        room = self.room('__PRELINK_TEXT', self.placements['__TEXT'])
        size = self.segment('__TEXT')['size'] - (self.text_split['shift'] if self.text_split else 0)
        self.mapped = {'__TEXT': min(size, room // 0x1000 * 0x1000)}
        if used > self.mapped['__TEXT']:
            raise ValueError(f'No room for {used:#x} bytes in __PRELINK_TEXT: {self.mapped["__TEXT"]:#x} bytes of whole pages are free')

    def split_text_const(self, used):
        """Place __TEXT,__const apart from the rest of native __TEXT; return the bytes the rest needs.

        Only __const moves: XNU's os_log accepts a format string only inside the image's __TEXT segment
        (_os_trace_addr_in_text_segment), so __cstring and __os_log stay in the segment, and every reference
        into __const is a linker split-segment record (ADRP/page offset from code, pointers from data).
        The sections after it move down by whole 16 KiB pages, which keeps every page offset.
        """
        segment = self.segment('__TEXT')
        ordinals = [i for i, s in enumerate(self.native.sections, 1) if s['segment'] == '__TEXT']
        first = self.native.sections[ordinals[0] - 1]
        rest = [self.native.sections[i - 1] for i in ordinals[1:] if self.native.sections[i - 1]['size']]
        if first['name'] != '__const' or not first['size'] or not rest:
            raise ValueError('__TEXT split needs __const as the first of several __TEXT sections')
        header = first['va'] - segment['va']
        after = min(s['va'] for s in rest) - segment['va']
        if after < header + first['size'] or any(first['va'] < s['va'] + s['size'] and s['va'] < first['va'] + first['size'] for s in rest):
            raise ValueError('__TEXT sections overlap __const')
        shift = first['size'] // PAGE * PAGE   # the rest keeps its page offsets and still starts above the header
        if not shift:
            raise ValueError('__TEXT,__const is too small to split')
        self.text_split = dict(ordinal=ordinals[0], va=first['va'], size=first['size'], shift=shift, end=first['va'] + first['size'])
        rest_used = used - shift
        start = self.hole('__PRELINK_TEXT', rest_used)
        self.reserve('__TEXT', start)
        # __const keeps its offset within a 16 KiB page; its hole must also miss the rest of __TEXT.
        offset = first['va'] % PAGE
        self.occupied.append((start, start + rest_used))
        try:
            base = self.hole('__PRELINK_TEXT', offset + first['size'])
        finally:
            self.occupied.pop()
        self.text_split['address'] = base + offset
        self.pieces = [(base + offset, base + offset + first['size'])]
        return rest_used

    def section_delta(self, ordinal):
        """New minus old address of a native section (0: the Mach-O header)."""
        if ordinal == 0:
            return self.placements['__TEXT'] - self.segment('__TEXT')['va']
        section = self.native.sections[ordinal - 1]
        delta = self.placements[section['segment']] - self.segment(section['segment'])['va']
        if self.text_split and section['segment'] == '__TEXT':
            if ordinal == self.text_split['ordinal']:
                return self.text_split['address'] - section['va']
            return delta - self.text_split['shift']
        return delta

    def text_delta(self, address):
        """Delta for an address of native __TEXT when __const is split: header, __const, or the moved-down rest."""
        split = self.text_split
        if address < split['va']:
            return self.section_delta(0)
        if address < split['end']:
            return self.section_delta(split['ordinal'])
        return self.section_delta(0) - split['shift']

    def place_data(self, code_end):
        data = self.roots['__DATA']
        start = data['va']
        needed = self.segment('__DATA')['size']
        free = self.room('__DATA', start)
        if needed <= free:
            self.reserve('__DATA', start)
            return

        # __PRELINK_INFO is copied to its new mapping after this placement.
        # Some collections put it immediately before data; reclaim only the
        # vacated writable pages, keeping all retained data at its original VA.
        info = self.roots['__PRELINK_INFO']
        new_start = (start + free - needed) & -PAGE
        data_flags = struct.unpack_from('<III', self.cache.data, data['command_offset'] + 56)
        info_flags = struct.unpack_from('<II', self.cache.data, info['command_offset'] + 56)
        if (new_start < max(code_end, info['va']) or info['va'] + info['size'] != start
                or data_flags != (3, 3, 0) or info_flags != (3, 3)
                or info['filesize'] != info['size'] or data['filesize'] != data['size']
                or info['fileoff'] != info['va'] - self.cache.base
                or data['fileoff'] != start - self.cache.base
                or any(begin < start and new_start < end for begin, end in self.occupied)):
            raise ValueError('Native __DATA does not fit before retained data without overlapping a protected range')
        extra = start - new_start
        data.update(va=new_start, fileoff=data['fileoff'] - extra,
                    size=data['size'] + extra, filesize=data['filesize'] + extra)
        self.reserve('__DATA', new_start)

    def segment(self, name):
        return next(s for s in self.native.segments if s['name'] == name)

    def allocate(self, size):
        address = self.cache.base + self.cursor
        self.cursor = align(self.cursor + size)
        return address

    def reserve(self, name, address):
        self.placements[name] = address

    def span(self, name):
        """Bytes of a native segment in the collection: its size, or for __TEXT what the hole lets it map."""
        return self.mapped.get(name, self.segment(name)['size'])

    def used(self, name):
        """Bytes from a native segment's start to the end of its last section (its size when it has none)."""
        segment = self.segment(name)
        ends = [s['va'] + s['size'] - segment['va'] for s in getattr(self.native, 'sections', [])
                if s.get('segment') == name and s['size']]
        return max(ends) if ends else segment['size']

    def room(self, root_name, address):
        """Free bytes from address to the next retained segment, or to the root's end."""
        root = self.roots[root_name]
        limit = root['va'] + root['size']
        return min([limit] + [begin for begin, end in self.occupied + list(self.pieces) if begin >= address]) - address

    def end(self, name):
        return self.placements[name] + self.span(name)

    def hole(self, root_name, size):
        root = self.roots[root_name]
        cursor, limit = root['va'], root['va'] + root['size']
        largest = 0
        for begin, end in sorted(self.occupied):
            if end <= cursor or begin >= limit:
                continue
            if align(cursor) + size <= begin:
                return align(cursor)
            largest = max(largest, begin - align(cursor))
            cursor = max(cursor, end)
        if align(cursor) + size <= limit:
            return align(cursor)
        largest = max(largest, limit - align(cursor))
        raise ValueError(f'No room for {size:#x} bytes in {root_name}: the largest free run is {largest:#x} bytes')

    def translate(self, address):
        matches = [s for s in self.native.segments if s['va'] <= address < s['va'] + s['size']]
        if len(matches) != 1:
            raise ValueError(f'Native address has no unique segment: {address:#x}')
        segment = matches[0]
        if self.text_split and segment['name'] == '__TEXT':
            return address + self.text_delta(address)
        return self.placements[segment['name']] + address - segment['va']

    def section_address(self, ordinal, offset, new=False):
        if ordinal == 0:
            if offset > self.segment('__TEXT')['size']:
                raise ValueError('Header-relative split-segment offset is out of range')
            return (self.placements['__TEXT'] if new else self.native.base) + offset
        section = self.native.sections[ordinal - 1]
        if offset > section['size']:
            raise ValueError(f'Split-segment offset exceeds section {ordinal}')
        delta = self.section_delta(ordinal) if new else 0
        return section['va'] + offset + delta

    def file(self, old_offset, length=1):
        matches = [s for s in self.native.segments
                   if s['filesize'] and s['fileoff'] <= old_offset
                   and old_offset + length <= s['fileoff'] + s['filesize']]
        if len(matches) != 1:
            raise ValueError(f'Native file offset has no unique segment: {old_offset:#x}')
        segment = matches[0]
        if self.text_split and segment['name'] == '__TEXT':
            address = segment['va'] + old_offset - segment['fileoff']
            if self.text_delta(address) != self.text_delta(address + length - 1):
                raise ValueError(f'Native file range crosses the __TEXT split: {old_offset:#x}')
            return address + self.text_delta(address) - self.cache.base
        return self.placements[segment['name']] - self.cache.base + old_offset - segment['fileoff']

    def validate(self):
        placed = []
        for segment in self.native.segments:
            if not segment['size']:
                continue
            begin, end = self.placements[segment['name']], self.end(segment['name'])
            if begin % PAGE:
                raise ValueError('Unaligned native segment')
            if any(begin < e and b < end for b, e in self.occupied + placed):
                raise ValueError(f'Native {segment["name"]} overlaps a retained segment')
            if not any(s['va'] <= begin and end <= s['va'] + s['size'] for s in self.roots.values()):
                raise ValueError(f'Native {segment["name"]} is outside collection mappings')
            placed.append((begin, end))
        if self.text_split:
            begin, end = self.pieces[0]
            if (begin - self.text_split['va']) % PAGE:
                raise ValueError('Split __TEXT,__const changes its page offset')
            if any(begin < e and b < end for b, e in self.occupied + placed):
                raise ValueError('Split __TEXT,__const overlaps a retained or native segment')
            root = self.roots['__PRELINK_TEXT']
            if not (root['va'] <= begin and end <= root['va'] + root['size']):
                raise ValueError('Split __TEXT,__const is outside __PRELINK_TEXT')
        ordered = sorted((s['va'], s['va'] + s['size']) for s in self.roots.values() if s['size'])
        if any(a[1] > b[0] for a, b in zip(ordered, ordered[1:])):
            raise ValueError('Root mappings overlap')
        for lo, hi in self.vacated:
            if not (self.cache.base <= lo <= hi <= self.cache.base + self.size):
                raise ValueError('Vacated range is outside collection image')
            if any(lo < e and b < hi for b, e in self.occupied + placed + ordered):
                raise ValueError('Vacated range overlaps a live mapping')
        if self.end('__LASTDATA_CONST') > min(b for b, e in self.occupied
                                            if self.roots['__DATA_CONST']['va'] <= b < self.roots['__DATA_CONST']['va'] + self.roots['__DATA_CONST']['size']):
            raise ValueError('Native constants follow retained kext constants')

    def describe(self):
        result = {s['name']: {'old': hex(s['va']), 'new': hex(self.placements[s['name']]),
                              'size': hex(self.span(s['name']))} for s in self.native.segments}
        if self.text_split:
            split = self.text_split
            result['__TEXT,__const'] = {'old': hex(split['va']), 'new': hex(split['address']), 'size': hex(split['size'])}
            result['__TEXT']['sections_moved_down'] = hex(split['shift'])
        if self.relocated_data:
            result['__DATA']['root'] = '__KRN_DATA'
        if self.relocated_code:
            result['__TEXT_EXEC']['root'] = '__KRN_TEXT_EXEC'
            result['__KLD']['root'] = '__KRN_TEXT_EXEC'
        return result

    def text_pieces(self):
        """(old file offset, end, new collection offset) runs to copy for native __TEXT when it is split."""
        segment, split = self.segment('__TEXT'), self.text_split
        header, rest = split['va'] - segment['va'], split['end'] - segment['va']
        span = self.span('__TEXT')
        top = min(segment['filesize'], span + split['shift'])
        base = self.placements['__TEXT'] - self.cache.base
        return [(segment['fileoff'], segment['fileoff'] + header, base),
                (segment['fileoff'] + header, segment['fileoff'] + rest, split['address'] - self.cache.base),
                (segment['fileoff'] + rest, segment['fileoff'] + top, base + rest - split['shift'])]


def relocate_original_stubs(data, layout):
    """Retarget BTI/B adapters to fixed kext addresses after moving native text.

    ld resolves B to an N_ABS symbol without emitting a split-segment record.
    The board declares each target as <stub>.original at its collection address;
    the branch displacement must be recomputed from the final native location.
    """
    from kc_image import signed
    native = layout.native
    names = {}
    for address, symbols in native.symbols().items():
        for name in symbols:
            names.setdefault(name, set()).add(address)
    result = []
    for name, target in sorted(native.absolute_symbols().items()):
        if not name.endswith('.original'):
            continue
        stubs = names.get(name[:-len('.original')], ())
        if len(stubs) != 1:
            raise ValueError(f'Absolute original target has no unique native stub: {name}')
        stub = next(iter(stubs))
        bti, branch = struct.unpack('<2I', native.read(stub, 8))
        if bti != 0xd503245f or branch & 0xfc000000 != 0x14000000:
            raise ValueError(f'Expected BTI/B original stub: {name}')
        if stub + 4 + signed(branch & 0x3ffffff, 26) * 4 != target:
            raise ValueError(f'Original stub disagrees with absolute symbol: {name}')
        owners = [owner for begin, end, owner in layout.retained_code if begin <= target < end]
        if len(owners) != 1:
            raise ValueError(f'Original target is not retained executable code: {name} -> {target:#x}; '
                             'rebuild adapters without native-slide compensation')
        source = layout.translate(stub + 4)
        displacement = target - source
        if displacement % 4 or not -(1 << 27) <= displacement < 1 << 27:
            raise ValueError(f'Original branch out of range: {name}')
        struct.pack_into('<I', data, source - layout.cache.base,
                         0x14000000 | ((displacement >> 2) & 0x3ffffff))
        result.append(dict(symbol=name[:-len('.original')], source=hex(source),
                           target=hex(target), owner=owners[0]))
    return result


def retained_original_data(cache, native, closure, reviewed, slide):
    """Resolve only declared native anchors to reviewed, retained donor data."""
    from kc_image import Image

    sections = [s for s in native.sections if (s['segment'], s['name']) == ORIGINAL_DATA_SECTION]
    markers = {name.removesuffix(ORIGINAL_DATA_SUFFIX): address
               for name, address in native.absolute_symbols().items() if name.endswith(ORIGINAL_DATA_SUFFIX)}
    if not sections and not markers:
        return {}
    if len(sections) != 1 or not markers:
        raise ValueError('Retained data requires a unique anchor section and explicit symbols')
    anchor_section = sections[0]
    start, size = anchor_section['va'], anchor_section['size']
    if not size or any(native.read(start, size)):
        raise ValueError('Retained data anchor section must be nonempty, backed, and zero')

    eligible = {}
    for row in reviewed:
        name = row['native_symbol']
        if name in eligible:
            raise ValueError(f'Duplicate retained data review: {name}')
        eligible[name] = row
    names = {}
    for address, symbols in native.symbols().items():
        for name in symbols:
            names.setdefault(name, set()).add(address)

    targets = {}
    for name, marker in sorted(markers.items()):
        row = eligible.get(name)
        if row is None or not row.get('evidence') or marker != int(row['original'], 16):
            raise ValueError(f'Retained data marker has no matching review: {name}')
        owner = row['owner']
        if (owner == 'com.apple.kernel' or owner not in cache.entries or
                closure is not None and owner not in closure):
            raise ValueError(f'Retained data owner is not in the retained closure: {owner}')
        donor = Image(cache.data, cache.entries[owner][1])
        uuid = donor.uuid()
        if uuid is None or uuid.hex() != row['owner_uuid']:
            raise ValueError(f'Retained data owner UUID changed: {owner}')
        if len(names.get(name, ())) != 1:
            raise ValueError(f'Retained data anchor is not unique: {name}')
        anchor = next(iter(names[name]))
        offsets = row['offsets']
        extent = row['size']
        if (type(extent) is not int or extent < 8 or not offsets
                or any(type(offset) is not int or not 0 <= offset <= extent - 8 or offset % 8 for offset in offsets)
                or len(offsets) != len(set(offsets)) or 0 not in offsets):
            raise ValueError(f'Invalid reviewed retained data offsets: {name}')
        section_name = tuple(row['section'])
        section = donor.section(marker)
        roots = [s for s in cache.segments if s['name'] == section_name[0]
                 and s['va'] <= marker and marker + extent <= s['va'] + s['filesize']]
        if (not section or (section['segment'], section['name']) != section_name
                or section['segment'] not in ('__DATA_CONST', '__DATA')
                or marker + extent > section['va'] + section['size'] or len(roots) != 1):
            raise ValueError(f'Retained target is outside its reviewed donor data: {name}')
        protections = struct.unpack_from('<ii', cache.data, roots[0]['command_offset'] + 56)
        if protections != ((1, 1) if section['segment'] == '__DATA_CONST' else (3, 3)):
            raise ValueError(f'Retained data mapping protections changed: {name}')
        for offset in offsets:
            old, original = anchor + offset, marker + offset
            target = (original + slide) & MASK64
            if (old % 8 or old in targets or not start <= old <= start + size - 8
                    or (target - old) % PAGE):
                raise ValueError(f'Retained data anchor is overlapping or has a different page offset: {name}')
            targets[old] = (target, name)
    return targets


def relocate_native(data, layout, original_data=None):
    """Apply exact linker records, retaining PAC metadata for the root chain writer."""
    from kc_image import signed
    native, base = layout.native, layout.cache.base
    fixups = native.fixups()
    pointers, counts, written = {}, Counter(), set()
    original_data = original_data or {}
    # A compiler anchor is never a runtime substitute. Every use of this
    # section must be accounted for by a linker record and a reviewed target.
    anchors = next((s for s in native.sections if
                    (s.get('segment'), s.get('name')) == ORIGINAL_DATA_SECTION), None)
    used, anchor_pages = set(), {}

    def remap(target, moved, kind):
        if anchors is None or not anchors['va'] <= target < anchors['va'] + anchors['size']:
            return moved
        if kind not in (2, 5, 6, 13) or target not in original_data:
            raise ValueError(f'Unreviewed retained data reference at {target:#x}')
        address, name = original_data[target]
        used.add(name)
        counts['original_data_references'] += 1
        return address

    for kind, si, so, ti, to in split_references(native):
        source = layout.section_address(si, so)
        target = layout.section_address(ti, to)
        new_source = layout.section_address(si, so, True)
        moved_target = layout.section_address(ti, to, True)
        new_target = remap(target, moved_target, kind)
        width = 8 if kind in (2, 4, 13) else 4
        at = new_source - base
        original = int.from_bytes(native.read(source, width), 'little')
        if source in written:
            raise ValueError(f'Duplicate split-segment site {source:#x}')
        written.add(source)
        if new_target != moved_target and kind in (5, 6):
            anchor_pages[source] = (kind, target, original, new_source)
        if kind in (2, 13):
            if source not in fixups or fixups[source][0] != target:
                raise ValueError(f'Split-segment pointer disagrees with fixup at {source:#x}')
            pointers[new_source] = (new_target,) + fixups[source][1:]
            counts['pointers'] += 1
            continue
        if kind in (3, 4):
            value = signed(original, width * 8) + (new_target-target) - (new_source-source)
            if not -(1 << (width*8-1)) <= value < 1 << (width*8-1):
                raise ValueError(f'Relative value overflow at {source:#x}')
            value &= (1 << (width*8)) - 1
        elif kind == 5:
            if original & 0x9f000000 != 0x90000000:
                raise ValueError(f'Expected ADRP at {source:#x}')
            previous = (source & ~4095) + (signed(((original >> 5) & 0x7ffff) << 2 |
                                                  ((original >> 29) & 3), 21) << 12)
            if previous != target & ~4095:
                raise ValueError(f'ADRP target disagrees with linker at {source:#x}')
            immediate = ((new_target & ~4095) - (new_source & ~4095)) >> 12
            if not -(1 << 20) <= immediate < 1 << 20:
                raise ValueError('Relocated ADRP out of range')
            value = (original & 0x9f00001f) | (((immediate >> 2) & 0x7ffff) << 5) | ((immediate & 3) << 29)
        elif kind == 6:
            if original & 0xffc00000 == 0x91000000:
                scale = 0
            elif original & 0x3b000000 == 0x39000000:
                scale = 4 if original & 0x04800000 == 0x04800000 else original >> 30
            else:
                raise ValueError(f'Expected ADD or load/store at {source:#x}')
            low = new_target & 4095
            if low % (1 << scale) or ((((original >> 10) & 4095) << scale) & 4095) != target & 4095:
                raise ValueError(f'Page offset disagrees with linker at {source:#x}')
            # Page-aligned segment moves preserve the low bits, including vector
            # loads whose scaled immediate can exceed a page.
            if (new_target - target) % PAGE:
                raise ValueError('Split-segment move must preserve page offsets')
            value = original
        elif kind == 7:
            if original & 0x7c000000 != 0x14000000 or source + signed(original & 0x3ffffff, 26)*4 != target:
                raise ValueError(f'Branch disagrees with linker at {source:#x}')
            displacement = new_target - new_source
            if displacement % 4 or not -(1 << 27) <= displacement < 1 << 27:
                raise ValueError('Relocated branch out of range')
            value = (original & 0xfc000000) | ((displacement >> 2) & 0x3ffffff)
        else:
            raise ValueError(f'Unsupported native split-segment kind {kind}')
        data[at:at + width] = value.to_bytes(width, 'little')
        counts[f'kind_{kind}'] += 1
    for source, (kind, target, word, new_source) in anchor_pages.items():
        step, partner_kind = (4, 6) if kind == 5 else (-4, 5)
        partner = anchor_pages.get(source + step)
        if partner is None or partner[:2] != (partner_kind, target) or partner[3] != new_source + step:
            raise ValueError(f'Retained data reference has no adjacent page pair at {source:#x}')
        high, low = (word, partner[2]) if kind == 5 else (partner[2], word)
        if high & 31 != (low >> 5) & 31 or high & 31 == 31:
            raise ValueError(f'Retained data page pair uses different registers at {source:#x}')
    for site, pointer in fixups.items():
        new_site = layout.translate(site)
        if new_site not in pointers:
            target = remap(pointer[0], layout.translate(pointer[0]), 2)
            pointers[new_site] = (target,) + pointer[1:]
            counts['pointers_without_split_record'] += 1
    if used != {name for _, name in original_data.values()}:
        raise ValueError('Retained data marker has no relocation use')
    return pointers, counts
