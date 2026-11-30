#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Display-only owned Legacy backend for iPadOS 27.2.1 (24B156) on elden: libNativeLegacyDisplay.late.a + build-report.json.

Derived from the sheng iPadOS 27 builder (build-gop-legacy-display-27.py), reduced to the display part:
NativeLegacyDisplay (subclass of the stock IOMobileFramebufferLegacy, presenting the UEFI GOP framebuffer) + LegacyDisplaySupport27 +
LegacyDisplayProbe + Elden AW99706 backlight + NativeKeyStoreEvents/KeyStoreProbe + NativeGOPPresenter + original bindings. All HID, touch, USB, Wi-Fi,
Bluetooth, Iris, Ethernet, AES and board probes of the sheng archive are dropped.

The class ABI (vtable targets/diversities, instance size, field offsets, original bindings) comes from the reviewed fixture
legacy-display-24B156.json: scripts/ next to this file, or the file named by ELDEN_LEGACY_DISPLAY_ABI. A fixture marked "placeholder"
(a copy of the 24A446 one, for build plumbing) is refused unless ELDEN_LEGACY_DISPLAY_ALLOW_PLACEHOLDER=1; the report then carries
placeholder=true and the kernel must never be booted or packaged.

Runs only when CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y (XNU_NATIVE_LEGACY_DISPLAY=1 in the environment of the kernel step); otherwise it
exits 0 without building anything, so the archive entry can stay in board.toml for both configurations. --force overrides that.
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tomllib
from kernel_target import ARCH, IOS_VERSION, TRIPLE, check_object
BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24B156'
STAGE_TRACE = os.environ.get('ELDEN_BUILD_STAGE_TRACE', '0') == '1'
DONOR_KERNELCACHE_SHA256 = '26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4'
if os.environ.get('XNU_NATIVE_LEGACY_DISPLAY', '0') != '1' and '--force' not in sys.argv:
    (Path(__file__).resolve().parents[1] / 'build/native-legacy-display/PLACEHOLDER').unlink(missing_ok=True)
    print('XNU_NATIVE_LEGACY_DISPLAY is not 1: Legacy display archive not built')
    raise SystemExit(0)
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24B156':
    raise SystemExit('This Legacy display builder supports arm64e iPadOS 27.2.1 (24B156); got %s %s %s' % (ARCH, IOS_VERSION, BUILD))
MACOS = False
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
ABI_PATH = Path(os.environ.get('ELDEN_LEGACY_DISPLAY_ABI') or Path(__file__).resolve().with_name(f'legacy-display-{BUILD}.json'))
if not ABI_PATH.is_file():
    raise SystemExit(f'ABI fixture {ABI_PATH} missing: derive legacy-display-24B156.json (see docs/DISPLAY-24B156-PLAN.md) or set ELDEN_LEGACY_DISPLAY_ABI')
abi = json.loads(ABI_PATH.read_text())
PLACEHOLDER = bool(abi.get('placeholder'))
if PLACEHOLDER:
    if os.environ.get('ELDEN_LEGACY_DISPLAY_ALLOW_PLACEHOLDER') != '1':
        raise SystemExit(f'{ABI_PATH} is a PLACEHOLDER fixture: refusing (set ELDEN_LEGACY_DISPLAY_ALLOW_PLACEHOLDER=1 for plumbing builds only)')
    print('WARNING: PLACEHOLDER Legacy display fixture: this kernel must never be booted or packaged')
else:
    if abi.get('kernelcache_sha256') != DONOR_KERNELCACHE_SHA256:
        raise SystemExit(f'{ABI_PATH}: kernelcache_sha256 {abi.get("kernelcache_sha256")} is not the 24B156 donor {DONOR_KERNELCACHE_SHA256}')
    if 'family_text' not in abi:
        raise SystemExit(f'{ABI_PATH}: family_text (address range of the original Legacy family text) is required for 24B156')
(OUT / 'PLACEHOLDER').unlink(missing_ok=True)
if PLACEHOLDER:
    (OUT / 'PLACEHOLDER').write_text('Built from a placeholder Legacy display fixture. Never boot or package.\n')
# Board GOP constants (board.toml [board.hardware.gop_framebuffer]) for the probe's handoff check and the opt-in dot pitch.
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[3])
board_toml = DEVICE / 'board.toml'
if not board_toml.is_file():
    raise SystemExit(f'{board_toml} missing: set UNIXNU_DEVICE to the board directory')
# The completed backend is shared with its host tests in artifacts/24b156/backlight.
backlight_dir = DEVICE.resolve().parents[1] / 'backlight'
backlight_c = [backlight_dir / name for name in ('Backlight.c', 'Aw99706.c', 'Platform.c', 'GeniI2c.c')]
backlight_headers = [backlight_dir / name for name in (
    'Backlight.h', 'Aw99706.h', 'Platform.h', 'GeniI2c.h', 'EldenBacklightResources.h')]
for path in backlight_c + backlight_headers:
    if not path.is_file():
        raise SystemExit(f'{path} missing: this builder uses the completed 24B156 backlight backend')
gop = tomllib.loads(board_toml.read_text())['board']['hardware']['gop_framebuffer']
if gop.get('pixel_format') != 'a8r8g8b8':
    raise SystemExit('The Legacy display backend presents a 32-bit BGRA GOP framebuffer')
GOP_ROW_BYTES = gop['width'] * 4
GOP_DPI = round(gop['width'] * 25.4 / gop['width_mm'])
(OUT / 'EldenGopConstants.h').write_text(f'''// Generated from {board_toml.name} [board.hardware.gop_framebuffer] by build-legacy-display-24b156.py
#pragma once
#include <stdint.h>
static constexpr uint64_t kEldenGopBase={gop['base']:#x}ULL;
static constexpr uint32_t kEldenGopWidth={gop['width']},kEldenGopHeight={gop['height']},kEldenGopRowBytes={GOP_ROW_BYTES};
static constexpr uint32_t kEldenGopWidthMm={gop['width_mm']},kEldenGopHeightMm={gop['height_mm']},kEldenGopDotsPerInch={GOP_DPI};
''')
# IOService's vtable length in this kernel and the pure-virtual target of the collection (fixture "base_slots", "pure_target").
BASE = abi.get('base_slots', 168)
slide = int(abi['collection_slide'], 16)
# Original targets are fixed collection addresses. XnuPrelink recomputes the
# BTI/B adapter displacement after placing native text; no prior build is needed.
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R, N = abi['display'], abi['request'], abi.get('notify', {})


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# Prototypes of the original slots the owned backend overrides or calls; every other slot is an opaque dispatch target.
PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'setNotifyTagMaskGated': 'IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t)=0',
    'setFrameInfoNotificationState': 'IOReturn setFrameInfoNotificationState(void *,bool)=0',
    'usesDataQueueForFrameInfo': 'bool usesDataQueueForFrameInfo()',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    'eldenRequestDisplayPower': 'IOReturn eldenRequestDisplayPower(uint32_t,void *)',
    # Slot 366: swap_wait_gated calls it (this only, result logged) after a swap waited 5 s, then cancels its own queue (slot 367).
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    # Slot 316 initializes optional family state and returns void; x0 is not an IOSurface result.
    'create_default_fb_surface': 'void create_default_fb_surface()',
    # Display colour (IOMobileFramebufferUserClient 0x1b/0x11/0x36/0x37/0x33/0x39/0x45, SetParameter ids 3 and 6): re-iomfb-color/FINDINGS.md.
    'getGammaTable': 'IOReturn getGammaTable(void *)', 'setGammaTable': 'IOReturn setGammaTable(void *)',
    'getMatrix': 'IOReturn getMatrix(uint32_t,double *)', 'setMatrix': 'IOReturn setMatrix(uint32_t,const double *)',
    'setColorRemapMode': 'IOReturn setColorRemapMode(uint32_t)', 'getColorRemapMode': 'IOReturn getColorRemapMode(uint32_t *)',
    'swapSetColorMatrix': 'IOReturn swapSetColorMatrix(const long *,uint32_t,uint32_t)',
    'setMatrixScale': 'IOReturn setMatrixScale(uint64_t)', 'setEdrFactor': 'void setEdrFactor(float)'}
# A macOS fixture carries its own prototypes (the reference labels plus the family hooks it implements).
PROTOTYPES = abi.get('prototypes', PROTOTYPES)
by_slot = {slot: name for name, slot in abi['methods'].items()}
state_request_slot = 375
display_power_slot = 241
if not PLACEHOLDER:
    state_name, state_suffix = 'applyStateRequest_248245', 'EP26OriginalLegacyStateRequestb'
    state_original = f'__ZN25IOMobileFramebufferLegacy{len(state_name)}{state_name}{state_suffix}'
    state_override = f'__ZN19NativeLegacyDisplay{len(state_name)}{state_name}{state_suffix}'
    require(by_slot.get(state_request_slot) == 'applyStateRequest' and
            abi['names'].get('applyStateRequest') == [state_name, state_suffix] and
            slots[state_request_slot][0] == 0xfffffe000a2e6e38,
            'Reviewed 24B156 applyStateRequest slot, prototype and target')
    # The override owns the vtable entry. Retain the exact original target
    # for the qualified base call, even when clang uses the original vtable.
    require(int(abi['bindings'].setdefault(state_original, abi['slots'][state_request_slot][0]), 16)
            == slots[state_request_slot][0], 'Original applyStateRequest target differs from slot 375')
    # The stock IOMobileFramebufferUserClient request_power_change at a2d2078
    # tail-calls slot 241 with the state in w1 and opaque options in x2.
    power_name, power_suffix = abi['names']['eldenRequestDisplayPower']
    power_original = f'__ZN25IOMobileFramebufferLegacy{len(power_name)}{power_name}{power_suffix}'
    power_override = f'__ZN19NativeLegacyDisplay{len(power_name)}{power_name}{power_suffix}'
    require(by_slot.get(display_power_slot) == 'eldenRequestDisplayPower' and
            slots[display_power_slot] == (0xfffffe000a2e7024, 0x9852),
            'Reviewed 24B156 display power slot and original target')
    abi['bindings'][power_original] = abi['slots'][display_power_slot][0]
PURE_TARGET = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
# The macOS family's swap request and notification fields (gen-board-abi.py); the iPadOS header has none of them.
MACOS_CONSTANTS = ('#define NATIVE_LEGACY_MACOS 1\n'
    f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
    f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
    f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
    f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
    ) if MACOS else ''
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original iPadOS 27.2.1 (24B156) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
// The shared driver compiler consumes this generated header; use the same
// board-build selection as the explicit probe compiler flag below.
#ifndef ELDEN_BUILD_STAGE_TRACE
#define ELDEN_BUILD_STAGE_TRACE {int(STAGE_TRACE)}
#endif
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
#define NATIVE_LEGACY_RELEASE_CONSOLE 1
#define NATIVE_LEGACY_ELDEN_LCD_DIAGNOSTIC {int(not PLACEHOLDER)}
// native_adreno_fences below and A830's display IRQ expose RB0 seq31.
#define NATIVE_LEGACY_A830_RB0_SEQ31 1
{MACOS_CONSTANTS}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')



def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0xfffffe000a27c000, 0xfffffe000a29a000)
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0xfffffe000a27c000, 0xfffffe000a29a000)  # 24A446 default: only the placeholder fixture may use it
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
if not PLACEHOLDER:
    bindings['_elden_stock_framebuffer_user_power'] = 0xfffffe000a2d2078 + slide
    require(compiled[state_request_slot][0] == state_override and
            bindings[state_original] == slots[state_request_slot][0] + slide,
            'Owned diagnostic slot 375 must preserve the reviewed original dispatch target')
    require(compiled[display_power_slot][0] == power_override and
            bindings[power_original] == slots[display_power_slot][0] + slide,
            'Owned power slot 241 must preserve the reviewed original dispatch target')
# Absolute symbols get no fixup: a pointer to one is neither signed nor moved. Every original function is therefore reached through
# an owned stub in kernel text (the vtable signs and moves it like any native code), whose branch lands on the original. Data
# symbols are reached through GOT entries, which keep their absolute value.
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        # Reached through GOT entries: plain pointers that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The board probe and the owned support code, compiled with the kernel's own C++ flags.
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source = ROOT / 'kits/elden/LegacyDisplayProbe.cpp'


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif value.startswith('-O'):
            cmd.append('-Oz')
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(OUT), *extra]
    run(cmd, cwd=r['directory'])


def compile_c(src, dst, recipe='osfmk/DEVELOPMENT/startup.o.json', extra=()):
    """A C board core with the flags of one kernel C file (osfmk for the cores, bsd for the VFS readers)."""
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / recipe).read_text().strip().rstrip(','))
    cmd, args, i = [], rc['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rc['file']:
            cmd.append(str(src))
        elif value in ('-o', '-MF', '-MT', '-MJ'):
            if value == '-o':
                cmd += ['-o', str(dst)]
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif value.startswith('-O'):
            cmd.append('-Oz')
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk'),
            '-I', str(ROOT / 'kits/elden'), *extra]
    run(cmd, cwd=rc['directory'])


compile_cpp(source, OUT / 'LegacyDisplayProbe.o', extra=(f'-DELDEN_BUILD_STAGE_TRACE={int(STAGE_TRACE)}',))
lcd_dir = source.parent / 'EldenLcd24B156'
lcd_source = lcd_dir / 'EldenLcd24B156.cpp'
lcd_object = OUT / 'EldenLcd24B156.o'
compile_cpp(lcd_source, lcd_object, extra=('-I', str(backlight_dir),
                                          f'-DELDEN_LCD_USER_POWER={int(not PLACEHOLDER)}'))
backlight_objects = [lcd_object]
for src in backlight_c:
    destination = OUT / f'EldenLcd24B156-{src.stem}.o'
    compile_c(src, destination, extra=('-std=c11',))
    backlight_objects.append(destination)
for member in backlight_objects:
    check_object(member.read_bytes(), member.name)
backlight_svc_src = lcd_dir / 'EldenBacklightService.cpp'
backlight_svc_obj = OUT / 'EldenBacklightService.o'
backlight_svc_late = OUT / 'EldenBacklightService.late.o'
compile_cpp(backlight_svc_src, backlight_svc_obj, extra=('-Wno-deprecated-declarations',))
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenBacklightService.cpp',
     backlight_svc_obj, backlight_svc_late])
backlight_objects.append(backlight_svc_late)
vtpv_src = lcd_dir.parent / 'EldenVideoToolboxPV.cpp'
vtpv_obj = OUT / 'EldenVideoToolboxPV.o'
vtpv_late = OUT / 'EldenVideoToolboxPV.late.o'
# Media tracing adds kernel executable text: never compile it into normal
# images. The Iris archive builder uses the same opt-in flag.
media_diag = os.environ.get('ELDEN_BUILD_MEDIA_DIAG', '0')
if media_diag not in ('0', '1'):
    raise SystemExit('ELDEN_BUILD_MEDIA_DIAG must be 0 or 1')
compile_cpp(vtpv_src, vtpv_obj, extra=('-Wno-deprecated-declarations', '-Wno-sign-compare',
                                     '-mgeneral-regs-only', '-I', str(lcd_dir.parent),
                                     f'-DELDEN_BUILD_MEDIA_DIAG={media_diag}'))
print(f'Elden VTPV media diagnostics compiled={media_diag}')
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenVideoToolboxPV.cpp',
     vtpv_obj, vtpv_late])
backlight_objects.append(vtpv_late)
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-legacy-display-24b156.py. The iPadOS 27 IOSurface has no allocation-size getter: bound the copy by the
// surface's memory descriptor instead. The elden board has no diagnostic page or boot progress layer (CONFIG_XNU_BOOT_PROGRESS=n).
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("elden-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("elden-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
// The board diagnostic page is not drawn on iPadOS 27: the keystore service's extension rows go nowhere.
extern "C" {char boot_progress_ext[8][48];}
// No boot progress animation runs on iPadOS 27: the scanout is always free and no pulse anchors to the framebuffer.
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
// GPU fence and trace providers (Adreno740/AdrenoMetal archives) that the display driver tests with "&symbol". The kernel link accepts
// neither undefined weak symbols nor a branch to an absolute 0, so the "no provider" answer is given by these stubs: no fence data
// (outstanding work 0 in note()), tracing off. Only the opt-in direct-scanout path (dpu-scanout>=2) waits on fences; it is not used on elden.
// Delete a stub here when an archive that really defines it is linked (duplicate symbol otherwise).
extern "C" bool elden_a830_metal_fence_range(uint32_t *,uint32_t *);
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) {return elden_a830_metal_fence_range(submitted,retired);}
extern "C" bool native_adreno_fences_detail(uint32_t *submitted,uint32_t *retired,uint32_t *) {return elden_a830_metal_fence_range(submitted,retired);}
extern "C" int native_gpu_trace_enabled(void) {return 0;}
extern "C" void native_gpu_trace_record(uint32_t,uint32_t,const uint64_t *,uint32_t) {}
// The request fields validateSwap reads, for the rejection report of LegacyDisplayProbe (the driver defines this table only for macOS).
extern "C" const unsigned native_legacy_request_layout[6]=@LAYOUT@;
'''.replace('@LAYOUT@', '{%d,%d,%d,%d,%d,%d}' % (R['rect0'], R['rect1'], R['masks'], R['options'], R['dims'], R['surfaces'])))
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')
# The keystore state service (AppleKeyStoreState) and its probe: boot-arg gated (offline-key-events=1 / aks=1 / offline-keystore=1), inert otherwise.
keystore_source = ROOT / 'kits/elden/KeyStoreProbe.cpp'
compile_cpp(keystore_source, OUT / 'KeyStoreProbe.o')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keyevents / 'NativeKeyStoreEvents.o', keyevents_late])
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop_out = ROOT / 'build/native-gop-presenter'
gop_late = gop_out / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop_out / 'NativeGOPPresenter.o', gop_late])
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
members = [late, OUT / 'original-bindings.o', OUT / 'original-addresses.o', OUT / 'LegacyDisplayProbe.o',
           OUT / 'LegacyDisplaySupport27.o', gop_late, OUT / 'KeyStoreProbe.o', keyevents_late, *backlight_objects]
run(['xcrun', 'ar', 'rcs', archive, *members])
archive_members = [name for name in run(['xcrun', 'ar', 't', archive], text=True).splitlines()
                   if name not in ('__.SYMDEF', '__.SYMDEF SORTED')]
require(archive_members == [member.name for member in members], 'Unexpected Legacy display archive contents')
sources = [ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp', ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
           ROOT / 'drivers/GopFramebuffer/NativeHalfCodes.h', source, keystore_source, ABI_PATH, board_toml,
           ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp', Path(__file__).resolve(),
           lcd_source, backlight_svc_src, lcd_dir / 'EldenLcd24B156.h', lcd_dir / 'EldenLcdPm.h', *backlight_c, *backlight_headers]


def source_name(path):
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


sources += [ROOT / 'drivers/GopFramebuffer' / name for name in (
    'NativeGOPFlipWire.h', 'EldenScanoutHardware.h', 'EldenScanoutQueue.h', 'EldenLegacyScanout.inc', 'EldenDisplayStageTrace.h')]
sources.append(source.with_name('EldenScanoutHardware.h'))
sources.append(source.with_name('EldenDisplayStageTrace.h'))

(OUT / 'build-report.json').write_text(json.dumps(dict(
    build=BUILD, placeholder=PLACEHOLDER, abi_fixture=str(ABI_PATH), stage_trace_compiled=STAGE_TRACE,
    source_sha256={source_name(p): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'], compiled_object_sha256=sha(obj), archive_sha256=sha(archive),
    display_archive_members=archive_members, backlight_object_sha256={p.name: sha(p) for p in backlight_objects},
    state_request_trace_slot=None if PLACEHOLDER else state_request_slot,
    bindings={n: hex(v) for n, v in bindings.items()}, virtual_entries=len(slots), owned_entries=owned,
    inherited_native_entries=native, original_bindings='fixed-collection-addresses', original_instructions_modified=False), indent=2) + '\n')
print(f'Built the owned Legacy backend on the {BUILD} class: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings'
      + (' (PLACEHOLDER fixture)' if PLACEHOLDER else ''))
