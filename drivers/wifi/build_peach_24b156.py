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
KERNEL_REF = Path(os.environ.get('ELDEN_KERNEL_REF', './build/kernel/mach.development.bcm2837.unstripped.noctf'))
TRIPLE = 'arm64e-apple-ios27.0'


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def sha256_file(p: Path) -> str:
    return sha256_bytes(p.read_bytes())


def git_archive(repo: Path, rev: str) -> bytes:
    return subprocess.check_output(['git', '-c', 'core.autocrlf=false', '-c', 'core.eol=lf', '-C', str(repo), 'archive', rev])


def apply_awdl_hooks(module: Path) -> None:
    """Idempotently sync awdl_probe sources and patch WMI roam + REO/WBM-err RX hooks."""
    probe_dir = WIFI_ROOT / 'awdl_probe'
    shutil.copyfile(probe_dir / 'nw_awdl_probe.h', module / 'src/nw_awdl_probe.h')
    shutil.copyfile(probe_dir / 'nw_awdl_probe.h', module / 'include/nw_awdl_probe.h')
    shutil.copyfile(probe_dir / 'nw_awdl_probe.c', module / 'src/nw_awdl_probe.c')

    wmi_c = module / 'out/ath12k-src/wmi.c'
    wmi_txt = wmi_c.read_text()
    wmi_changed = False
    if 'nw_awdl_probe_rx' not in wmi_txt:
        wmi_txt = wmi_txt.replace(
            '\tif (ieee80211_is_beacon(hdr->frame_control))\n\t\tath12k_mac_handle_beacon(ar, skb);',
            '\tif (ieee80211_is_beacon(hdr->frame_control))\n\t\tath12k_mac_handle_beacon(ar, skb);\n'
            '\t{ extern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
            '\t  (void)nw_awdl_probe_rx(0, skb->data, skb->len, status->freq, status->signal); }',
            1,
        )
        wmi_txt = wmi_txt.replace(
            '\tdma_unmap_single(ar->ab->dev, skb_cb->paddr, msdu->len, DMA_TO_DEVICE);\n\n'
            '\tinfo = IEEE80211_SKB_CB(msdu);',
            '\tdma_unmap_single(ar->ab->dev, skb_cb->paddr, msdu->len, DMA_TO_DEVICE);\n'
            '\t{ extern bool nw_awdl_probe_mgmt_compl(u32, u32, u32);\n'
            '\t  if (nw_awdl_probe_mgmt_compl(desc_id, status, ack_rssi)) {\n'
            '\t\tdev_kfree_skb_any(msdu); goto probe_done;\n'
            '\t  } }\n\n'
            '\tinfo = IEEE80211_SKB_CB(msdu);',
            1,
        )
        wmi_txt = wmi_txt.replace(
            '\tieee80211_tx_status_irqsafe(ath12k_ar_to_hw(ar), msdu);\n\n'
            '\tnum_mgmt = atomic_dec_if_positive(&ar->num_pending_mgmt_tx);',
            '\tieee80211_tx_status_irqsafe(ath12k_ar_to_hw(ar), msdu);\n'
            'probe_done:\n'
            '\tnum_mgmt = atomic_dec_if_positive(&ar->num_pending_mgmt_tx);',
            1,
        )
        wmi_changed = True
    if 'nw_awdl_probe_owns_vdev' not in wmi_txt:
        roam_target = (
            '\tvdev_id = le32_to_cpu(roam_ev.vdev_id);\n'
            '\troam_reason = u32_get_bits(le32_to_cpu(roam_ev.reason),\n'
            '\t\t\t\t   WMI_ROAM_REASON_MASK);\n\n'
            '\tath12k_dbg(ab, ATH12K_DBG_WMI,\n'
            '\t\t   "wmi roam event vdev %u reason %d rssi %d\\n",\n'
            '\t\t   vdev_id, roam_reason, roam_ev.rssi);\n\n'
            '\tguard(rcu)();'
        )
        assert wmi_txt.count(roam_target) == 1, 'wmi roam_event target mismatch'
        wmi_txt = wmi_txt.replace(
            roam_target,
            '\tvdev_id = le32_to_cpu(roam_ev.vdev_id);\n'
            '\troam_reason = u32_get_bits(le32_to_cpu(roam_ev.reason),\n'
            '\t\t\t\t   WMI_ROAM_REASON_MASK);\n\n'
            '\t{ extern bool nw_awdl_probe_owns_vdev(u32);\n'
            '\t  if (nw_awdl_probe_owns_vdev(vdev_id))\n'
            '\t\treturn; }\n\n'
            '\tath12k_dbg(ab, ATH12K_DBG_WMI,\n'
            '\t\t   "wmi roam event vdev %u reason %d rssi %d\\n",\n'
            '\t\t   vdev_id, roam_reason, roam_ev.rssi);\n\n'
            '\tguard(rcu)();',
            1,
        )
        wmi_changed = True
    if wmi_changed:
        wmi_c.write_text(wmi_txt)

    dprx_c = module / 'out/ath12k-src/dp_rx.c'
    if dprx_c.is_symlink():
        dprx_data = dprx_c.read_text()
        dprx_c.unlink()
        dprx_c.write_text(dprx_data)
    dprx_txt = dprx_c.read_text()
    new_s2 = (
        '\tif (!(rx_status->flag & RX_FLAG_8023)) {\n'
        '\t\textern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
        '\t\tif (nw_awdl_probe_rx(2, msdu->data, msdu->len, status->freq, status->signal)) {\n'
        '\t\t\tdev_kfree_skb_any(msdu);\n'
        '\t\t\treturn;\n'
        '\t\t}\n'
        '\t}\n'
        '\tieee80211_rx_napi(ath12k_pdev_dp_to_hw(dp_pdev), pubsta, msdu, napi);'
    )
    if new_s2 not in dprx_txt:
        old_s2 = (
            '\t{ extern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
            '\t  (void)nw_awdl_probe_rx(2, msdu->data, msdu->len, status->freq, status->signal); }\n'
            '\tieee80211_rx_napi(ath12k_pdev_dp_to_hw(dp_pdev), pubsta, msdu, napi);'
        )
        base_s2 = '\tieee80211_rx_napi(ath12k_pdev_dp_to_hw(dp_pdev), pubsta, msdu, napi);'
        if old_s2 in dprx_txt:
            assert dprx_txt.count(old_s2) == 1, 'dp_rx old s2 hook count mismatch'
            dprx_txt = dprx_txt.replace(old_s2, new_s2, 1)
        else:
            assert dprx_txt.count(base_s2) == 1, 'dp_rx base s2 hook count mismatch'
            dprx_txt = dprx_txt.replace(base_s2, new_s2, 1)
        dprx_c.write_text(dprx_txt)

    w7rx_c = module / 'out/ath12k-src/wifi7/dp_rx.c'
    if w7rx_c.is_symlink():
        w7rx_data = w7rx_c.read_text()
        w7rx_c.unlink()
        w7rx_c.write_text(w7rx_data)
    w7rx_txt = w7rx_c.read_text()
    new_wbm = (
        '\tif (drop) {\n'
        '\t\tu32 off = dp->ab->hal.hal_desc_sz + rx_info.l3_pad_bytes;\n'
        '\t\tconst u8 *awdl_d = NULL;\n'
        '\t\tu32 awdl_l = 0;\n'
        '\t\tif (msdu->data == (u8 *)rx_desc && rx_info.msdu_len >= 24 &&\n'
        '\t\t    off + rx_info.msdu_len <= DP_RX_BUFFER_SIZE) {\n'
        '\t\t\tawdl_d = msdu->data + off;\n'
        '\t\t\tawdl_l = rx_info.msdu_len;\n'
        '\t\t} else if (msdu->data != (u8 *)rx_desc && msdu->len >= 24) {\n'
        '\t\t\tawdl_d = msdu->data;\n'
        '\t\t\tawdl_l = msdu->len;\n'
        '\t\t}\n'
        '\t\tif (awdl_d) {\n'
        '\t\t\textern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
        '\t\t\t(void)nw_awdl_probe_rx(3, awdl_d, awdl_l,\n'
        '\t\t\t\t\t       rx_info.rx_status ? rx_info.rx_status->freq : 0, 0);\n'
        '\t\t}\n'
        '\t\tdev_kfree_skb_any(msdu);\n'
        '\t\treturn;\n'
        '\t}\n\n'
        '\trx_info.rx_status->flag |= RX_FLAG_SKIP_MONITOR;'
    )
    if new_wbm not in w7rx_txt:
        old_wbm = (
            '\tif (drop) {\n'
            '\t\tu32 off = dp->ab->hal.hal_desc_sz + rx_info.l3_pad_bytes;\n'
            '\t\tif (msdu->data == (u8 *)rx_desc && rx_info.msdu_len >= 24 &&\n'
            '\t\t    off + rx_info.msdu_len <= DP_RX_BUFFER_SIZE) {\n'
            '\t\t\textern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
            '\t\t\t(void)nw_awdl_probe_rx(3, msdu->data + off, rx_info.msdu_len,\n'
            '\t\t\t\t\t       rx_info.rx_status ? rx_info.rx_status->freq : 0, 0);\n'
            '\t\t}\n'
            '\t\tdev_kfree_skb_any(msdu);\n'
            '\t\treturn;\n'
            '\t}\n\n'
            '\trx_info.rx_status->flag |= RX_FLAG_SKIP_MONITOR;'
        )
        wbm_target = (
            '\tif (drop) {\n'
            '\t\tdev_kfree_skb_any(msdu);\n'
            '\t\treturn;\n'
            '\t}\n\n'
            '\trx_info.rx_status->flag |= RX_FLAG_SKIP_MONITOR;'
        )
        if old_wbm in w7rx_txt:
            assert w7rx_txt.count(old_wbm) == 1, 'wifi7/dp_rx old wbm_err target mismatch'
            w7rx_txt = w7rx_txt.replace(old_wbm, new_wbm, 1)
        else:
            assert w7rx_txt.count(wbm_target) == 1, 'wifi7/dp_rx wbm_err target mismatch'
            w7rx_txt = w7rx_txt.replace(wbm_target, new_wbm, 1)
        w7rx_c.write_text(w7rx_txt)

    # Keep WCN7850/WCN7861 RXDMA filter clean (revert MD/MO if present in existing prepared tree).
    mcast_old = (
        '\ttlv_filter.pkt_filter_flags3 = HTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_MCAST |\n'
        '\t\t\t\t\tHTT_RX_MD_DATA_PKT_FILTER_TLV_FLASG3_MCAST |\n'
        '\t\t\t\t\tHTT_RX_MO_DATA_PKT_FILTER_TLV_FLASG3_MCAST |\n'
        '\t\t\t\t\tHTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_UCAST |\n'
        '\t\t\t\t\tHTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_NULL_DATA;'
    )
    mcast_clean = (
        '\ttlv_filter.pkt_filter_flags3 = HTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_MCAST |\n'
        '\t\t\t\t\tHTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_UCAST |\n'
        '\t\t\t\t\tHTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_NULL_DATA;'
    )
    if mcast_old in w7rx_txt:
        w7rx_txt = w7rx_txt.replace(mcast_old, mcast_clean, 1)
        w7rx_c.write_text(w7rx_txt)


def apply_gtk_rekey_fix(module: Path) -> None:
    """Idempotently fix WPA2/WPA3 GTK rekey (encrypt PAE after PTK) and add low-volume EAPOL/set_key logs."""
    ctl_c = module / 'src/nw_cfg80211_control.c'
    txt = ctl_c.read_text()
    changed = False

    old_cp = '  assoc_request.crypto.control_port_no_encrypt = true;'
    new_cp = '  assoc_request.crypto.control_port_no_encrypt = !wpa_versions;'
    if new_cp not in txt:
        assert txt.count(old_cp) == 1, 'nw_cfg80211_control.c control_port_no_encrypt target mismatch'
        txt = txt.replace(old_cp, new_cp, 1)
        changed = True

    set_key_log = '  lx_log(5, "wifi: set_key idx=%u pw=%d cipher=0x%08x seq=%u rc=%d", index, pairwise ? 1 : 0, cipher, (unsigned)sequence_length, result);'
    if set_key_log not in txt:
        old_sk = (
            '  if (!result && (flags & NW_CONTROL_KEY_DEFAULT_MGMT))\n'
            '    result = rdev->ops->set_default_mgmt_key ? rdev_set_default_mgmt_key(rdev, primary, -1, index) : -EOPNOTSUPP;\n'
            '  return result;\n'
            '}'
        )
        new_sk = (
            '  if (!result && (flags & NW_CONTROL_KEY_DEFAULT_MGMT))\n'
            '    result = rdev->ops->set_default_mgmt_key ? rdev_set_default_mgmt_key(rdev, primary, -1, index) : -EOPNOTSUPP;\n'
            + set_key_log + '\n'
            '  return result;\n'
            '}'
        )
        assert txt.count(old_sk) == 1, 'nw_cfg80211_control.c set_key log target mismatch'
        txt = txt.replace(old_sk, new_sk, 1)
        changed = True

    tx_eapol_log = '    lx_log(5, "wifi: TX_EAPOL no_encrypt=%u len=%u rc=%d", no_encrypt, (unsigned)length, result);'
    if tx_eapol_log not in txt:
        old_tx = (
            '    int result = rdev_tx_control_port(rdev, primary, payload, length, destination, cpu_to_be16(protocol), no_encrypt, -1, &cookie);\n'
            '    if (!result && nw_control_put_u64(reply, NW_CONTROL_ATTR_COOKIE, cookie)) return NW_CONTROL_NO_MEMORY;'
        )
        new_tx = (
            '    int result = rdev_tx_control_port(rdev, primary, payload, length, destination, cpu_to_be16(protocol), no_encrypt, -1, &cookie);\n'
            + tx_eapol_log + '\n'
            '    if (!result && nw_control_put_u64(reply, NW_CONTROL_ATTR_COOKIE, cookie)) return NW_CONTROL_NO_MEMORY;'
        )
        assert txt.count(old_tx) == 1, 'nw_cfg80211_control.c TX_EAPOL log target mismatch'
        txt = txt.replace(old_tx, new_tx, 1)
        changed = True

    rx_eapol_log = '  lx_log(5, "wifi: RX_EAPOL no_encrypt=%d len=%u rc=%d", unencrypted ? 1 : 0, skb->len, result);'
    if rx_eapol_log not in txt:
        old_rx = (
            '  if (!result) result = nw_cfg80211_event_send(&b);\n'
            '  memzero_explicit(bytes, allocation); kfree(bytes);\n'
            '  return result == 0;'
        )
        new_rx = (
            '  if (!result) result = nw_cfg80211_event_send(&b);\n'
            + rx_eapol_log + '\n'
            '  memzero_explicit(bytes, allocation); kfree(bytes);\n'
            '  return result == 0;'
        )
        assert txt.count(old_rx) == 1, 'nw_cfg80211_control.c RX_EAPOL log target mismatch'
        txt = txt.replace(old_rx, new_rx, 1)
        changed = True

    if changed:
        ctl_c.write_text(txt)


def stage_component(out: Path) -> Path:
    module = out / 'component'
    if (module / 'out/elden-24b156-prepared.json').is_file():
        print('[stage] reusing already-prepared component tree:', module)
        apply_awdl_hooks(module)
        apply_gtk_rekey_fix(module)
        ctl_h = (module / 'include/nw_control.h').read_text()
        assert 'NW_CONTROL_ATTR_WPA_VERSIONS' in ctl_h, (
            'Stale pre-PR#14 nw_control.h detected (missing NW_CONTROL_ATTR_WPA_VERSIONS)!'
        )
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

    # 11) Round 24C3: Mainline ath12k WoWLAN + MHI M3 suspend/resume (WMI_WOW_ENABLE + ARP offload + HW BC/MC filter + keepalive)
    sources_txt = module / 'tools/sources.txt'
    src_txt = sources_txt.read_text()
    if 'mac80211:pm.c' not in src_txt:
        m_target = 'mac80211:main.c\n'
        assert src_txt.count(m_target) == 1, 'sources.txt mac80211:main.c target mismatch'
        src_txt = src_txt.replace(m_target, m_target + 'mac80211:pm.c\n', 1)
    if 'ath12k:wow.c' not in src_txt:
        src_target = 'ath12k:wmi.c\n'
        assert src_txt.count(src_target) == 1, 'sources.txt wmi.c target mismatch'
        src_txt = src_txt.replace(src_target, src_target + 'ath12k:wow.c\n', 1)
    sources_txt.write_text(src_txt)

    lxos_txt = lxos_h.read_text()
    wake_target = 'static inline void device_init_wakeup(struct device *d, int e) { (void)d; (void)e; }'
    assert lxos_txt.count(wake_target) == 1, 'lx_os device_init_wakeup target mismatch'
    lxos_txt = lxos_txt.replace(
        wake_target,
        wake_target + '\n'
        'static inline void device_set_wakeup_capable(struct device *d, bool c) { (void)d; (void)c; }\n'
        'static inline int device_set_wakeup_enable(struct device *d, bool e) { (void)d; (void)e; return 0; }',
        1,
    )
    lxos_h.write_text(lxos_txt)

    wow_c = module / 'out/ath12k-src/wow.c'
    wow_txt = wow_c.read_text()
    ns_start = 'static void ath12k_wow_prepare_ns_offload(struct ath12k_link_vif *arvif,'
    ns_end = 'static void ath12k_wow_prepare_arp_offload(struct ath12k_link_vif *arvif,'
    i0 = wow_txt.index(ns_start)
    i1 = wow_txt.index(ns_end)
    wow_txt = (
        wow_txt[:i0]
        + 'static void ath12k_wow_prepare_ns_offload(struct ath12k_link_vif *arvif,\n'
        + '\t\t\t\t\t  struct wmi_arp_ns_offload_arg *offload)\n'
        + '{\n'
        + '\t(void)arvif;\n'
        + '\toffload->ipv6_count = 0;\n'
        + '}\n\n'
        + wow_txt[i1:]
    )
    # Round 24C4: Fix upstream ath12k off-by-one (< ETH_ALEN -> <= ETH_ALEN) so a 6-byte dst_mac
    # pattern at eth_pkt_ofs=0 stays a clean 6-byte addr1 pattern at 802.11 pkt_ofs=4 (not 12B!).
    eth_len_target = '\t\tif (size_add(eth_pkt_ofs, eth_pat_len) < ETH_ALEN) {'
    assert wow_txt.count(eth_len_target) == 1, 'wow eth_pat_len target mismatch'
    wow_txt = wow_txt.replace(eth_len_target, '\t\tif (size_add(eth_pkt_ofs, eth_pat_len) <= ETH_ALEN) {', 1)
    # Allow runtime extra WoW wakeup events (e.g. WOW_HTT_EVENT) on STA vdev via elden_wow_extra_events.
    sta_wk_target = '\tcase WMI_VDEV_TYPE_STA:\n\t\tif (wowlan->disconnect) {\n'
    assert wow_txt.count(sta_wk_target) == 1, 'wow sta_wk target mismatch'
    wow_txt = wow_txt.replace(
        sta_wk_target,
        '\tcase WMI_VDEV_TYPE_STA:\n'
        '\t{\n'
        '\t\textern volatile uint32_t elden_wow_extra_events;\n'
        '\t\twow_mask |= (unsigned long)__atomic_load_n(&elden_wow_extra_events, __ATOMIC_ACQUIRE);\n'
        '\t}\n'
        '\t\tif (wowlan->disconnect) {\n',
        1,
    )
    flt_target = '\t\targ.hw_filter_bitmap = WMI_HW_DATA_FILTER_DROP_NON_ICMPV6_MC;'
    assert wow_txt.count(flt_target) == 1, 'wow hw_filter target mismatch'
    wow_txt = wow_txt.replace(
        flt_target,
        '\t\targ.hw_filter_bitmap = WMI_HW_DATA_FILTER_DROP_NON_ARP_BC |\n'
        '\t\t\t\t       WMI_HW_DATA_FILTER_DROP_NON_ICMPV6_MC;',
        1,
    )
    wow_init_target = '\tif (!test_bit(WMI_TLV_SERVICE_WOW, ar->wmi->wmi_ab->svc_map))\n\t\treturn 0;'
    assert wow_txt.count(wow_init_target) == 1, 'wow_init target mismatch'
    wow_txt = wow_txt.replace(
        wow_init_target,
        '\tath12k_info(ar->ab, "wow init: svc_wow=%d svc_ka=%d svc_nlo=%d decap=%d\\n",\n'
        '\t\t    !!test_bit(WMI_TLV_SERVICE_WOW, ar->wmi->wmi_ab->svc_map),\n'
        '\t\t    !!test_bit(WMI_TLV_SERVICE_STA_KEEP_ALIVE, ar->wmi->wmi_ab->svc_map),\n'
        '\t\t    !!test_bit(WMI_TLV_SERVICE_NLO, ar->wmi->wmi_ab->svc_map),\n'
        '\t\t    ar->ab->wow.wmi_conf_rx_decap_mode);\n'
        + wow_init_target,
        1,
    )
    wow_c.write_text(wow_txt)

    wmi_txt = wmi_c.read_text()
    wmi_wake_target = (
        '\t\tath12k_dbg(ab, ATH12K_DBG_WMI, "wow wakeup host reason %d %s\\n",\n'
        '\t\t\t   arg->wake_reason, wow_reason(arg->wake_reason));'
    )
    assert wmi_txt.count(wmi_wake_target) == 1, 'wmi wow wakeup log target mismatch'
    wmi_txt = wmi_txt.replace(
        wmi_wake_target,
        '\t\tath12k_info(ab, "wow wakeup host reason %d %s vdev=%u flag=0x%x dlen=%u\\n",\n'
        '\t\t\t    arg->wake_reason, wow_reason(arg->wake_reason),\n'
        '\t\t\t    le32_to_cpu(param->vdev_id), le32_to_cpu(param->flag),\n'
        '\t\t\t    le32_to_cpu(param->data_len));',
        1,
    )
    wmi_pf_target = (
        '\t\t\tath12k_dbg(ab, ATH12K_DBG_WMI, "wow_reason_page_fault len %d\\n",\n'
        '\t\t\t\t   pf_len);'
    )
    assert wmi_txt.count(wmi_pf_target) == 1, 'wmi wow page fault log target mismatch'
    wmi_txt = wmi_txt.replace(
        wmi_pf_target,
        '\t\t\t{\n'
        '\t\t\t\tchar hx[97];\n'
        '\t\t\t\tint n = pf_len > 32 ? 32 : pf_len;\n'
        '\t\t\t\tint pos = 0;\n'
        '\t\t\t\tfor (int k = 0; k < n && pos + 3 < (int)sizeof(hx); ++k)\n'
        '\t\t\t\t\tpos += snprintf(hx + pos, sizeof(hx) - pos, "%02x%s", pf_param->data[k], ((k & 3) == 3 && k + 1 < n) ? " " : "");\n'
        '\t\t\t\thx[pos] = 0;\n'
        '\t\t\t\tath12k_info(ab, "wow_pg_fault len=%d hex=[%s]\\n", pf_len, hx);\n'
        '\t\t\t}',
        1,
    )
    # Round 24C4: Pass WMI_WOW_FLAG_SEND_PM_PME (0x2 by default, tunable via elden_wow_enable_flags)
    # so Peach WCN7861 asserts PCIe PM_PME / WAKE# when a WoW match fires during MHI M3.
    wmi_wow_en_target = (
        '\tcmd->enable = cpu_to_le32(1);\n'
        '\tcmd->pause_iface_config = cpu_to_le32(WOW_IFACE_PAUSE_ENABLED);\n'
        '\tath12k_dbg(ar->ab, ATH12K_DBG_WMI, "wmi tlv wow enable\\n");'
    )
    assert wmi_txt.count(wmi_wow_en_target) == 1, 'wmi wow_enable target mismatch'
    wmi_txt = wmi_txt.replace(
        wmi_wow_en_target,
        '\textern volatile uint32_t elden_wow_enable_flags;\n'
        '\tu32 wow_flags = __atomic_load_n(&elden_wow_enable_flags, __ATOMIC_ACQUIRE);\n'
        '\tcmd->enable = cpu_to_le32(1);\n'
        '\tcmd->pause_iface_config = cpu_to_le32(WOW_IFACE_PAUSE_ENABLED);\n'
        '\tcmd->flags = cpu_to_le32(wow_flags);\n'
        '\tath12k_info(ar->ab, "wow enable: pause=%u flags=0x%x\\n",\n'
        '\t\t    WOW_IFACE_PAUSE_ENABLED, wow_flags);',
        1,
    )
    wmi_pat_log_target = (
        '\tath12k_dbg(ar->ab, ATH12K_DBG_WMI, "wmi tlv wow add pattern vdev_id %d pattern_id %d pattern_offset %d pattern_len %d\\n",\n'
        '\t\t   vdev_id, pattern_id, pattern_offset, pattern_len);'
    )
    assert wmi_txt.count(wmi_pat_log_target) == 1, 'wmi wow_add_pattern log target mismatch'
    wmi_txt = wmi_txt.replace(
        wmi_pat_log_target,
        '\tath12k_info(ar->ab, "wow pat[%u]: ofs=%d len=%d p=%02x%02x%02x%02x%02x%02x m=%02x%02x%02x%02x%02x%02x\\n",\n'
        '\t\t    pattern_id, pattern_offset, pattern_len,\n'
        '\t\t    bitmap->patternbuf[0], bitmap->patternbuf[1], bitmap->patternbuf[2],\n'
        '\t\t    bitmap->patternbuf[3], bitmap->patternbuf[4], bitmap->patternbuf[5],\n'
        '\t\t    bitmap->bitmaskbuf[0], bitmap->bitmaskbuf[1], bitmap->bitmaskbuf[2],\n'
        '\t\t    bitmap->bitmaskbuf[3], bitmap->bitmaskbuf[4], bitmap->bitmaskbuf[5]);',
        1,
    )
    wmi_c.write_text(wmi_txt)

    mhi_h = module / 'out/ath12k-src/mhi.h'
    mhih_txt = mhi_h.read_text()
    mhih_target = 'void ath12k_mhi_suspend(struct ath12k_pci *ar_pci);\nvoid ath12k_mhi_resume(struct ath12k_pci *ar_pci);'
    assert mhih_txt.count(mhih_target) == 1, 'mhi.h suspend/resume target mismatch'
    mhih_txt = mhih_txt.replace(
        mhih_target,
        'int ath12k_mhi_suspend(struct ath12k_pci *ar_pci);\nint ath12k_mhi_resume(struct ath12k_pci *ar_pci);',
        1,
    )
    mhi_h.write_text(mhih_txt)

    mhi_c = module / 'out/ath12k-src/mhi.c'
    mhic_txt = mhi_c.read_text()
    mhic_res_target = '\tcase ATH12K_MHI_RESUME:\n\t\tret = mhi_pm_resume(ab_pci->mhi_ctrl);\n\t\tbreak;'
    assert mhic_txt.count(mhic_res_target) == 1, 'mhi.c resume case mismatch'
    mhic_txt = mhic_txt.replace(
        mhic_res_target,
        '\tcase ATH12K_MHI_RESUME:\n'
        '\t\tret = mhi_pm_resume(ab_pci->mhi_ctrl);\n'
        '\t\tif (ret == -EINVAL) {\n'
        '\t\t\tath12k_warn(ab, "mhi_pm_resume returned -EINVAL (st=%d), trying force\\n",\n'
        '\t\t\t\t    (int)ab_pci->mhi_ctrl->dev_state);\n'
        '\t\t\tret = mhi_pm_resume_force(ab_pci->mhi_ctrl);\n'
        '\t\t}\n'
        '\t\tbreak;',
        1,
    )
    mhic_fn_target = (
        'void ath12k_mhi_suspend(struct ath12k_pci *ab_pci)\n'
        '{\n'
        '\tath12k_mhi_set_state(ab_pci, ATH12K_MHI_SUSPEND);\n'
        '}\n'
        '\n'
        'void ath12k_mhi_resume(struct ath12k_pci *ab_pci)\n'
        '{\n'
        '\tath12k_mhi_set_state(ab_pci, ATH12K_MHI_RESUME);\n'
        '}'
    )
    assert mhic_txt.count(mhic_fn_target) == 1, 'mhi.c suspend/resume fn mismatch'
    mhic_txt = mhic_txt.replace(
        mhic_fn_target,
        'int ath12k_mhi_suspend(struct ath12k_pci *ab_pci)\n'
        '{\n'
        '\treturn ath12k_mhi_set_state(ab_pci, ATH12K_MHI_SUSPEND);\n'
        '}\n'
        '\n'
        'int ath12k_mhi_resume(struct ath12k_pci *ab_pci)\n'
        '{\n'
        '\treturn ath12k_mhi_set_state(ab_pci, ATH12K_MHI_RESUME);\n'
        '}',
        1,
    )
    mhi_c.write_text(mhic_txt)

    pcic_txt = pcic.read_text()
    hif_sr_target = (
        'int ath12k_pci_hif_suspend(struct ath12k_base *ab)\n'
        '{\n'
        '\tstruct ath12k_pci *ar_pci = ath12k_pci_priv(ab);\n'
        '\n'
        '\tath12k_mhi_suspend(ar_pci);\n'
        '\n'
        '\treturn 0;\n'
        '}\n'
        '\n'
        'int ath12k_pci_hif_resume(struct ath12k_base *ab)\n'
        '{\n'
        '\tstruct ath12k_pci *ar_pci = ath12k_pci_priv(ab);\n'
        '\n'
        '\tath12k_mhi_resume(ar_pci);\n'
        '\n'
        '\treturn 0;\n'
        '}'
    )
    assert pcic_txt.count(hif_sr_target) == 1, 'pci.c hif_suspend/resume target mismatch'
    pcic_txt = pcic_txt.replace(
        hif_sr_target,
        'int ath12k_pci_hif_suspend(struct ath12k_base *ab)\n'
        '{\n'
        '\tstruct ath12k_pci *ar_pci = ath12k_pci_priv(ab);\n'
        '\tstruct mhi_controller *mc = ar_pci->mhi_ctrl;\n'
        '\tu32 saved_tmo = mc ? mc->timeout_ms : 0;\n'
        '\tif (mc) {\n'
        '\t\tu64 deadline = lx_now_ms() + 150;\n'
        '\t\twhile ((atomic_read(&mc->dev_wake) || atomic_read(&mc->pending_pkts)) && lx_now_ms() < deadline) {\n'
        '\t\t\tif (!lx_pump()) lx_idle(1);\n'
        '\t\t}\n'
        '\t\tmc->timeout_ms = 3000;\n'
        '\t}\n'
        '\tint ret = ath12k_mhi_suspend(ar_pci);\n'
        '\tif (mc && saved_tmo) mc->timeout_ms = saved_tmo;\n'
        '\treturn ret;\n'
        '}\n'
        '\n'
        'int ath12k_pci_hif_resume(struct ath12k_base *ab)\n'
        '{\n'
        '\tstruct ath12k_pci *ar_pci = ath12k_pci_priv(ab);\n'
        '\tstruct mhi_controller *mc = ar_pci->mhi_ctrl;\n'
        '\tu32 saved_tmo = mc ? mc->timeout_ms : 0;\n'
        '\tif (mc) mc->timeout_ms = 3000;\n'
        '\tint ret = ath12k_mhi_resume(ar_pci);\n'
        '\tif (mc && saved_tmo) mc->timeout_ms = saved_tmo;\n'
        '\treturn ret;\n'
        '}',
        1,
    )
    pcic.write_text(pcic_txt)

    abi_txt = abi_h.read_text()
    abi_pm_target = 'void nw_wifi_pm_stats(char *text, int size);              /* MHI M0/M2/M3 and STA PS snapshot */'
    assert abi_txt.count(abi_pm_target) == 1, 'nw_abi pm_stats target mismatch'
    abi_txt = abi_txt.replace(
        abi_pm_target,
        abi_pm_target + '\n'
        'void nw_wifi_set_ipv4(uint32_t ipv4_be);                  /* supply en0 IPv4 addr (network order) for WoW ARP offload */\n'
        'void nw_wifi_pm_config(uint32_t wow_flags, uint32_t extra_events, uint32_t pat_mask);\n'
        'int nw_wifi_pm_suspend(int enable_wow_wake);              /* worker-only: enter WoWLAN + MHI M3 (0 on success) */\n'
        'int nw_wifi_pm_resume(void);                              /* worker-only: exit MHI M3 + WoWLAN (0 on success) */',
        1,
    )
    abi_h.write_text(abi_txt)

    nww_txt = nwwifi_c.read_text()
    nww_inc_target = '#include "pci.h"\n'
    assert nww_txt.count(nww_inc_target) == 1, 'nw_wifi pci.h include mismatch'
    nww_txt = nww_txt.replace(nww_inc_target, nww_inc_target + '#include "wow.h"\n', 1)
    nww_pm_end = (
        '  } else {\n'
        '    snprintf(text, size, "mhi=none ps=%d/%dms", ps_on, dyn_to);\n'
        '  }\n'
        '}'
    )
    assert nww_txt.count(nww_pm_end) == 1, 'nw_wifi pm_stats end mismatch'
    nww_txt = nww_txt.replace(
        nww_pm_end,
        nww_pm_end + '\n'
        'static volatile uint32_t g_wifi_ipv4_be;\n'
        'static volatile int g_wifi_pm_suspended;\n'
        'volatile uint32_t elden_wow_enable_flags = 0x2u; /* WMI_WOW_FLAG_SEND_PM_PME */\n'
        'volatile uint32_t elden_wow_extra_events = 0u;\n'
        'static volatile uint32_t g_wifi_wow_pat_mask = 0x7u; /* bit0=dst_mac(6B), bit1=ipv4_dst(nonQoS+QoS), bit2=magic_pkt */\n'
        'void cfg80211_report_wowlan_wakeup(struct wireless_dev *wdev, struct cfg80211_wowlan_wakeup *wakeup, gfp_t gfp) {\n'
        '  (void)wdev; (void)wakeup; (void)gfp;\n'
        '}\n'
        'void nw_wifi_set_ipv4(uint32_t ipv4_be) { __atomic_store_n(&g_wifi_ipv4_be, ipv4_be, __ATOMIC_RELEASE); }\n'
        'void nw_wifi_pm_config(uint32_t wow_flags, uint32_t extra_events, uint32_t pat_mask) {\n'
        '  __atomic_store_n(&elden_wow_enable_flags, wow_flags, __ATOMIC_RELEASE);\n'
        '  __atomic_store_n(&elden_wow_extra_events, extra_events, __ATOMIC_RELEASE);\n'
        '  __atomic_store_n(&g_wifi_wow_pat_mask, pat_mask, __ATOMIC_RELEASE);\n'
        '  lx_log(6, "wifi: pm config flags=0x%x ev=0x%x pat=0x%x", wow_flags, extra_events, pat_mask);\n'
        '}\n'
        'int nw_wifi_pm_suspend(int enable_wow_wake) {\n'
        '  if (__atomic_load_n(&g_wifi_pm_suspended, __ATOMIC_ACQUIRE)) return 0;\n'
        '  if (!g_hw || nw_wifi_stats.stage < 4) return -ENODEV;\n'
        '  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n'
        '  if (!ar || !ar->ab || !ar->wmi || !ar->wmi->wmi_ab) return -ENODEV;\n'
        '  if (!test_bit(WMI_TLV_SERVICE_WOW, ar->wmi->wmi_ab->svc_map)) {\n'
        '    lx_log(4, "wifi: pm suspend skipped (WMI_TLV_SERVICE_WOW not set)");\n'
        '    return -EOPNOTSUPP;\n'
        '  }\n'
        '  struct cfg80211_wowlan wowlan;\n'
        '  memset(&wowlan, 0, sizeof(wowlan));\n'
        '  wowlan.disconnect = true;\n'
        '  uint8_t pat_mac[6] = {};\n'
        '  uint8_t pat_mac_mask[1] = { 0x3fu };\n'
        '  uint8_t pat_ip4[4] = {};\n'
        '  uint8_t pat_ip4_mask[1] = { 0x0fu };\n'
        '  struct cfg80211_pkt_pattern pats[3];\n'
        '  memset(pats, 0, sizeof(pats));\n'
        '  uint32_t ip4 = __atomic_load_n(&g_wifi_ipv4_be, __ATOMIC_ACQUIRE);\n'
        '  uint32_t pmask = __atomic_load_n(&g_wifi_wow_pat_mask, __ATOMIC_ACQUIRE);\n'
        '  bool have_sta = false;\n'
        '  wiphy_lock(g_hw->wiphy);\n'
        '  struct ath12k_link_vif *arvif;\n'
        '  list_for_each_entry(arvif, &ar->arvifs, list) {\n'
        '    if (arvif != &arvif->ahvif->deflink) continue;\n'
        '    if (arvif->ahvif->vdev_type != WMI_VDEV_TYPE_STA || !arvif->is_up) continue;\n'
        '    struct ieee80211_vif *vif = arvif->ahvif->vif;\n'
        '    if (vif) {\n'
        '      if (ip4) {\n'
        '        vif->cfg.arp_addr_list[0] = ip4;\n'
        '        vif->cfg.arp_addr_cnt = 1;\n'
        '      } else {\n'
        '        vif->cfg.arp_addr_cnt = 0;\n'
        '      }\n'
        '      memcpy(pat_mac, vif->addr, 6);\n'
        '      have_sta = true;\n'
        '    }\n'
        '  }\n'
        '  int npat = 0;\n'
        '  if (enable_wow_wake && have_sta) {\n'
        '    if (pmask & 1u) {\n'
        '      pats[npat].pattern = pat_mac;\n'
        '      pats[npat].mask = pat_mac_mask;\n'
        '      pats[npat].pattern_len = 6;\n'
        '      pats[npat].pkt_offset = 0;\n'
        '      npat++;\n'
        '    }\n'
        '    if ((pmask & 2u) && ip4) {\n'
        '      memcpy(pat_ip4, &ip4, 4);\n'
        '      /* IPv4 dst IP in 802.3 = offset 30 -> non-QoS 802.11 offset 48, QoS 802.11 offset 50 */\n'
        '      pats[npat].pattern = pat_ip4;\n'
        '      pats[npat].mask = pat_ip4_mask;\n'
        '      pats[npat].pattern_len = 4;\n'
        '      pats[npat].pkt_offset = 30;\n'
        '      npat++;\n'
        '      pats[npat].pattern = pat_ip4;\n'
        '      pats[npat].mask = pat_ip4_mask;\n'
        '      pats[npat].pattern_len = 4;\n'
        '      pats[npat].pkt_offset = 32;\n'
        '      npat++;\n'
        '    }\n'
        '    if (pmask & 4u) {\n'
        '      wowlan.magic_pkt = true;\n'
        '    }\n'
        '    if (npat > 0) {\n'
        '      wowlan.patterns = pats;\n'
        '      wowlan.n_patterns = npat;\n'
        '    }\n'
        '  }\n'
        '  nw_awdl_probe_suspend(g_hw);\n'
        '  int rc = ath12k_wow_op_suspend(g_hw, &wowlan);\n'
        '  wiphy_unlock(g_hw->wiphy);\n'
        '  if (rc == 0) __atomic_store_n(&g_wifi_pm_suspended, 1, __ATOMIC_RELEASE);\n'
        '  struct mhi_controller *mc = ath12k_pci_priv(ar->ab)->mhi_ctrl;\n'
        '  lx_log(6, "wifi: pm suspend rc=%d sta=%d wow_pat=%d magic=%d ip4=%08x flg=0x%x ev=0x%x mhi_st=%d M0=%u M2=%u M3=%u wake=%d",\n'
        '         rc, have_sta ? 1 : 0, wowlan.n_patterns, wowlan.magic_pkt ? 1 : 0, ip4,\n'
        '         __atomic_load_n(&elden_wow_enable_flags, __ATOMIC_ACQUIRE),\n'
        '         __atomic_load_n(&elden_wow_extra_events, __ATOMIC_ACQUIRE),\n'
        '         mc ? (int)mc->dev_state : -1, mc ? mc->M0 : 0u, mc ? mc->M2 : 0u, mc ? mc->M3 : 0u,\n'
        '         mc ? atomic_read(&mc->dev_wake) : -1);\n'
        '  return rc;\n'
        '}\n'
        'int nw_wifi_pm_resume(void) {\n'
        '  if (!__atomic_load_n(&g_wifi_pm_suspended, __ATOMIC_ACQUIRE)) return 0;\n'
        '  if (!g_hw || nw_wifi_stats.stage < 4) return -ENODEV;\n'
        '  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n'
        '  int ps_resync = 0;\n'
        '  wiphy_lock(g_hw->wiphy);\n'
        '  int rc = ath12k_wow_op_resume(g_hw);\n'
        '  if (rc == 0 && ar && __atomic_load_n(&elden_ath12k_ps_active, __ATOMIC_ACQUIRE)) {\n'
        '    /* Round 24C4: Bounce STA PS (DISABLED -> ENABLED) right after WoW resume so Peach sends\n'
        '     * a fresh PM=0/PM=1 NULL sync to the AP and never stalls broadcast ARP after long sleep. */\n'
        '    struct ath12k_link_vif *arvif;\n'
        '    list_for_each_entry(arvif, &ar->arvifs, list) {\n'
        '      if (arvif != &arvif->ahvif->deflink) continue;\n'
        '      if (arvif->ahvif->vdev_type != WMI_VDEV_TYPE_STA || !arvif->is_up) continue;\n'
        '      if (ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, WMI_STA_PS_MODE_DISABLED) == 0) {\n'
        '        lx_pump();\n'
        '        (void)ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, WMI_STA_PS_MODE_ENABLED);\n'
        '        ps_resync++;\n'
        '      }\n'
        '    }\n'
        '  }\n'
        '  wiphy_unlock(g_hw->wiphy);\n'
        '  __atomic_store_n(&g_wifi_pm_suspended, 0, __ATOMIC_RELEASE);\n'
        '  nw_awdl_probe_resume();\n'
        '  struct mhi_controller *mc = (ar && ar->ab) ? ath12k_pci_priv(ar->ab)->mhi_ctrl : NULL;\n'
        '  lx_log(6, "wifi: pm resume rc=%d ps_sync=%d mhi_st=%d M0=%u M2=%u M3=%u wake=%d",\n'
        '         rc, ps_resync, mc ? (int)mc->dev_state : -1, mc ? mc->M0 : 0u, mc ? mc->M2 : 0u, mc ? mc->M3 : 0u,\n'
        '         mc ? atomic_read(&mc->dev_wake) : -1);\n'
        '  lx_pump();\n'
        '  return rc;\n'
        '}',
        1,
    )
    nwwifi_c.write_text(nww_txt)

    # 11b) R25/R38e runtime patch (6GHz/DFS channels, live phy_mode/bw_mhz, HW TX/RX csum)
    r25_patch = WIFI_ROOT / 'r25-prep/patches/0001-runtime-6ghz-dfs-phymode-csum.patch'
    subprocess.run(['patch', '-p1', '-d', str(module), '-i', str(r25_patch)], check=True)

    # 12) Round 39 Phase 2: Monitor-Free DBS AWDL Engine (100% gated on awdl-probe=1)
    apply_awdl_hooks(module)
    apply_gtk_rekey_fix(module)

    abi_txt = abi_h.read_text()
    if 'nw_wifi_awdl_probe_set' not in abi_txt:
        abi_txt = abi_txt.replace(
            'void nw_wifi_set_screen_off(int screen_off);              /* throttle idle link polling while display is off */',
            'void nw_wifi_set_screen_off(int screen_off);              /* throttle idle link polling while display is off */\n'
            'void nw_wifi_awdl_probe_set(int enabled);                 /* Phase 0 over-the-air AWDL RF probe (0 = off) */',
            1,
        )
        abi_h.write_text(abi_txt)

    src_txt = sources_txt.read_text()
    if 'src/nw_awdl_probe.c' not in src_txt:
        src_txt = src_txt.replace('src/nw_rfkill.c\n', 'src/nw_rfkill.c\nsrc/nw_awdl_probe.c\n', 1)
        sources_txt.write_text(src_txt)

    nww_txt = nwwifi_c.read_text()
    if 'nw_awdl_probe.h' not in nww_txt:
        nww_txt = nww_txt.replace('#include "nw_wifi.h"\n', '#include "nw_wifi.h"\n#include "nw_awdl_probe.h"\n', 1)
        nww_txt = nww_txt.replace(
            'unsigned nw_wifi_wait_ms(unsigned maximum) {\n',
            'unsigned nw_wifi_wait_ms(unsigned maximum) {\n  if (nw_awdl_probe_busy && maximum > 20u) maximum = 20u;\n',
            1,
        )
        nww_txt = nww_txt.replace(
            'int nw_wifi_step(void) {\n  static unsigned last_frames; nw_wifi_control_poll(); nw_mainline_run(); lx_pump(); wmi_stuck();',
            'int nw_wifi_step(void) {\n  static unsigned last_frames; nw_wifi_control_poll(); nw_mainline_run(); lx_pump(); wmi_stuck();\n  nw_awdl_probe_step(g_hw);',
            1,
        )
        nwwifi_c.write_text(nww_txt)

    dptx_c = module / 'out/ath12k-src/wifi7/dp_tx.c'
    if dptx_c.is_symlink():
        dptx_data = dptx_c.read_text()
        dptx_c.unlink()
        dptx_c.write_text(dptx_data)
    dptx_txt = dptx_c.read_text()
    if 'nw_awdl_probe_dp_compl' not in dptx_txt:
        dptx_txt = dptx_txt.replace(
            '\t\tath12k_dp_tx_release_txbuf(dp, tx_desc, tx_desc->pool_id);\n'
            '\t\tif (ts.buf_rel_source == HAL_WBM_REL_SRC_MODULE_FW) {',
            '\t\tath12k_dp_tx_release_txbuf(dp, tx_desc, tx_desc->pool_id);\n'
            '\t\t{ extern bool nw_awdl_probe_dp_compl(struct sk_buff *, struct hal_wbm_completion_ring_tx *, struct hal_tx_status *);\n'
            '\t\t  if (nw_awdl_probe_dp_compl(desc_params.skb, tx_status, &ts)) {\n'
            '\t\t\tath12k_dp_tx_free_txbuf(dp, tx_ring, &desc_params); continue;\n'
            '\t\t  } }\n'
            '\t\tif (ts.buf_rel_source == HAL_WBM_REL_SRC_MODULE_FW) {',
            1,
        )
        dptx_c.write_text(dptx_txt)

    w7mon_c = module / 'out/ath12k-src/wifi7/dp_mon.c'
    if w7mon_c.is_symlink():
        w7mon_data = w7mon_c.read_text()
        w7mon_c.unlink()
        w7mon_c.write_text(w7mon_data)
    w7mon_txt = w7mon_c.read_text()
    if 'nw_awdl_probe_rx' not in w7mon_txt:
        w7mon_txt = w7mon_txt.replace(
            '\tmon_skb = ath12k_dp_mon_rx_merg_msdus(dp_pdev, mon_mpdu, ppduinfo, rxs);\n'
            '\tif (!mon_skb)\n'
            '\t\tgoto mon_deliver_fail;\n\n'
            '\theader = mon_skb;',
            '\tmon_skb = ath12k_dp_mon_rx_merg_msdus(dp_pdev, mon_mpdu, ppduinfo, rxs);\n'
            '\tif (!mon_skb)\n'
            '\t\tgoto mon_deliver_fail;\n'
            '\t{ extern bool nw_awdl_probe_rx(u8, const u8 *, u32, u32, s32);\n'
            '\t  if (nw_awdl_probe_rx(1, mon_skb->data, mon_skb->len, rxs->freq, rxs->signal)) {\n'
            '\t\twhile (mon_skb) { skb_next = mon_skb->next; dev_kfree_skb_any(mon_skb); mon_skb = skb_next; }\n'
            '\t\trxs->flag = 0; return 0;\n'
            '\t  } }\n'
            '\theader = mon_skb;',
            1,
        )
        w7mon_txt = w7mon_txt.replace(
            '\t\tdesc_bank = u32_get_bits(sw_cookie, DP_LINK_DESC_BANK_MASK);\n'
            '\t\tmsdu_link_desc =\n'
            '\t\t\tdp->link_desc_banks[desc_bank].vaddr +\n'
            '\t\t\t(paddr - dp->link_desc_banks[desc_bank].paddr);\n\n'
            '\t\tath12k_wifi7_hal_rx_msdu_list_get(ar, msdu_link_desc, &msdu_list,\n'
            '\t\t\t\t\t\t  &num_msdus);\n'
            '\t\tdesc_info = ath12k_dp_get_rx_desc(ar->ab->dp,\n'
            '\t\t\t\t\t\t  msdu_list.sw_cookie[num_msdus - 1]);\n'
            '\t\ttail_rx_desc = (struct hal_rx_desc *)(desc_info->skb)->data;',
            '\t\tdesc_bank = u32_get_bits(sw_cookie, DP_LINK_DESC_BANK_MASK);\n'
            '\t\tif (desc_bank >= DP_LINK_DESC_BANKS_MAX || !dp->link_desc_banks[desc_bank].vaddr) { spin_unlock_bh(&pmon->mon_lock); return rx_bufs_used; }\n'
            '\t\tmsdu_link_desc =\n'
            '\t\t\tdp->link_desc_banks[desc_bank].vaddr +\n'
            '\t\t\t(paddr - dp->link_desc_banks[desc_bank].paddr);\n\n'
            '\t\tath12k_wifi7_hal_rx_msdu_list_get(ar, msdu_link_desc, &msdu_list,\n'
            '\t\t\t\t\t\t  &num_msdus);\n'
            '\t\tif (!num_msdus) { spin_unlock_bh(&pmon->mon_lock); return rx_bufs_used; }\n'
            '\t\tdesc_info = ath12k_dp_get_rx_desc(ar->ab->dp,\n'
            '\t\t\t\t\t\t  msdu_list.sw_cookie[num_msdus - 1]);\n'
            '\t\tif (!desc_info || !desc_info->skb) { spin_unlock_bh(&pmon->mon_lock); return rx_bufs_used; }\n'
            '\t\ttail_rx_desc = (struct hal_rx_desc *)(desc_info->skb)->data;',
            1,
        )
        w7mon_txt = w7mon_txt.replace(
            '\tring_id = dp->rxdma_err_dst_ring[mac_id].ring_id;',
            '\t{ int dst_id = mac_id < dp->hw_params->num_rxdma_dst_ring ? mac_id : 0;\n'
            '\t  if (!dp->rxdma_err_dst_ring[dst_id].vaddr) return;\n'
            '\t  ring_id = dp->rxdma_err_dst_ring[dst_id].ring_id; }',
            1,
        )
        w7mon_c.write_text(w7mon_txt)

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
        '-DCONFIG_PM=1', '-DCONFIG_PM_SLEEP=1',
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

    hot_o2 = set()

    def compile_one(job):
        src, obj, extra = job
        raw_obj = raw_dir / obj.name
        opt = ['-O2'] if src.name in hot_o2 else []
        cmd = [clang, '-c', *extra, *flags, *opt, str(src), '-o', str(raw_obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f'compile failed ({src}):\n{r.stderr[-4000:]}')
        return raw_obj

    with ThreadPoolExecutor(max_workers=8) as pool:
        raw_objects = list(pool.map(compile_one, jobs))

    keep = {
        '_nw_wifi_start', '_nw_wifi_step', '_nw_wifi_stop', '_nw_wifi_stats', '_nw_wifi_set_events',
        '_nw_wifi_scan', '_nw_wifi_scan_frequencies', '_nw_wifi_abort_scan', '_nw_wifi_bss_count', '_nw_wifi_bss_get',
        '_nw_wifi_supported_channels',
        '_nw_wifi_connect', '_nw_wifi_disconnect', '_nw_wifi_tx', '_nw_wifi_status_get', '_nw_wifi_where',
        '_nw_wifi_power', '_nw_wifi_set_power_save', '_nw_wifi_set_screen_off', '_nw_wifi_pm_stats',
        '_nw_wifi_awdl_probe_set', '_nw_wifi_awdl_set_ops', '_nw_wifi_awdl_tx_eth', '_nw_wifi_awdl_service_req',
        '_nw_wifi_set_ipv4', '_nw_wifi_pm_config', '_nw_wifi_pm_suspend', '_nw_wifi_pm_resume',
        '_nw_wifi_tx_packet', '_nw_wifi_tx_packet_csum', '_nw_wifi_link_state', '_nw_wifi_tx_reasons',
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
