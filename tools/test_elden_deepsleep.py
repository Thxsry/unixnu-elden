# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest

from elden_deepsleep import assess, parse_snapshot, _preflight


def snapshot(entries=1, phase=5, asleep=15006, reason=2, last_id=27,
             psci_ok=1, psci_ms=14998, psci_den=0, psci_err=0,
             abs_ms=200000, diff_ms=15006, idle=100, ss3=1,
             fault=0, disabled=0, flags=1, firmware=0):
    lines=[
        f'ELDEN-S2IDLE: hook=1 board=1 wake_after=15s psci=0x200c354 wakeflags=0x{flags:x}(n=1) abs={abs_ms}ms cont={abs_ms+diff_ms}ms diff={diff_ms}ms',
        f'ELDEN-S2IDLE: stats phase={phase} entries={entries} asleep={asleep}ms last_id={last_id} reason={reason} cpu_off_fail=0(rc=0) ticks=0 spur=0 mask=0 unarm=0',
        f'ELDEN-S2IDLE: psci ok={psci_ok}({psci_ms}ms) den={psci_den} err={psci_err} last_rc=0',
        f'ELDEN-S2IDLE-PM: disabled={disabled} enabled=1 force=0 pstate=4 cpuAssert=0 lastErr=0 enters={entries} exits={entries} snap=(idleEn=0 idleMs=1000 pIdle=0 pSys=0 userDis=0 boot=0 ac=1)',
        'ELDEN-SLEEPTCS: armed=0 cur=0x0 auto=0xf4f arms=2 disarms=2 last_rc=0 scrOff=0',
        *[f'ELDEN-PMSTATS: off=0x48 {dom} count={firmware} acc_ms={firmware*5000} in=0 out=0' for dom in ('aosd','cxsd','ddr')],
        *[f'ELDEN-PSCI-IDLE: cpu={i} wfi=10 c4=20({idle}ms) cl5=2({idle}ms) ss3={ss3}({ss3*10}ms) den=0 veto=0/0 err=0(rc=0 st=0x0)' for i in range(8)],
        f'ELDEN-A830-PERF: faults={fault} smmu=0 gmu=0 recoveries=0 wait-timeouts=0',
    ]
    return parse_snapshot(('\n'.join(lines)+'\n').encode())


EVENTS=(b'ELDEN-S2IDLE-PM: entering sleepKernel() #2\n'
        b'ELDEN-WIFI-PM: sys_suspend rc=0 ms=80 mhi_st=5 M0=2 M3=1\n'
        b'ELDEN-UFS-PM: sleep=1 saved=0x1ff off=0x1ff\n'
        b'ELDEN-ADSP-PM: sleep=1 sleepstate=0x1000 entry=1\n'
        b'ELDEN-UFS-PM: sleep=0 saved=0x1ff on=0x1ff\n'
        b'ELDEN-ADSP-PM: sleep=0 sleepstate=0x0 entry=1\n'
        b'ELDEN-WIFI-PM: sys_resume rc=0 ms=24 mhi_st=4 M0=3 M3=1\n'
        b'ELDEN-S2IDLE-PM: sleepKernel() returned #2\n'
        b'ELDEN-DSI-PM: cmd=0x28 ok=1\nELDEN-DSI-PM: cmd=0x10 ok=1\n'
        b'ELDEN-DSI-PM: cmd=0x11 ok=1\nELDEN-DSI-PM: cmd=0x29 ok=1\n')


class DeepSleepTests(unittest.TestCase):
    def setUp(self):
        self.before=snapshot()
        self.after=snapshot(entries=2,asleep=65006,abs_ms=220000,diff_ms=80012,psci_ok=6,psci_ms=79995,idle=300,ss3=3)

    def test_native_timer_and_firmware_unproven(self):
        r=assess(self.before,self.after,EVENTS,'native-timer',65)
        self.assertEqual(r['native']['status'],'PASS')
        self.assertTrue(r['native']['ss3_residency_ok'])
        self.assertEqual(r['clock_delta']['sleep_offset_ms'],65006)
        self.assertEqual(r['idle']['totals']['c4_ms'],1600)
        self.assertTrue(r['idle']['ss3_observed'])
        self.assertFalse(any(d['observed'] for d in r['firmware_collapse'].values()))
        self.assertTrue(r['drivers']['ufs_suspend_resume_masks_match'])
        self.assertTrue(r['drivers']['gpu_health_measured'])

    def test_psci_idle_is_not_native_suspend(self):
        after=snapshot(abs_ms=280000,idle=300,ss3=4)
        r=assess(self.before,after,EVENTS,'native-timer',65)
        self.assertTrue(r['idle']['ss3_observed'])
        self.assertEqual(r['native']['status'],'FAIL')

    def test_psci_denied_and_wfi_fallback_not_deep(self):
        after=snapshot(entries=2,asleep=65006,abs_ms=220000,diff_ms=80012,psci_ok=1,psci_ms=14998,psci_den=1)
        r=assess(self.before,after,EVENTS,'native-timer',65)
        self.assertTrue(r['native']['completed_cycle'])
        self.assertFalse(r['native']['ss3_residency_ok'])
        self.assertEqual(r['native']['status'],'FAIL')

    def test_clock_reset_and_boot_marker(self):
        r=assess(self.after,self.before,EVENTS,'native-timer',65)
        self.assertFalse(r['same_boot_monotonic'])
        self.assertIsNone(r['native']['root_delta']['enters'])
        r=assess(self.before,self.after,EVENTS+b'ELDEN-S2IDLE: ArmCpu platform-sleep hook armed', 'native-timer',65)
        self.assertFalse(r['same_boot_monotonic'])

    def test_physical_wake_is_not_timer_fallback(self):
        after=snapshot(entries=2,asleep=13000,reason=1,last_id=778,abs_ms=220000,diff_ms=28006,psci_ok=2,psci_ms=27990)
        self.assertEqual(assess(self.before,after,EVENTS,'native-physical',65)['native']['status'],'PASS')
        self.assertEqual(assess(self.before,self.after,EVENTS,'native-physical',65)['native']['status'],'FAIL')

    def test_driver_errors_and_missing_gpu_counters(self):
        r=assess(self.before,self.after,EVENTS+b'ELDEN-S2IDLE-PM: ufs resume rc=-110\n','native-timer',65)
        self.assertEqual(r['native']['status'],'FAIL')
        after=snapshot(entries=2,asleep=65006,abs_ms=220000,diff_ms=80012,psci_ok=6,psci_ms=79995,fault=1)
        self.assertEqual(assess(self.before,after,EVENTS,'native-timer',65)['drivers']['gpu_health_failures'],{'A830-PERF.faults':1})
        after['gpu']={}
        self.assertFalse(assess(self.before,after,EVENTS,'native-timer',65)['drivers']['gpu_health_measured'])

    def test_ufs_partial_gate_not_rail_collapse(self):
        r=assess(self.before,self.after,EVENTS.replace(b'off=0x1ff',b'off=0x1'),'native-timer',65)
        self.assertEqual(r['native']['status'],'PASS')
        self.assertFalse(r['drivers']['ufs_gate_full_observed'])
        self.assertTrue(r['drivers']['ufs_resume_mask_ok'])
        self.assertEqual(r['drivers']['ufs_suspend']['off'],1)
        r=assess(self.before,self.after,EVENTS.replace(b'on=0x1ff',b'on=0x1'),'native-timer',65)
        self.assertEqual(r['native']['status'],'FAIL')

    def test_native_preflight_respects_policy(self):
        _preflight(self.before,'native-timer')
        with self.assertRaisesRegex(RuntimeError,'actual native sleep-disabled'):_preflight(snapshot(disabled=1),'native-timer')
        with self.assertRaises(RuntimeError):_preflight(snapshot(flags=0),'native-physical')

    def test_native_boot_event_is_not_cached_check(self):
        raw=(b'ELDEN-S2IDLE-PM: disabled=1 enabled=0 force=0 pstate=4 cpuAssert=0 lastErr=2 enters=0 exits=0 '
             b'snap=(idleEn=1 idleMs=0 pIdle=0 pSys=0 userDis=0 boot=1 ac=1)\n'
             b'ELDEN-S2IDLE-PM: nativeBootComplete=1 dtSleepDisabled=1 bootEffectiveDisabled=1\n')
        r=parse_snapshot(raw)
        self.assertTrue(r['root_cached_boot_stale'])
        self.assertEqual(r['root']['disabled'],1)
        self.assertEqual(r['root_boot']['native_boot_complete'],1)
        before=snapshot();before['root_boot']={'native_boot_complete':0}
        with self.assertRaisesRegex(RuntimeError,'boot-completion event'):_preflight(before,'native-timer')


if __name__=='__main__':unittest.main()
