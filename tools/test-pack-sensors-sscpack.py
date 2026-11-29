#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/pack-sensors-sscpack.py and C11 EldenSscPackFs interoperability."""
from __future__ import annotations

import importlib.util
import os
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
PACKER_PATH = REPO_ROOT / 'tools/pack-sensors-sscpack.py'
SENSORS_DIR = REPO_ROOT / 'drivers/sensors'


def load_packer():
    spec = importlib.util.spec_from_file_location('pack_sensors_sscpack', PACKER_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_python_roundtrip(packer) -> None:
    with tempfile.TemporaryDirectory(prefix='sscpack-py-') as td:
        tmp = Path(td)
        # Create directory inputs
        vendor = tmp / 'vendor-sensors'
        (vendor / 'config').mkdir(parents=True)
        (vendor / 'hals.conf').write_text('sensors.ssc.so\n', encoding='utf-8')
        (vendor / 'config/pakala_lsm6dsv_0.json').write_text('{"sensor":"lsm6dsv"}\n', encoding='utf-8')

        persist = tmp / 'persist-sensors'
        (persist / 'registry/registry').mkdir(parents=True)
        (persist / 'registry/sns_reg_version').write_text('version=1\n', encoding='utf-8')
        (persist / 'registry/registry/sensors_registry').write_bytes(b'')

        adsp = tmp / 'adsp-dsp'
        adsp.mkdir()
        (adsp / 'libsns_dynamic_loader_skel.so').write_bytes(b'\x7fELF' + b'\x00' * 60)

        soc0_txt = tmp / 'soc0.txt'
        soc0_txt.write_text('soc_id=639\nfamily=Snapdragon\nmachine=SUNP\n', encoding='utf-8')

        out_pack = tmp / 'pack.bin'
        rc = packer.main([
            '--vendor-sensors', str(vendor),
            '--persist-sensors', str(persist),
            '--adsp-dsp', str(adsp),
            '--soc0', str(soc0_txt),
            '--out', str(out_pack),
        ])
        assert rc == 0
        info = packer.inspect_sscpack(out_pack.read_bytes())
        assert info['magic'] == 'SSCPACK1'
        assert '/sys/devices/soc0/soc_id' in info['paths']
        assert '/.pagani/library_path' in info['paths']
        assert '/mnt/vendor/persist/sensors/registry/sns_reg_version' in info['paths']
        assert '/vendor/etc/sensors/config/pakala_lsm6dsv_0.json' in info['paths']
        assert '/vendor/dsp/adsp/libsns_dynamic_loader_skel.so' in info['paths']

        # Also test tar ingestion equivalence
        vendor_tar = tmp / 'vendor.tar'
        with tarfile.open(vendor_tar, 'w') as tf:
            tf.add(vendor / 'hals.conf', arcname='vendor/etc/sensors/hals.conf')
            tf.add(vendor / 'config/pakala_lsm6dsv_0.json', arcname='vendor/etc/sensors/config/pakala_lsm6dsv_0.json')
        persist_tar = tmp / 'persist.tar'
        with tarfile.open(persist_tar, 'w') as tf:
            tf.add(persist / 'registry/sns_reg_version', arcname='mnt/vendor/persist/sensors/registry/sns_reg_version')
            tf.add(persist / 'registry/registry/sensors_registry', arcname='mnt/vendor/persist/sensors/registry/registry/sensors_registry')
        out_pack2 = tmp / 'pack2.bin'
        rc2 = packer.main([
            '--vendor-sensors', str(vendor_tar),
            '--persist-sensors', str(persist_tar),
            '--adsp-dsp', str(adsp),
            '--soc0', str(soc0_txt),
            '--out', str(out_pack2),
        ])
        assert rc2 == 0
        assert out_pack.read_bytes() == out_pack2.read_bytes(), 'dir and tar packing must be bit-identical'

        # Compile and run C11 EldenSscPackFs harness with ASan/UBSan against the generated pack.bin!
        harness_c = tmp / 'test_c_interop.c'
        harness_c.write_text(
            '#include "EldenSscPackFs.h"\n'
            '#include <assert.h>\n'
            '#include <stdio.h>\n'
            '#include <stdlib.h>\n'
            '#include <string.h>\n'
            'static void *ha(void *c, size_t n) { (void)c; return malloc(n); }\n'
            'static void hf(void *c, void *p, size_t n) { (void)c; (void)n; free(p); }\n'
            'int main(int argc, char **argv) {\n'
            '    assert(argc == 2);\n'
            '    FILE *fp = fopen(argv[1], "rb"); assert(fp);\n'
            '    fseek(fp, 0, SEEK_END); long sz = ftell(fp); rewind(fp);\n'
            '    uint8_t *buf = malloc((size_t)sz); assert(buf && fread(buf, 1, (size_t)sz, fp) == (size_t)sz);\n'
            '    fclose(fp);\n'
            '    EldenSscPackFs fs;\n'
            '    assert(elden_sscpack_init(&fs, buf, (size_t)sz, ha, hf, NULL) == 0);\n'
            '    int fd = elden_sscpack_open(&fs, "/sys/devices/soc0/soc_id", "rb"); assert(fd > 0);\n'
            '    char s[16] = {0}; uint32_t nr = 0; int eof = 0;\n'
            '    assert(elden_sscpack_read(&fs, fd, s, 15, &nr, &eof) == 0 && strcmp(s, "639\\n") == 0);\n'
            '    assert(elden_sscpack_close(&fs, fd) == 0);\n'
            '    fd = elden_sscpack_open_with_env(&fs, "ADSP_LIBRARY_PATH", ";", "libsns_dynamic_loader_skel.so", "rb");\n'
            '    assert(fd > 0);\n'
            '    uint8_t elf[4] = {0};\n'
            '    assert(elden_sscpack_read(&fs, fd, elf, 4, &nr, &eof) == 0 && elf[0] == 0x7f && elf[1] == \'E\');\n'
            '    assert(elden_sscpack_close(&fs, fd) == 0);\n'
            '    assert(elden_sscpack_open(&fs, "/vendor/etc/sensors/x", "wb") < 0);\n'
            '    fd = elden_sscpack_open(&fs, "/persist/sensors/registry/test.csv", "wb"); assert(fd > 0);\n'
            '    uint32_t nw = 0; assert(elden_sscpack_write(&fs, fd, "ok\\n", 3, &nw) == 0 && nw == 3);\n'
            '    assert(elden_sscpack_close(&fs, fd) == 0);\n'
            '    assert(elden_sscpack_exists(&fs, "/mnt/vendor/persist/sensors/registry/test.csv") == 1);\n'
            '    elden_sscpack_destroy(&fs); assert(fs.heap_used == 0);\n'
            '    free(buf);\n'
            '    printf("PASS: C11 EldenSscPackFs interop with pack-sensors-sscpack.py\\n");\n'
            '    return 0;\n'
            '}\n',
            encoding='utf-8',
        )
        harness_bin = tmp / 'test_c_interop'
        cc = os.environ.get('CC', 'cc')
        subprocess.run([
            cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-g',
            f'-I{SENSORS_DIR}',
            str(SENSORS_DIR / 'EldenSscPackFs.c'), str(harness_c),
            '-o', str(harness_bin),
        ], check=True)
        subprocess.run([str(harness_bin), str(out_pack)], check=True)


def main() -> int:
    packer = load_packer()
    test_python_roundtrip(packer)
    print('PASS: test-pack-sensors-sscpack.py (dir + tar bit-exact + C11 ASan/UBSan interop)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
