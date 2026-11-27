#!/usr/bin/env python3
"""Build the 125-object Peach HW2.0 Ath12kWifi C runtime (arm64e-apple-ios27.0)
AND the thin arm64e-apple-ios27.0 unixnu-wpa_supplicant 2.12 binary for 24B156.

Zero edits to reference repositories. All outputs live under --output.
"""
import argparse
import gzip
import hashlib
import io
import json
import os
import shlex
import shutil
import subprocess
import sys
import tarfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

UNI_ELDEN = Path(os.environ.get('ELDEN_LEGACY_BOARD_DIR', './third_party/elden-legacy'))
PEACH_PATCH_DIR = UNI_ELDEN / 'drivers/EldenWifi/peach'
SHENG_BUILD = Path(os.environ.get('UNIXNU_ATH12K_BUILDER', './third_party/UniXNU/scripts/build-ath12k-wifi.py'))
COMPONENT_REPO = Path(os.environ.get('ATH12K_COMPONENT_DIR', './drivers/wifi/component'))
COMPONENT_REV = '5f7f5a8a9f02f7ab45ed10a2f226e348c519a838'
WIFI_ROOT = Path(os.environ.get('ELDEN_WIFI_WORK_DIR', str(Path(__file__).resolve().parent)))
LINUX_ARCHIVE = WIFI_ROOT / 'linux-runtime-export/linux.tar.gz'
SUPPLICANT_ARCHIVE = WIFI_ROOT / 'wpa_supplicant-2.12.tar.gz'
BACKPORT_DIR = WIFI_ROOT / 'prepared-peach'
LLVM_BIN = Path('/opt/homebrew/opt/llvm/bin')
KERNEL_REF = Path('<ELDEN_REPO>/drivers/.24b156-home-direct.v3/out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf')
TRIPLE = 'arm64e-apple-ios27.0'


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def sha256_file(p: Path) -> str:
    return sha256_bytes(p.read_bytes())


def git_archive(repo: Path, rev: str) -> bytes:
    return subprocess.check_output(['git', '-c', 'core.autocrlf=false', '-c', 'core.eol=lf', '-C', str(repo), 'archive', rev])


def stage_component(out: Path) -> Path:
    module = out / 'component'
    if (module / 'out/elden-24b156-prepared.json').is_file():
        print('[stage] reusing already-prepared component tree:', module)
        return module
    if module.exists():
        shutil.rmtree(module)
    module.mkdir(parents=True)

    with tarfile.open(fileobj=io.BytesIO(git_archive(COMPONENT_REPO, COMPONENT_REV))) as t:
        t.extractall(module, filter='data')

    linux_meta = json.loads((PEACH_PATCH_DIR / 'runtime-linux-input.json').read_text())
    raw_linux = gzip.decompress(LINUX_ARCHIVE.read_bytes())
    assert sha256_bytes(raw_linux) == linux_meta['tar_sha256'], 'Linux archive SHA mismatch'

    base = module / 'deps/linux'
    base.mkdir(parents=True)
    with tarfile.open(fileobj=io.BytesIO(raw_linux)) as t:
        t.extractall(base, filter='data')

    backport = json.loads((BACKPORT_DIR / 'result.json').read_text())
    assert backport['base_commit'] == linux_meta['commit']
    for rel, info in backport['files'].items():
        dst = base / rel
        data = (BACKPORT_DIR / 'tree' / rel).read_bytes()
        assert sha256_bytes(data) == info['output_sha256']
        if info['base_sha256']:
            assert sha256_file(dst) == info['base_sha256']
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)

    lock = json.loads((module / 'tools/source-lock.json').read_text())
    assert sha256_file(SUPPLICANT_ARCHIVE) == lock['supplicant']['sha256']
    sup_dst = module / 'deps' / lock['supplicant']['archive']
    shutil.copyfile(SUPPLICANT_ARCHIVE, sup_dst)
    with tarfile.open(sup_dst) as t:
        t.extractall(module / 'deps', filter='data')

    # Replace fetch-sources.py with an offline verifier so prepare.sh never touches network
    (module / 'out').mkdir(exist_ok=True)
    identity = {
        'target': TRIPLE,
        'component_rev': COMPONENT_REV,
        'linux_rev': linux_meta['commit'],
        'supplicant_sha256': lock['supplicant']['sha256'],
        'peach_patch_sha256': backport['patch_sha256'],
    }
    (module / 'out/source-identity.json').write_text(json.dumps(identity, indent=2) + '\n')
    (module / 'tools/fetch-sources.py').write_text(
        'import sys\nprint("offline verified snapshot ok")\n'
    )

    print('[stage] running Ath12kWifi tools/prepare.sh ...')
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    with (out / 'prepare.log').open('w') as log:
        subprocess.run(['bash', str(module / 'tools/prepare.sh')], env=env, stdout=log, stderr=subprocess.STDOUT, check=True)

    # Apply Elden Peach runtime fixes (MHI status read + PCI MSI/lifecycle + Platform shutdown)
    sys.path.insert(0, str(PEACH_PATCH_DIR))
    from MhiReadPatch import patch as patch_mhi_read
    from PlatformShutdownPatch import patch as patch_platform_shutdown

    mhi_boot = module / 'out/mhi-src/boot.c'
    mhi_boot.write_bytes(patch_mhi_read(mhi_boot.read_bytes()))

    for rel, key in [
        ('src/nw_pci.c', 'nw_pci.c'),
        ('src/nw_wifi.c', 'nw_wifi.c'),
        ('out/mhi-src/main.c', 'main.c'),
    ]:
        p = module / rel
        p.write_bytes(patch_platform_shutdown(key, p.read_bytes()))

    shutil.copyfile(UNI_ELDEN / 'drivers/EldenWifi/PlatformShutdownApi.h', module / 'include/PlatformShutdownApi.h')
    pwrseq_dst = module / 'out/pinned/linux/pwrseq/qcom_wcn.h'
    pwrseq_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(base / 'include/linux/pwrseq/qcom_wcn.h', pwrseq_dst)

    # Guard dead ath12k debug symbols under CONFIG_ATH12K_DEBUG (-Oz fileset budget)
    ndbg = module / 'src/nw_debug.c'
    ndbg_txt = ndbg.read_text()
    if '#ifdef CONFIG_ATH12K_DEBUG' not in ndbg_txt:
        ndbg_txt = ndbg_txt.replace(
            'void __ath12k_dbg(',
            '#ifdef CONFIG_ATH12K_DEBUG\nvoid __ath12k_dbg(',
            1,
        ) + '\n#endif\n'
        ndbg.write_text(ndbg_txt)

    # Peach HW2.0 parity fixes vs working tb322fc-linux-kernel:
    # 1) Restore `if (!ag->mlo_capable) return 0;` in ath12k_host_cap_parse_mlo
    # 2) Gate TLV 0x33 (nw_on_demand_mem) on nw_on_demand_ddr (never force unconditionally)
    # 3) Log PHY_CAP_RESP at ath12k_info level so capabilities are visible in usb.log
    qmi_c = module / 'out/ath12k-src/qmi.c'
    qmi_txt = qmi_c.read_text()
    mlo_target = '\tif (!ab->qmi.num_radios || ab->qmi.num_radios == U8_MAX) {'
    assert qmi_txt.count(mlo_target) == 1, 'mlo target mismatch'
    qmi_txt = qmi_txt.replace(
        mlo_target,
        '\tif (!ag->mlo_capable) {\n'
        '\t\tath12k_dbg(ab, ATH12K_DBG_QMI, "MLO is disabled hence skip QMI MLO cap\\n");\n'
        '\t\treturn 0;\n'
        '\t}\n\n' + mlo_target,
        1,
    )
    odm_target = '\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;'
    assert qmi_txt.count(odm_target) == 1, 'nw_on_demand_mem target mismatch'
    qmi_txt = qmi_txt.replace(
        odm_target,
        '\tif (nw_on_demand_ddr) {\n\t\treq.nw_on_demand_mem_valid = 1;\n\t\treq.nw_on_demand_mem = 1;\n\t}',
        1,
    )
    phy_target = (
        '\tath12k_dbg(ab, ATH12K_DBG_QMI,\n'
        '\t\t   "phy capability resp valid %d single_chip_mlo_support %d valid %d num_phy %d valid %d board_id %d\\n",\n'
        '\t\t   resp.single_chip_mlo_support_valid, resp.single_chip_mlo_support,\n'
        '\t\t   resp.num_phy_valid, resp.num_phy,\n'
        '\t\t   resp.board_id_valid, resp.board_id);'
    )
    assert qmi_txt.count(phy_target) == 1, 'phy_cap target mismatch'
    qmi_txt = qmi_txt.replace(
        phy_target,
        '\tath12k_info(ab,\n'
        '\t\t    "phy capability resp valid %d single_chip_mlo_support %d valid %d num_phy %d valid %d board_id %d on_demand_ddr %u\\n",\n'
        '\t\t    resp.single_chip_mlo_support_valid, resp.single_chip_mlo_support,\n'
        '\t\t    resp.num_phy_valid, resp.num_phy,\n'
        '\t\t    resp.board_id_valid, resp.board_id, nw_on_demand_ddr);',
        1,
    )
    qmi_c.write_text(qmi_txt)

    # 4) Keep Peach (0x110e) hardware default 512B MRRS (0x2810) instead of clamping to 128B (0x0810)
    nwpci = module / 'src/nw_pci.c'
    nwpci_txt = nwpci.read_text()
    mrrs_target = (
        '  { u32 ctl = 0; int rc = nw_board->cfg_read(0x80000008, 2, &ctl);\n'
        '    if (!rc) rc = nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u);\n'
        '    if (!rc) rc = nw_board->cfg_read(0x80000008, 2, &sub_ctl_after);\n'
        '    if (!rc && sub_ctl_after != (ctl & ~0x7000u)) rc = -EIO;\n'
        '    if (rc) { g_drv = 0; return rc; }\n'
        '    lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); }'
    )
    assert nwpci_txt.count(mrrs_target) == 1, 'mrrs target mismatch'
    nwpci_txt = nwpci_txt.replace(
        mrrs_target,
        '  { u32 ctl = 0; int rc = nw_board->cfg_read(0x80000008, 2, &ctl);\n'
        '    if (!rc && nw_board->device_id != 0x110e) {\n'
        '      rc = nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u);\n'
        '      if (!rc) rc = nw_board->cfg_read(0x80000008, 2, &sub_ctl_after);\n'
        '      if (!rc && sub_ctl_after != (ctl & ~0x7000u)) rc = -EIO;\n'
        '    } else if (!rc) {\n'
        '      sub_ctl_after = ctl;\n'
        '    }\n'
        '    if (rc) { g_drv = 0; return rc; }\n'
        '    lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); }',
        1,
    )
    nwpci.write_text(nwpci_txt)

    # 5) Flush posted writes after PCIE_SOC_GLOBAL_RESET in ath12k/pci.c
    pcic = module / 'out/ath12k-src/pci.c'
    pcic_txt = pcic.read_text()
    rst_target = '\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);'
    assert pcic_txt.count(rst_target) == 2, 'global reset write count mismatch'
    pcic_txt = pcic_txt.replace(
        rst_target,
        rst_target + '\n\t(void)ath12k_pci_read32(ab, PCIE_SOC_GLOBAL_RESET);',
    )
    pcic.write_text(pcic_txt)

    # 6) Patch ath12k peer_id == 0 bug (Peach FW validly assigns peer_id 0 on reconnect;
    #    upstream Linux 7.0.14 dp_peer.c/dp_rx.c/dp_mon.c reject !peer_id, dropping 100% of Join #2 RX data!)
    dp_peer_c = module / 'out/ath12k-src/dp_peer.c'
    dpp_txt = dp_peer_c.read_text()
    dpp_target = '\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)'
    assert dpp_txt.count(dpp_target) == 1, 'dp_peer peer_id target mismatch'
    dpp_txt = dpp_txt.replace(dpp_target, '\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)', 1)
    dp_peer_c.write_text(dpp_txt)

    dp_rx_c = module / 'out/ath12k-src/dp_rx.c'
    dpr_txt = dp_rx_c.read_text()
    dpr_target = '\tif (rxcb->peer_id)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);'
    assert dpr_txt.count(dpr_target) == 1, 'dp_rx peer_id target mismatch'
    dpr_txt = dpr_txt.replace(
        dpr_target,
        '\tif (rxcb->peer_id != HAL_INVALID_PEERID)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);',
        1,
    )
    dp_rx_c.write_text(dpr_txt)

    dp_mon_c = module / 'out/ath12k-src/wifi7/dp_mon.c'
    dpm_txt = dp_mon_c.read_text()
    dpm_target = '\t\tif (peer_id)\n\t\t\tppdu_info->peer_id = peer_id;'
    assert dpm_txt.count(dpm_target) == 1, 'dp_mon peer_id target mismatch'
    dpm_txt = dpm_txt.replace(
        dpm_target,
        '\t\tif (peer_id != HAL_INVALID_PEERID)\n\t\t\tppdu_info->peer_id = peer_id;',
        1,
    )
    dp_mon_c.write_text(dpm_txt)

    # 7) Tune Peach scan dwell times (35ms active / 110ms passive vs 50ms/150ms) for ~1s responsive scans
    wmi_c = module / 'out/ath12k-src/wmi.c'
    wmi_txt = wmi_c.read_text()
    wmi_target = '\targ->dwell_time_active = 50;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 150;'
    assert wmi_txt.count(wmi_target) == 1, 'wmi dwell_time target mismatch'
    wmi_txt = wmi_txt.replace(
        wmi_target,
        '\targ->dwell_time_active = 35;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 110;',
        1,
    )
    wmi_c.write_text(wmi_txt)

    # 8) Add nw_wifi_scan_frequencies() + nw_wifi_abort_scan() + non-DFS 2.4/5 GHz default scan
    abi_h = module / 'include/nw_abi.h'
    abi_txt = abi_h.read_text()
    abi_target = 'int nw_wifi_scan(const uint8_t *ssid, size_t len);                       /* ssid may be NULL (all networks) */'
    assert abi_txt.count(abi_target) == 1, 'nw_abi scan target mismatch'
    abi_txt = abi_txt.replace(
        abi_target,
        abi_target + '\n'
        'int nw_wifi_scan_frequencies(const uint8_t *ssid, size_t len, const uint32_t *freqs, size_t count);\n'
        'void nw_wifi_abort_scan(void);',
        1,
    )
    abi_h.write_text(abi_txt)

    ctl_h = module / 'src/nw_cfg80211_control.h'
    ctlh_txt = ctl_h.read_text()
    ctlh_target = 'int nw_cfg80211_set_power(int enabled);'
    assert ctlh_txt.count(ctlh_target) == 1, 'nw_cfg80211_control.h target mismatch'
    ctlh_txt = ctlh_txt.replace(
        ctlh_target,
        ctlh_target + '\n'
        'void nw_cfg80211_set_scan_frequencies(const uint32_t *freqs, size_t count);\n'
        'void nw_cfg80211_abort_scan(void);',
        1,
    )
    ctl_h.write_text(ctlh_txt)

    ctl_c = module / 'src/nw_cfg80211_control.c'
    ctlc_txt = ctl_c.read_text()
    ctlc_scan_head = 'static int scan(struct cfg80211_registered_device *rdev, const struct nw_control_view *view) {'
    assert ctlc_txt.count(ctlc_scan_head) == 1, 'nw_cfg80211_control.c scan head mismatch'
    ctlc_txt = ctlc_txt.replace(
        ctlc_scan_head,
        'static u32 pending_scan_freqs[32];\n'
        'static unsigned pending_scan_freq_count;\n'
        'void nw_cfg80211_set_scan_frequencies(const uint32_t *freqs, size_t count) {\n'
        '  if (!freqs || !count) { pending_scan_freq_count = 0; return; }\n'
        '  if (count > 32) count = 32;\n'
        '  memcpy(pending_scan_freqs, freqs, count * sizeof(u32));\n'
        '  pending_scan_freq_count = count;\n'
        '}\n'
        'void nw_cfg80211_abort_scan(void) {\n'
        '  if (!primary || !primary->ieee80211_ptr) return;\n'
        '  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n'
        '  if (!rdev || !rdev->ops || !rdev->ops->abort_scan) return;\n'
        '  rtnl_lock();\n'
        '  wiphy_lock(&rdev->wiphy);\n'
        '  if (rdev->scan_req && !rdev->scan_msg)\n'
        '    rdev_abort_scan(rdev, primary->ieee80211_ptr);\n'
        '  wiphy_unlock(&rdev->wiphy);\n'
        '  rtnl_unlock();\n'
        '}\n' + ctlc_scan_head,
        1,
    )
    ctlc_band_loop = (
        '  for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {\n'
        '    struct ieee80211_supported_band *supported = wiphy->bands[band];\n'
        '    if (!supported) continue;\n'
        '    request->req.rates[band] = (1U << supported->n_bitrates) - 1;\n'
        '    if (freq_bytes) continue;\n'
        '    for (unsigned i = 0; i < supported->n_channels; i++)\n'
        '      if (!(supported->channels[i].flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ)))\n'
        '        request->req.channels[request->req.n_channels++] = &supported->channels[i];\n'
        '  }'
    )
    assert ctlc_txt.count(ctlc_band_loop) == 1, 'nw_cfg80211_control.c band loop mismatch'
    ctlc_txt = ctlc_txt.replace(
        ctlc_band_loop,
        '  if (!freq_bytes && pending_scan_freq_count) {\n'
        '    unsigned want = pending_scan_freq_count;\n'
        '    pending_scan_freq_count = 0;\n'
        '    for (unsigned i = 0; i < want && request->req.n_channels < channels; i++) {\n'
        '      struct ieee80211_channel *channel = ieee80211_get_channel(wiphy, pending_scan_freqs[i]);\n'
        '      if (!channel || (channel->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ)))\n'
        '        continue;\n'
        '      bool dup = false;\n'
        '      for (unsigned j = 0; j < request->req.n_channels; j++)\n'
        '        if (request->req.channels[j] == channel) { dup = true; break; }\n'
        '      if (!dup) request->req.channels[request->req.n_channels++] = channel;\n'
        '    }\n'
        '  }\n'
        '  const bool explicit_chans = freq_bytes != 0 || request->req.n_channels != 0;\n'
        '  for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {\n'
        '    struct ieee80211_supported_band *supported = wiphy->bands[band];\n'
        '    if (!supported) continue;\n'
        '    request->req.rates[band] = (1U << supported->n_bitrates) - 1;\n'
        '    if (explicit_chans) continue;\n'
        '    if (band == NL80211_BAND_6GHZ) continue;\n'
        '    for (unsigned i = 0; i < supported->n_channels; i++)\n'
        '      if (!(supported->channels[i].flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ | IEEE80211_CHAN_RADAR)))\n'
        '        request->req.channels[request->req.n_channels++] = &supported->channels[i];\n'
        '  }',
        1,
    )
    ctlc_attempt = '  rtnl_lock(); dev_close(primary); generation++; snapshot_free();'
    assert ctlc_txt.count(ctlc_attempt) == 1, 'nw_cfg80211_control.c begin_attempt mismatch'
    ctlc_txt = ctlc_txt.replace(ctlc_attempt, '  pending_scan_freq_count = 0;\n' + ctlc_attempt, 1)
    ctlc_power = '  if (!enabled) { radio_enabled = false; dev_close(primary); }'
    assert ctlc_txt.count(ctlc_power) == 1, 'nw_cfg80211_control.c set_power mismatch'
    ctlc_txt = ctlc_txt.replace(ctlc_power, '  pending_scan_freq_count = 0;\n' + ctlc_power, 1)
    ctl_c.write_text(ctlc_txt)

    mainline_c = module / 'src/nw_mainline.c'
    ml_txt = mainline_c.read_text()
    ui_target = 'struct ui_request { unsigned operation, frequency; u8 ssid[32], ssid_length, bssid[6], has_bssid; char password[64]; u8 password_length, enabled; };'
    assert ml_txt.count(ui_target) == 1, 'nw_mainline ui_request target mismatch'
    ml_txt = ml_txt.replace(
        ui_target,
        'struct ui_request { unsigned operation, frequency; u32 scan_freqs[32]; u8 scan_freq_count; u8 ssid[32], ssid_length, bssid[6], has_bssid; char password[64]; u8 password_length, enabled; };',
        1,
    )
    ack_target = 'static bool scan_ack_pending;'
    assert ml_txt.count(ack_target) == 1, 'nw_mainline scan_ack_pending mismatch'
    ml_txt = ml_txt.replace(ack_target, 'static bool scan_ack_pending;\nstatic bool scan_abort_pending;', 1)
    init_target = '  join_waiting = false; join_deadline = 0;'
    assert ml_txt.count(init_target) == 1, 'nw_mainline init target mismatch'
    ml_txt = ml_txt.replace(init_target, init_target + ' scan_abort_pending = false;', 1)
    scan_fn_target = (
        'int nw_wifi_scan(const u8 *ssid, size_t length) {\n'
        '  if (length > 32 || (length && !ssid)) return -EINVAL;\n'
        '  lx_shared_spin_lock(&boundary_lock);\n'
        '  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }\n'
        '  if (scan_waiting) { lx_shared_spin_unlock(&boundary_lock); return 0; } /* Coalesce duplicate UI scan requests. */\n'
        '  if (!ui.operation || ui.operation == NW_CONTROL_SCAN_REQUEST) {\n'
        '    memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_SCAN_REQUEST;\n'
        '    ui.ssid_length = length; if (length) memcpy(ui.ssid, ssid, length);\n'
        '    scan_waiting = true; scan_deadline = lx_now_ms() + 12000;\n'
        '  } else scan_ack_pending = true;\n'
        '  lx_shared_spin_unlock(&boundary_lock); return 0;\n'
        '}'
    )
    assert ml_txt.count(scan_fn_target) == 1, 'nw_mainline nw_wifi_scan target mismatch'
    ml_txt = ml_txt.replace(
        scan_fn_target,
        'int nw_wifi_scan_frequencies(const u8 *ssid, size_t length, const u32 *freqs, size_t freq_count) {\n'
        '  if (length > 32 || (length && !ssid)) return -EINVAL;\n'
        '  lx_shared_spin_lock(&boundary_lock);\n'
        '  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }\n'
        '  if (scan_waiting) { lx_shared_spin_unlock(&boundary_lock); return 0; } /* Coalesce duplicate UI scan requests. */\n'
        '  if (!ui.operation || ui.operation == NW_CONTROL_SCAN_REQUEST) {\n'
        '    memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_SCAN_REQUEST;\n'
        '    ui.ssid_length = length; if (length) memcpy(ui.ssid, ssid, length);\n'
        '    if (freqs && freq_count) {\n'
        '      if (freq_count > 32) freq_count = 32;\n'
        '      memcpy(ui.scan_freqs, freqs, freq_count * sizeof(u32));\n'
        '      ui.scan_freq_count = (u8)freq_count;\n'
        '    }\n'
        '    scan_waiting = true; scan_deadline = lx_now_ms() + 15000;\n'
        '  } else scan_ack_pending = true;\n'
        '  lx_shared_spin_unlock(&boundary_lock); return 0;\n'
        '}\n'
        'int nw_wifi_scan(const u8 *ssid, size_t length) {\n'
        '  return nw_wifi_scan_frequencies(ssid, length, NULL, 0);\n'
        '}\n'
        'void nw_wifi_abort_scan(void) {\n'
        '  lx_shared_spin_lock(&boundary_lock);\n'
        '  if (!stopping) {\n'
        '    if (ui.operation == NW_CONTROL_SCAN_REQUEST) {\n'
        '      memzero_explicit(&ui, sizeof(ui));\n'
        '      if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }\n'
        '    }\n'
        '    scan_abort_pending = true;\n'
        '  }\n'
        '  lx_shared_spin_unlock(&boundary_lock);\n'
        '}',
        1,
    )
    run_scan_target = '  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);\n  if (scan_ack && nw_events.scan_done) nw_events.scan_done();'
    assert ml_txt.count(run_scan_target) == 1, 'nw_mainline run scan target mismatch'
    ml_txt = ml_txt.replace(
        run_scan_target,
        '  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n'
        '  bool do_abort = scan_abort_pending; scan_abort_pending = false;\n'
        '  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);\n'
        '  if (do_abort && !power_changing) nw_cfg80211_abort_scan();\n'
        '  if (scan_ack && nw_events.scan_done) nw_events.scan_done();',
        1,
    )
    send_scan_target = (
        '    } else if (!result && pending.operation == NW_CONTROL_SCAN_REQUEST && pending.ssid_length) {\n'
        '      result = nw_control_put(&b, NW_CONTROL_ATTR_SSID, pending.ssid, pending.ssid_length);\n'
        '    }'
    )
    assert ml_txt.count(send_scan_target) == 1, 'nw_mainline send scan target mismatch'
    ml_txt = ml_txt.replace(
        send_scan_target,
        '    } else if (!result && pending.operation == NW_CONTROL_SCAN_REQUEST) {\n'
        '      nw_cfg80211_set_scan_frequencies(pending.scan_freqs, pending.scan_freq_count);\n'
        '      if (pending.ssid_length)\n'
        '        result = nw_control_put(&b, NW_CONTROL_ATTR_SSID, pending.ssid, pending.ssid_length);\n'
        '    }',
        1,
    )
    mainline_c.write_text(ml_txt)

    # 9) Wi-Fi TX throughput & backpressure fixes (Tier 2):
    #    - Run nw_mainline_run() before lx_pump() so TX frames submit before completion/RX polling
    #    - Grow DMA SKB buffer pool from 1 MiB to 4 MiB for high-rate TCP bursts
    #    - Grow boundary TX queue (256/512 KiB -> 1024/2048 KiB) and transmit() burst budget (64/2ms -> 128/4ms)
    #    - Skip redundant lx_dma_sync() on DMA_TO_DEVICE unmap (device-read-only TX completion)
    nwwifi_c = module / 'src/nw_wifi.c'
    nww_txt = nwwifi_c.read_text()
    pool_target = '  nw_wifi_buffer_pool_configure(1024 * 1024);'
    assert nww_txt.count(pool_target) == 1, 'nw_wifi buffer pool target mismatch'
    nww_txt = nww_txt.replace(pool_target, '  nw_wifi_buffer_pool_configure(4 * 1024 * 1024);', 1)
    step_target = '  static unsigned last_frames; nw_wifi_control_poll(); lx_pump(); nw_mainline_run(); wmi_stuck();'
    assert nww_txt.count(step_target) == 1, 'nw_wifi step order target mismatch'
    nww_txt = nww_txt.replace(
        step_target,
        '  static unsigned last_frames; nw_wifi_control_poll(); nw_mainline_run(); lx_pump(); wmi_stuck();',
        1,
    )
    nwwifi_c.write_text(nww_txt)

    ml_txt = mainline_c.read_text()
    q_target = '  if (stopping || status.state != NW_STA_UP || tx_count >= 256 || tx_bytes + length > 512 * 1024) {'
    assert ml_txt.count(q_target) == 1, 'nw_mainline queue_packet limit mismatch'
    ml_txt = ml_txt.replace(
        q_target,
        '  if (stopping || status.state != NW_STA_UP || tx_count >= 1024 || tx_bytes + length > 2048 * 1024) {',
        1,
    )
    bud_target = '  for (unsigned budget = 0; budget < 64; budget++) {'
    assert ml_txt.count(bud_target) == 1, 'nw_mainline transmit budget mismatch'
    ml_txt = ml_txt.replace(bud_target, '  for (unsigned budget = 0; budget < 128; budget++) {', 1)
    ns_target = '    if (lx_now_ns() - started >= 2000000ULL) return;'
    assert ml_txt.count(ns_target) == 1, 'nw_mainline transmit time budget mismatch'
    ml_txt = ml_txt.replace(ns_target, '    if (lx_now_ns() - started >= 4000000ULL) return;', 1)
    mainline_c.write_text(ml_txt)

    lxos_h = module / 'shim/include/lx_os.h'
    lxos_txt = lxos_h.read_text()
    unmap_target = '#define dma_unmap_single(d, h, n, dir) lx_dma_sync(d, h, n, dir)'
    assert lxos_txt.count(unmap_target) == 1, 'lx_os dma_unmap_single target mismatch'
    lxos_txt = lxos_txt.replace(
        unmap_target,
        '#define dma_unmap_single(d, h, n, dir) ((dir) == DMA_TO_DEVICE ? (void)0 : lx_dma_sync((d), (h), (n), (dir)))',
        1,
    )
    lxos_h.write_text(lxos_txt)

    # 10) Round 21: WMI STA Power Save (WMI_STA_PS_MODE_ENABLED), dark-screen poll throttle, and MHI PM telemetry
    abi_txt = abi_h.read_text()
    abi_ps_target = 'void nw_wifi_power(int enabled);                  /* queue radio on/off on the wireless worker */'
    assert abi_txt.count(abi_ps_target) == 1, 'nw_abi power_save target mismatch'
    abi_txt = abi_txt.replace(
        abi_ps_target,
        abi_ps_target + '\n'
        'void nw_wifi_set_power_save(int enabled, int timeout_ms); /* queue 802.11 STA PS on the wireless worker */\n'
        'void nw_wifi_set_screen_off(int screen_off);              /* throttle idle link polling while display is off */\n'
        'void nw_wifi_pm_stats(char *text, int size);              /* MHI M0/M2/M3 and STA PS snapshot */',
        1,
    )
    abi_h.write_text(abi_txt)

    ctlh_txt = ctl_h.read_text()
    assert ctlh_txt.count(ctlh_target) == 1, 'nw_cfg80211_control.h ps target mismatch'
    ctlh_txt = ctlh_txt.replace(
        ctlh_target,
        ctlh_target + '\nint nw_cfg80211_set_power_save(int enabled, int timeout_ms);',
        1,
    )
    ctl_h.write_text(ctlh_txt)

    ctlc_txt = ctl_c.read_text()
    ctlc_ps_target = 'int nw_cfg80211_set_power(int enabled) {'
    assert ctlc_txt.count(ctlc_ps_target) == 1, 'nw_cfg80211_control.c ps target mismatch'
    ctlc_txt = ctlc_txt.replace(
        ctlc_ps_target,
        'int nw_cfg80211_set_power_save(int enabled, int timeout_ms) {\n'
        '  if (!primary || !primary->ieee80211_ptr) return -ENODEV;\n'
        '  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n'
        '  if (!rdev || !rdev->ops || !rdev->ops->set_power_mgmt) return -EOPNOTSUPP;\n'
        '  if (timeout_ms <= 0) timeout_ms = 100;\n'
        '  rtnl_lock();\n'
        '  wiphy_lock(&rdev->wiphy);\n'
        '  int result = rdev->ops->set_power_mgmt(&rdev->wiphy, primary, !!enabled, timeout_ms);\n'
        '  wiphy_unlock(&rdev->wiphy);\n'
        '  rtnl_unlock();\n'
        '  lx_log(6, "wifi: power_save enabled=%d timeout=%dms rc=%d", !!enabled, timeout_ms, result);\n'
        '  return result;\n'
        '}\n' + ctlc_ps_target,
        1,
    )
    ctl_c.write_text(ctlc_txt)

    ml_txt = mainline_c.read_text()
    ml_radio_target = 'static struct { bool pending, enabled; unsigned revision; } radio;'
    assert ml_txt.count(ml_radio_target) == 1, 'nw_mainline radio target mismatch'
    ml_txt = ml_txt.replace(
        ml_radio_target,
        ml_radio_target + '\nstatic struct { bool pending, enabled; int timeout_ms; unsigned revision; } ps_req;',
        1,
    )
    ml_init_target = '  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;'
    assert ml_txt.count(ml_init_target) == 1, 'nw_mainline ps_req init target mismatch'
    ml_txt = ml_txt.replace(
        ml_init_target,
        ml_init_target + ' memset(&ps_req, 0, sizeof(ps_req)); ps_req.timeout_ms = 100;',
        1,
    )
    ml_port_target = '      status.state = NW_STA_UP; status.result = NW_RES_OK;\n      lx_shared_spin_unlock(&boundary_lock); if (nw_events.connect_done) nw_events.connect_done(NW_RES_OK); return;'
    assert ml_txt.count(ml_port_target) == 1, 'nw_mainline set_port ps target mismatch'
    ml_txt = ml_txt.replace(
        ml_port_target,
        '      status.state = NW_STA_UP; status.result = NW_RES_OK;\n      if (ps_req.enabled) ps_req.pending = true;\n      lx_shared_spin_unlock(&boundary_lock); if (nw_events.connect_done) nw_events.connect_done(NW_RES_OK); return;',
        1,
    )
    ml_pwr_fn_target = 'void nw_wifi_power(int enabled) {'
    assert ml_txt.count(ml_pwr_fn_target) == 1, 'nw_mainline nw_wifi_power target mismatch'
    ml_txt = ml_txt.replace(
        ml_pwr_fn_target,
        'void nw_wifi_set_power_save(int enabled, int timeout_ms) {\n'
        '  lx_shared_spin_lock(&boundary_lock);\n'
        '  ps_req.pending = true; ps_req.enabled = !!enabled;\n'
        '  ps_req.timeout_ms = timeout_ms > 0 ? timeout_ms : 100;\n'
        '  ps_req.revision++;\n'
        '  lx_shared_spin_unlock(&boundary_lock);\n'
        '}\n' + ml_pwr_fn_target,
        1,
    )
    ml_run_ps_target = '  if (power_changing) { memzero_explicit(&pending, sizeof(pending)); nw_mainline_poll(); return; }'
    assert ml_txt.count(ml_run_ps_target) == 1, 'nw_mainline run ps target mismatch'
    ml_txt = ml_txt.replace(
        ml_run_ps_target,
        ml_run_ps_target + '\n'
        '  bool ps_pending, ps_enabled; int ps_timeout; unsigned ps_revision;\n'
        '  lx_shared_spin_lock(&boundary_lock);\n'
        '  ps_pending = ps_req.pending; ps_enabled = ps_req.enabled; ps_timeout = ps_req.timeout_ms; ps_revision = ps_req.revision;\n'
        '  lx_shared_spin_unlock(&boundary_lock);\n'
        '  if (ps_pending) {\n'
        '    struct net_device *dev = nw_cfg80211_primary();\n'
        '    if (dev && dev->ieee80211_ptr) {\n'
        '      struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(dev->ieee80211_ptr->wiphy);\n'
        '      if (hw) hw->conf.dynamic_ps_timeout = ps_timeout > 0 ? ps_timeout : 100;\n'
        '    }\n'
        '    int ps_rc = nw_cfg80211_set_power_save(ps_enabled, ps_timeout);\n'
        '    if (ps_rc != -ENODEV) {\n'
        '      lx_shared_spin_lock(&boundary_lock); if (ps_req.revision == ps_revision) ps_req.pending = false; lx_shared_spin_unlock(&boundary_lock);\n'
        '    }\n'
        '  }',
        1,
    )
    mainline_c.write_text(ml_txt)

    nww_txt = nwwifi_c.read_text()
    nww_sig_target = (
        '  static u64 next_signal;\n'
        '  if (g_hw && lx_now_ms() >= next_signal) {\n'
        '    next_signal = lx_now_ms() + 1000;\n'
        '    char link[128]; nw_wifi_link_state(link, sizeof(link));\n'
        '    receive_report();\n'
        '  }'
    )
    assert nww_txt.count(nww_sig_target) == 1, 'nw_wifi next_signal target mismatch'
    nww_txt = nww_txt.replace(
        nww_sig_target,
        '  static u64 next_signal;\n'
        '  if (g_hw && lx_now_ms() >= next_signal) {\n'
        '    next_signal = lx_now_ms() + (__atomic_load_n(&g_wifi_screen_off, __ATOMIC_ACQUIRE) ? 10000u : 1000u);\n'
        '    char link[128]; nw_wifi_link_state(link, sizeof(link));\n'
        '    receive_report();\n'
        '  }',
        1,
    )
    nww_hw_target = 'static struct ieee80211_hw *g_hw;\nvoid nw_wifi_hw_ready(struct ieee80211_hw *hw) { g_hw = hw; }'
    assert nww_txt.count(nww_hw_target) == 1, 'nw_wifi g_hw target mismatch'
    nww_txt = nww_txt.replace(
        nww_hw_target,
        nww_hw_target + '\n'
        'static volatile int g_wifi_screen_off;\n'
        'extern volatile int elden_ath12k_ps_active;\n'
        'void nw_wifi_set_screen_off(int screen_off) { __atomic_store_n(&g_wifi_screen_off, screen_off ? 1 : 0, __ATOMIC_RELEASE); }\n'
        'void nw_wifi_pm_stats(char *text, int size) {\n'
        '  if (!text || size <= 0) return;\n'
        '  text[0] = 0;\n'
        '  if (!g_hw || nw_wifi_stats.stage < 4) return;\n'
        '  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n'
        '  struct ath12k_base *ab = ar ? ar->ab : NULL;\n'
        '  struct mhi_controller *mc = ab ? ath12k_pci_priv(ab)->mhi_ctrl : NULL;\n'
        '  int dyn_to = g_hw->conf.dynamic_ps_timeout;\n'
        '  int ps_on = __atomic_load_n(&elden_ath12k_ps_active, __ATOMIC_ACQUIRE);\n'
        '  if (mc) {\n'
        '    snprintf(text, size, "mhi_st=%d M0=%u M2=%u M3=%u wake=%d ps=%d/%dms",\n'
        '             (int)mc->dev_state, mc->M0, mc->M2, mc->M3, atomic_read(&mc->dev_wake), ps_on, dyn_to);\n'
        '  } else {\n'
        '    snprintf(text, size, "mhi=none ps=%d/%dms", ps_on, dyn_to);\n'
        '  }\n'
        '}',
        1,
    )
    nwwifi_c.write_text(nww_txt)

    mac_c = module / 'out/ath12k-src/mac.c'
    mac_txt = mac_c.read_text()
    # Fix upstream Linux 7.0 ath12k bug: mac80211 delivers BSS_CHANGED_PS via vif_cfg_changed(),
    # NOT link_info_changed(), so ath12k_mac_op_vif_cfg_changed() must invoke ath12k_mac_vif_setup_ps().
    mac_vif_head = 'void ath12k_mac_op_vif_cfg_changed(struct ieee80211_hw *hw,'
    assert mac_txt.count(mac_vif_head) == 1, 'ath12k mac vif_cfg_changed head mismatch'
    mac_txt = mac_txt.replace(
        mac_vif_head,
        'volatile int elden_ath12k_ps_active;\n'
        'static void ath12k_mac_vif_setup_ps(struct ath12k_link_vif *arvif);\n\n' + mac_vif_head,
        1,
    )
    mac_vif_end = (
        '\t\t\t} else {\n'
        '\t\t\t\tath12k_bss_disassoc(ar, arvif);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '}\n'
        'EXPORT_SYMBOL(ath12k_mac_op_vif_cfg_changed);'
    )
    assert mac_txt.count(mac_vif_end) == 1, 'ath12k mac vif_cfg_changed end mismatch'
    mac_txt = mac_txt.replace(
        mac_vif_end,
        '\t\t\t} else {\n'
        '\t\t\t\tath12k_bss_disassoc(ar, arvif);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '\n'
        '\tif (changed & BSS_CHANGED_PS) {\n'
        '\t\tlinks = ahvif->links_map;\n'
        '\t\tfor_each_set_bit(link_id, &links, IEEE80211_MLD_MAX_NUM_LINKS) {\n'
        '\t\t\tarvif = wiphy_dereference(hw->wiphy, ahvif->link[link_id]);\n'
        '\t\t\tif (!arvif || !arvif->ar)\n'
        '\t\t\t\tcontinue;\n'
        '\t\t\tar = arvif->ar;\n'
        '\t\t\tif (ar->ab->hw_params->supports_sta_ps) {\n'
        '\t\t\t\tahvif->ps = vif->cfg.ps;\n'
        '\t\t\t\tath12k_mac_vif_setup_ps(arvif);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '}\n'
        'EXPORT_SYMBOL(ath12k_mac_op_vif_cfg_changed);',
        1,
    )
    mac_ps_target = (
        '\tath12k_dbg(ar->ab, ATH12K_DBG_MAC, "mac vdev %d psmode %s\\n",\n'
        '\t\t   arvif->vdev_id, psmode ? "enable" : "disable");\n'
        '\n'
        '\tret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);\n'
        '\tif (ret)\n'
        '\t\tath12k_warn(ar->ab, "failed to set sta power save mode %d for vdev %d: %d\\n",\n'
        '\t\t\t    psmode, arvif->vdev_id, ret);'
    )
    assert mac_txt.count(mac_ps_target) == 1, 'ath12k mac ps target mismatch'
    mac_txt = mac_txt.replace(
        mac_ps_target,
        '\tret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);\n'
        '\tif (ret)\n'
        '\t\tath12k_warn(ar->ab, "failed to set sta power save mode %d for vdev %d: %d\\n",\n'
        '\t\t\t    psmode, arvif->vdev_id, ret);\n'
        '\telse {\n'
        '\t\t__atomic_store_n(&elden_ath12k_ps_active, enable_ps ? 1 : 0, __ATOMIC_RELEASE);\n'
        '\t\tath12k_info(ar->ab, "mac vdev %d psmode %s timeout %d ok\\n",\n'
        '\t\t\t    arvif->vdev_id, psmode ? "enable" : "disable", enable_ps ? timeout : 0);\n'
        '\t}',
        1,
    )
    mac_c.write_text(mac_txt)

    (module / 'out/elden-24b156-prepared.json').write_text(json.dumps(identity, indent=2) + '\n')
    print('[stage] prepared Peach HW2.0 component tree cleanly')
    return module


def build_kernel_runtime(module: Path, out: Path) -> Path:
    obj_dir = out / 'objects'
    raw_dir = obj_dir / 'raw'
    raw_dir.mkdir(parents=True, exist_ok=True)

    clang = subprocess.check_output(['xcrun', '-f', 'clang'], text=True).strip()
    resource = subprocess.check_output([clang, '-print-resource-dir'], text=True).strip() + '/include'

    flags = [
        '-target', TRIPLE, '-mkernel', '-Oz', '-g0', '-ffreestanding', '-fno-builtin',
        '-fno-common', '-fno-strict-aliasing', '-fwrapv', '-fno-stack-protector',
        '-fno-delete-null-pointer-checks', '-mgeneral-regs-only', '-momit-leaf-frame-pointer',
        '-std=gnu11', '-w', '-Werror=implicit-function-declaration',
        '-DCONFIG_POWER_SEQUENCING_QCOM_WCN=1',
        '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1',
        '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""',
        '-nostdinc', '-isystem', str(module / 'shim/libc'), '-isystem', resource,
        '-include', 'lx_pci.h',
        '-I', str(module / 'shim/include'),
        '-I', str(module / 'include'),
        '-I', str(module / 'out/pinned'),
        '-I', str(module / 'src'),
        '-I', str(module / 'out'),
    ]
    trees = {
        'ath12k': ['-I', str(module / 'out/ath12k-src'), '-I', str(module / 'out/ath12k-src/wifi7')],
        'mhi': ['-I', str(module / 'out/mhi-src')],
        'qmi': ['-I', str(module / 'out/os-src')],
        'mac80211': ['-I', str(module / 'out/mac80211')],
        'cfg80211': ['-I', str(module / 'out/cfg80211')],
        'generated': ['-I', str(module / 'out/cfg80211')],
        'crypto': ['-I', str(module / 'shim/crypto'), '-I', str(module / 'out/crypto')],
    }

    jobs = []
    for line in (module / 'tools/sources.txt').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        tree, _, name = line.partition(':') if ':' in line else ('', '', line)
        if tree == 'ath12k':
            src = module / 'out/ath12k-src' / name
        elif tree == 'mhi':
            src = module / 'out/mhi-src' / name
        elif tree == 'qmi':
            src = module / 'out/os-src' / name
        elif tree in ('mac80211', 'cfg80211', 'crypto'):
            src = module / 'out' / tree / name
        elif tree == 'generated':
            src = module / 'out' / name
        else:
            src = module / name
        obj = obj_dir / (('w7_' if '/wifi7/' in str(src) else (tree + '_' if tree else '')) + src.stem + '.o')
        extra = list(trees.get(tree, trees['ath12k'] if name.startswith('src/') else []))
        if name.startswith('src/nw_cfg80211_'):
            extra = list(trees['cfg80211'])
        if name == 'src/nw_fils.c':
            extra = list(trees['mac80211'])
        if name == 'src/nw_crypto_mac80211.c':
            extra = list(trees['crypto']) + list(trees['mac80211'])
        if tree == 'crypto' and name == 'aes-siv.c':
            extra += ['-Daes_siv_encrypt=nw_aes_siv_encrypt', '-Daes_siv_decrypt=nw_aes_siv_decrypt']
        jobs.append((src, obj, extra))

    print(f'[compile] compiling {len(jobs)} C objects for {TRIPLE} ...')

    def compile_one(job):
        src, obj, extra = job
        raw_obj = raw_dir / obj.name
        cmd = [clang, '-c', *extra, *flags, str(src), '-o', str(raw_obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f'compile failed ({src}):\n{r.stderr[-4000:]}')
        return raw_obj

    with ThreadPoolExecutor(max_workers=8) as pool:
        raw_objects = list(pool.map(compile_one, jobs))

    keep = {
        '_nw_wifi_start', '_nw_wifi_step', '_nw_wifi_stop', '_nw_wifi_stats', '_nw_wifi_set_events',
        '_nw_wifi_scan', '_nw_wifi_scan_frequencies', '_nw_wifi_abort_scan', '_nw_wifi_bss_count', '_nw_wifi_bss_get',
        '_nw_wifi_connect', '_nw_wifi_disconnect', '_nw_wifi_tx', '_nw_wifi_status_get', '_nw_wifi_where',
        '_nw_wifi_power', '_nw_wifi_set_power_save', '_nw_wifi_set_screen_off', '_nw_wifi_pm_stats',
        '_nw_wifi_tx_packet', '_nw_wifi_link_state', '_nw_wifi_tx_reasons',
        '_nw_wifi_buffer_stats_get', '_nw_wifi_buffer_pool_configure', '_nw_wifi_buffer_pool_trim',
        '_nw_wifi_irq_mode', '_nw_wifi_irq_pending', '_nw_wifi_wait_ms', '_nw_wifi_poll',
        '_nw_wifi_control_transport_set', '_nw_wifi_control_attach', '_nw_wifi_control_detach',
        '_nw_wifi_control_receive', '_nw_wifi_control_writable', '_nw_wifi_control_stats_get',
        '_nw_wifi_set_platform',
        '_nw_wifi_platform_shutdown',
        '_elden_wifi_init_trace_read',
    }

    names = set()
    for o in raw_objects:
        r = subprocess.check_output([str(LLVM_BIN / 'llvm-nm'), '-g', '--defined-only', str(o)], text=True)
        for line in r.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] not in keep:
                names.add(parts[2])

    mapping = obj_dir / 'rename.txt'
    mapping.write_text(''.join(f'{n} _nwk{n}\n' for n in sorted(names)))

    objs = [o for _, o, _ in jobs]
    for o in objs:
        shutil.copyfile(raw_dir / o.name, o)
        subprocess.run([str(LLVM_BIN / 'llvm-objcopy'), f'--redefine-syms={mapping}', str(o)], check=True)

    archive = out / 'libEldenAth12kPeach-24b156.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *[str(o) for o in objs]], check=True)

    # Audit external undefined symbols vs defined symbols + kernel.macho
    defined = set()
    undef = set()
    for o in objs:
        r = subprocess.check_output([str(LLVM_BIN / 'llvm-nm'), '-g', str(o)], text=True)
        for line in r.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == 'U':
                undef.add(parts[1])
            elif len(parts) == 3:
                defined.add(parts[2])
    external = sorted(undef - defined)
    kernel_syms = set()
    if KERNEL_REF.is_file():
        kr = subprocess.check_output(['xcrun', 'nm', '-g', '--defined-only', str(KERNEL_REF)], text=True)
        for line in kr.splitlines():
            parts = line.split()
            if len(parts) == 3:
                kernel_syms.add(parts[2])
    missing = [s for s in external if s not in kernel_syms]

    report = {
        'triple': TRIPLE,
        'objects': len(objs),
        'archive': str(archive),
        'archive_bytes': archive.stat().st_size,
        'archive_sha256': sha256_file(archive),
        'external_symbols': external,
        'missing_from_v12_kernel': missing,
    }
    (out / 'runtime-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'[compile] OK: {len(objs)} arm64e objects -> {archive.name} ({archive.stat().st_size} B)')
    print('[audit] external symbols:', external)
    print('[audit] missing from v12 kernel:', missing)
    return archive


def build_supplicant(module: Path, out: Path) -> Path:
    print('[supplicant] building thin arm64e-apple-ios27.0 unixnu-wpa_supplicant 2.12 ...')
    subprocess.run([sys.executable, str(module / 'tools/build-supplicant.py'), '--target', 'ios', '--jobs', '8'], check=True)
    src_bin = module / 'out/wpa-ios/bin/wpa_supplicant'
    dst_bin = out / 'unixnu-wpa_supplicant'
    shutil.copy2(src_bin, dst_bin)
    subprocess.run(['codesign', '-f', '-s', '-', '--identifier', 'org.unixnu.wpa_supplicant', str(dst_bin)], check=True)
    info = subprocess.check_output(['codesign', '-dvv', str(dst_bin)], stderr=subprocess.STDOUT, text=True)
    cdhash = ''
    for line in info.splitlines():
        if line.startswith('CDHash='):
            cdhash = line.split('=', 1)[1].strip()
    lipo = subprocess.check_output(['lipo', '-info', str(dst_bin)], text=True).strip()
    rep = {
        'binary': str(dst_bin),
        'bytes': dst_bin.stat().st_size,
        'sha256': sha256_file(dst_bin),
        'cdhash': cdhash,
        'lipo': lipo,
    }
    (out / 'supplicant-report.json').write_text(json.dumps(rep, indent=2) + '\n')
    print(f'[supplicant] OK: {dst_bin} ({dst_bin.stat().st_size} B) {lipo} CDHash={cdhash}')
    return dst_bin


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--output', type=Path, default=WIFI_ROOT / 'runtime-24b156')
    p.add_argument('--skip-supplicant', action='store_true')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    module = stage_component(a.output)
    build_kernel_runtime(module, a.output)
    if not a.skip_supplicant:
        build_supplicant(module, a.output)


if __name__ == '__main__':
    main()
