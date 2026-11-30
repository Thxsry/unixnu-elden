#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate Elden dark standby and native IOPMrootDomain/PSCI sleep separately.

Default is a read-only awake snapshot. The three cycle modes explicitly
exercise sleep/wake on the attached test tablet; none uses force sleep,
changes the PSCI state, wake sources, CPU OPPs, thermal/watchdog policy, or
resets counters. The timer is bounded and its prior value is restored when
the original boot responds. Do not poll the device during the dark dwell.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import time

from elden_fluidity import Console, stats_snapshot, health_failures
from elden_thermal import idle_samples
from elden_wifi_check import check_lan, wifi_log_metrics

SLEEP_CFG = re.compile(rb'ELDEN-S2IDLE: hook=(\d+) board=(\d+) wake_after=(\d+)s psci=0x([0-9a-f]+) wakeflags=0x([0-9a-f]+)\(n=(\d+)\) abs=(\d+)ms cont=(\d+)ms diff=(\d+)ms', re.I)
SLEEP_STATS = re.compile(rb'ELDEN-S2IDLE: stats phase=(\d+) entries=(\d+) asleep=(\d+)ms last_id=(\d+) reason=(\d+) cpu_off_fail=(\d+)\(rc=(-?\d+)\) ticks=(\d+) spur=(\d+) mask=(\d+) unarm=(\d+)')
SLEEP_PSCI = re.compile(rb'ELDEN-S2IDLE: psci ok=(\d+)\((\d+)ms\) den=(\d+) err=(\d+) last_rc=(-?\d+)')
ROOT = re.compile(rb'ELDEN-S2IDLE-PM: disabled=(\d+) enabled=(\d+) force=(\d+) pstate=(\d+) cpuAssert=(\d+) lastErr=(\d+) enters=(\d+) exits=(\d+) snap=\(idleEn=(\d+) idleMs=(\d+) pIdle=(\d+) pSys=(\d+) userDis=(\d+) boot=(\d+) ac=(\d+)\)')
ROOT_BOOT = re.compile(rb'ELDEN-S2IDLE-PM: nativeBootComplete=(\d+) dtSleepDisabled=(\d+) bootEffectiveDisabled=(\d+)')
TCS = re.compile(rb'ELDEN-SLEEPTCS: armed=(\d+) cur=0x([0-9a-f]+) auto=0x([0-9a-f]+) arms=(\d+) disarms=(\d+) last_rc=(-?\d+) scrOff=(\d+)', re.I)
FW = re.compile(rb'ELDEN-PMSTATS: off=0x[0-9a-f]+ (aosd|cxsd|ddr)\s+count=(\d+) acc_ms=(\d+) in=(\d+) out=(\d+)', re.I)
ENTER = re.compile(rb'ELDEN-S2IDLE-PM: entering sleepKernel\(\) #(\d+)')
RETURN = re.compile(rb'ELDEN-S2IDLE-PM: sleepKernel\(\) returned #(\d+)')


def _last(pattern, keys, raw, hex_fields=()):
    matches = pattern.findall(raw)
    if not matches:
        return {}
    return {key: int(val, 16 if key in hex_fields else 10)
            for key, val in zip(keys, matches[-1])}


def parse_snapshot(raw):
    cfg = _last(SLEEP_CFG, ('hook','board','wake_after_s','psci','wakeflags','wake_spis','abs_ms','cont_ms','diff_ms'), raw, ('psci','wakeflags'))
    sleep = _last(SLEEP_STATS, ('phase','entries','asleep_ms','last_id','reason','cpu_off_fail','cpu_off_rc','ticks','spur','mask','unarm'), raw)
    psci = _last(SLEEP_PSCI, ('ok','ms','den','err','last_rc'), raw)
    root = _last(ROOT, ('disabled','enabled','force','pstate','cpu_assert','last_err','enters','exits','idle_enabled','idle_ms','prevent_idle','prevent_system','user_disabled','booting','ac'), raw)
    root_boot = _last(ROOT_BOOT, ('native_boot_complete','dt_sleep_disabled','boot_effective_disabled'), raw)
    for key in ('dt_sleep_disabled','boot_effective_disabled'):
        if root_boot.get(key)==0xffffffff:root_boot[key]=None
    tcs = _last(TCS, ('armed','mask','auto','arms','disarms','last_rc','screen_off'), raw, ('mask','auto'))
    return {'config':cfg,'native':sleep,'native_psci':psci,'root':root,'root_boot':root_boot,
            'root_cached_boot_stale':bool(root.get('booting') and root_boot.get('native_boot_complete')) if root_boot else None,
            'tcs':tcs,
            'cpu_idle':idle_samples(raw),
            'firmware':{name.decode().lower():{'count':int(count),'ms':int(ms),'in':int(tin),'out':int(tout)}
                        for name,count,ms,tin,tout in FW.findall(raw)},
            'gpu':stats_snapshot(raw)}


def _delta(before, after, keys):
    """A counter reset/missing field makes the delta unavailable, never zero."""
    return {k: after[k]-before[k] if k in before and k in after and after[k] >= before[k] else None
            for k in keys}


def assess(before, after, raw, mode, duration_s, min_physical_s=2):
    bcfg, acfg = before['config'], after['config']
    reboot_seen = b'ELDEN-S2IDLE: ArmCpu platform-sleep hook armed' in raw
    same_boot = bool(bcfg and acfg and not reboot_seen and all(acfg[k] >= bcfg[k] for k in ('abs_ms','cont_ms','diff_ms')))
    n = _delta(before['native'], after['native'], ('entries','cpu_off_fail','spur','mask','unarm'))
    root = _delta(before['root'], after['root'], ('enters','exits'))
    psci = _delta(before['native_psci'], after['native_psci'], ('ok','ms','den','err'))
    idle = {str(i): _delta(before['cpu_idle'].get(str(i), {}), after['cpu_idle'].get(str(i), {}),
                           ('c4','c4_ms','cl5','cl5_ms','ss3','ss3_ms','denied','ufs_veto','drv2_veto','err')) for i in range(8)}
    idle_totals = {k: sum(i[k] for i in idle.values()) if all(i[k] is not None for i in idle.values()) else None
                   for k in ('c4','c4_ms','cl5','cl5_ms','ss3','ss3_ms','denied','ufs_veto','drv2_veto','err')}
    firmware = {}
    for domain in ('aosd','cxsd','ddr'):
        d = _delta(before['firmware'].get(domain, {}), after['firmware'].get(domain, {}), ('count','ms'))
        d['observed'] = same_boot and d['count'] is not None and d['count'] > 0 and d['ms'] is not None and d['ms'] > 0
        firmware[domain] = d
    clocks = {'abs_ms':acfg.get('abs_ms',0)-bcfg.get('abs_ms',0),
              'cont_ms':acfg.get('cont_ms',0)-bcfg.get('cont_ms',0),
              'sleep_offset_ms':acfg.get('diff_ms',0)-bcfg.get('diff_ms',0)} if same_boot else {}
    # In the native hook `asleep` is the latest interval, not accumulated
    # residency. CPU idle SS3 counts separately from the hook's PSCI method.
    last = after['native']
    completed = (same_boot and n['entries']==1 and root['enters']==1 and root['exits']==1
                 and last.get('phase')==5 and last.get('asleep_ms',0)>0)
    wake_expected = None
    if mode == 'native-timer':
        # A timer-backed wake should match the *in-hook* configured duration,
        # not wall-clock time including device suspend/resume.
        wake_expected = (last.get('reason')==2 and last.get('last_id')==27 and
                         abs(last.get('asleep_ms',0)-duration_s*1000)<=max(1000, duration_s*100))
    elif mode == 'native-physical':
        wake_expected = (last.get('reason')==1 and last.get('last_id')==778 and
                         min_physical_s*1000<=last.get('asleep_ms',0)<=duration_s*1000+1000)
    # Denied PSCI calls can fall back to plain WFI. Do not call that deep sleep.
    residency_ok = (completed and acfg.get('psci')==0x200c354 and psci['ok'] is not None and psci['ok']>0
                    and psci['ms'] is not None and psci['ms']>=last.get('asleep_ms',0)*0.95
                    and psci['err']==0 and psci['den']==0)
    clock_ok = completed and abs(clocks.get('sleep_offset_ms',0)-last.get('asleep_ms',0))<=1000
    hook_errors = re.findall(rb'ELDEN-S2IDLE-PM: (?:wifi|ufs|adsp) (?:suspend|resume) rc=(-?\d+)', raw)
    wifi_events = {stage: [int(rc) for rc in re.findall(rb'ELDEN-WIFI-PM: sys_'+stage.encode()+rb' rc=(-?\d+)', raw)]
                   for stage in ('suspend','resume')}
    wifi_timeouts = bool(re.search(rb'ELDEN-WIFI-PM: sys_(?:suspend|resume) timeout', raw))
    ufs_off = re.findall(rb'ELDEN-UFS-PM: sleep=1 saved=0x([a-f0-9]+) off=0x([a-f0-9]+)', raw, re.I)
    ufs_on = re.findall(rb'ELDEN-UFS-PM: sleep=0 saved=0x([a-f0-9]+) on=0x([a-f0-9]+)', raw, re.I)
    ufs_suspend = ({'saved':int(ufs_off[-1][0],16),'off':int(ufs_off[-1][1],16)} if ufs_off else {})
    ufs_resume = ({'saved':int(ufs_on[-1][0],16),'on':int(ufs_on[-1][1],16)} if ufs_on else {})
    ufs_resume_match = bool(ufs_suspend and ufs_resume and ufs_suspend['saved']==ufs_resume['saved'] and ufs_resume['saved']==ufs_resume['on'])
    ufs_full = bool(ufs_suspend and ufs_suspend['saved']==ufs_suspend['off'] and ufs_suspend['saved']!=0)
    ufs_match = ufs_resume_match and ufs_full
    ufs_busy = b'ELDEN-UFS-PM: sleep=1 skip busy' in raw
    adsp_sleep = [int(s) for s in re.findall(rb'ELDEN-ADSP-PM: sleep=(\d+) sleepstate=', raw)]
    # Do not expose Wi-Fi IP/MAC in the report or recopy arbitrary log lines.
    gpu_delta = _delta(before['gpu'], after['gpu'], before['gpu'].keys() & after['gpu'].keys())
    gpu_bad = health_failures({k:v for k,v in gpu_delta.items() if v is not None})
    gpu_measured = all(gpu_delta.get('A830-PERF.'+k) is not None for k in ('faults','smmu','gmu','recoveries','wait-timeouts'))
    crash = bool(re.search(rb'ELDEN PANIC|panic\(cpu|GPU.*(?:HANG|recover failed)', raw, re.I))
    panel_sleep = all(re.search(rb'ELDEN-DSI-PM: cmd=0x'+c+rb' ok=1\b',raw) for c in (b'28',b'10'))
    panel_wake = all(re.search(rb'ELDEN-DSI-PM: cmd=0x'+c+rb' ok=1\b',raw) for c in (b'11',b'29'))
    gpu_collapse = bool(re.search(rb'ELDEN-A830-PWR:[^\r\n]*screenOff=1 cxOn=0 cxLost=1',raw))
    gpu_recovered = bool(re.search(rb'ELDEN-A830-PWR:[^\r\n]*screenOff=0 cxOn=1 cxLost=0',raw))
    native_ok = (completed and bool(residency_ok) and bool(clock_ok) and wake_expected is not False
                 and n['cpu_off_fail']==0 and n['mask']==0 and n['unarm']==0 and not any(int(x) for x in hook_errors)
                 and not wifi_timeouts and all(not any(s) for s in wifi_events.values()) and not ufs_busy
                 and (not ufs_resume or ufs_resume_match) and not crash)
    return {'same_boot_monotonic':same_boot,'new_boot_marker_seen':reboot_seen,'clock_delta':clocks,
            'native':{'completed_cycle':completed,'entry_delta':n,'root_delta':root,
                      'psci_delta':psci,'last_sleep':last,'wake_expected':wake_expected,
                      'clock_sleep_offset_ok':bool(clock_ok),'ss3_residency_ok':bool(residency_ok),
                      'status':'PASS' if native_ok else 'FAIL' if mode.startswith('native') else 'NOT_REQUIRED',
                      'observed_enters':len(ENTER.findall(raw)),'observed_returns':len(RETURN.findall(raw))},
            'idle':{'per_core':idle,'totals':idle_totals,'ss3_observed':same_boot and bool(idle_totals['ss3_ms'])},
            'firmware_collapse':firmware,
            'drivers':{'root_hook_error':any(int(x) for x in hook_errors),'wifi':wifi_events,'wifi_timeout':wifi_timeouts,
                       'ufs_suspend':ufs_suspend,'ufs_resume':ufs_resume,'ufs_gate_full_observed':ufs_full,
                       'ufs_resume_mask_ok':ufs_resume_match,'ufs_suspend_resume_masks_match':ufs_match,'ufs_skip_busy':ufs_busy,'adsp_sleep_resume_seen':0 in adsp_sleep and 1 in adsp_sleep,
                       'panel_sleep':panel_sleep,'panel_wake':panel_wake,'gpu_collapse_seen':gpu_collapse,'gpu_resume_seen':gpu_recovered,
                       'gpu_health_measured':gpu_measured,'gpu_health_failures':gpu_bad,'panic_seen':crash}}


class SleepSession:
    """One serial reader. Keep read-only capture during a USB re-enumeration."""
    def __init__(self, device, path):
        self.device, self.path = device, path
        self.console = Console(device, path)

    def close(self):
        if self.console:
            self.console.close()
            self.console = None

    def pump(self, seconds):
        self.console.pump(seconds)

    def dwell(self, seconds, event_offset=None, physical=False):
        until = time.monotonic()+seconds
        seen=event_offset
        tail=b''
        returned=False
        entered=False
        while time.monotonic()<until:
            if self.console is None:
                # Sleep may momentarily park the USB CDC device. A reopened
                # port is not permission to send a request before the dwell ends.
                try:
                    self.console = Console(self.device, self.path)
                except OSError:
                    time.sleep(.3)
                    continue
            try:
                self.console.pump(min(.25,max(0,until-time.monotonic())))
            except OSError:
                self.close()
            if seen is not None:
                # Only observe the recorded stream; never request a status
                # while the native system is supposed to be asleep.
                with self.path.open('rb') as fp:
                    fp.seek(seen);tail+=fp.read();seen=fp.tell()
                if not entered and ENTER.search(tail):
                    entered=True
                    if physical:
                        print('Native sleepKernel entry observed. Wait several seconds for device suspend, then press the actual Power button once.',flush=True)
                returned=returned or bool(RETURN.search(tail))
                if returned and self.console:
                    self.console.pump(2)
                    return
                tail=tail[-512:]
        if self.console is None:
            raise RuntimeError('USB still unavailable after bounded sleep/wake window; inspect physical device')

    def command(self, text, marker, timeout=10):
        c=self.console
        offset=len(c.raw)
        c.send(text); c.wait(marker,offset,timeout);c.pump(.15)
        return bytes(c.raw[offset:])

    def snapshot(self, gpu=False):
        raw=self.command('s2idle',ROOT)
        raw+=self.command('psciidle',re.compile(rb'ELDEN-PSCI-IDLE: end'))
        raw+=self.command('pmstats',re.compile(rb'ELDEN-PMSTATS: end'))
        raw+=self.command('sleeptcs',TCS)
        if gpu:
            raw+=self.console.stats()
        return raw,parse_snapshot(raw)


def _complete(snapshot):
    return bool(all(snapshot[k] for k in ('config','native','native_psci','root','tcs')) and len(snapshot['cpu_idle'])==8)


def _preflight(snapshot, mode):
    if not _complete(snapshot):
        raise RuntimeError('incomplete sleep counters; no state changed')
    if snapshot['tcs']['screen_off']:
        raise RuntimeError('start with the screen visibly awake on the test lock/Home screen')
    if mode.startswith('native'):
        cfg,r=snapshot['config'],snapshot['root']
        if not cfg['hook'] or not cfg['board'] or cfg['psci']!=0x200c354:
            raise RuntimeError('the existing native sleep hook/SS3 state is not armed; no configuration changed')
        if r['disabled']:
            raise RuntimeError('actual native sleep-disabled flag is set; booting/lastErr are cached policy diagnostics. Use a separately packed /defaults/sleep-disabled=0 test image, not force/enable; no configuration changed')
        if r['user_disabled'] or r['force'] or r['enters']!=r['exits']:
            raise RuntimeError('user sleep disabled, a force request is active, or an earlier cycle is incomplete; no configuration changed')
        if snapshot['root_boot'] and not snapshot['root_boot']['native_boot_complete']:
            raise RuntimeError('stock boot-completion event not observed; no configuration changed')
        if not cfg['wakeflags']&1:
            raise RuntimeError('physical power backup wake source is not armed; do not change wakeflags implicitly')


def _write_report(path,result):
    (path/'report.json').write_text(json.dumps(result,indent=2)+'\n')
    lines=['# Elden deep-sleep verification','',f"Mode: {result['mode']}",f"Status: {result['status']}",'']
    if 'error' in result: lines+=['Error: '+result['error'],'']
    if 'before' in result:
        b=result['before'];root=b.get('root',{});live=b.get('root_boot',{})
        lines+=['| Root PM state before test | Result |','|---|---|',
                f"| Actual sleep-disabled flag | {root.get('disabled','unknown')} |",
                f"| Last policy-check booting / error (cached) | {root.get('booting','unknown')} / {root.get('last_err','unknown')} |",
                f"| Native boot-completion event (live marker) | {live.get('native_boot_complete','not instrumented')} |",
                f"| `/defaults/sleep-disabled` at native boot-completion | {live.get('dt_sleep_disabled','not instrumented')} |",'']
    if 'assessment' in result:
        a=result['assessment']; n=a['native']; idle=a['idle']['totals']
        lines+=['| Metric | Result |','|---|---|',f"| Native sleepKernel / hook | {n['status']} |",
                f"| In-hook SS3 residency evidence | {n['ss3_residency_ok']} |",
                f"| CPU idle delta C4 / CL5 / SS3 (core-ms) | {idle['c4_ms']} / {idle['cl5_ms']} / {idle['ss3_ms']} |",
                f"| Firmware AOSS/CXSD/DDR collapse | {' / '.join(str(v['observed']) for v in a['firmware_collapse'].values())} |",
                f"| Panel sleep/wake | {a['drivers']['panel_sleep']} / {a['drivers']['panel_wake']} |",
                f"| UFS full gate observed / resume masks matched | {a['drivers']['ufs_gate_full_observed']} / {a['drivers']['ufs_resume_mask_ok']} |",
                f"| GPU health counters measured / errors | {a['drivers']['gpu_health_measured']} / {len(a['drivers']['gpu_health_failures'])} |",
                f"| Postwake LAN test | {result.get('wifi_lan',{}).get('ping_ok','not run')} |",'']
    lines+=['PSCI idle and native sleep counters do not prove the whole SoC rails collapsed. Zero/unavailable firmware counters are unproven, not a power measurement. A screenshot needs visual inspection. Wi-Fi checks, if requested, run only after waking.']
    (path/'REPORT.md').write_text('\n'.join(lines)+'\n')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--device',default='/dev/cu.usbmodemELDEN_XNU1')
    p.add_argument('--mode',choices=('snapshot','standby','native-timer','native-physical'),default='snapshot')
    p.add_argument('--seconds',type=int,default=30,help='dark dwell, or in-hook timer/fallback wake (5..120 s)')
    p.add_argument('--capture',action='store_true',help='take a post-wake USB screenshot for visual HEIC/render inspection')
    p.add_argument('--postwake-ui',action='store_true',help='run actual Home page-stress panel/gesture test after wake; requires unlocked test Home UI')
    p.add_argument('--wifi-host',help='explicit private IP of this tablet, for post-wake ping and /health only')
    p.add_argument('--boot-log',type=Path,help='optional USB boot log of the same RAM boot to identify this tablet’s Wi-Fi address, never scan')
    p.add_argument('--require-firmware-collapse',action='store_true',help='nonzero exit unless all three firmware counters advance')
    p.add_argument('--offline',nargs=3,type=Path,metavar=('BEFORE','AFTER','EVENTS'),help='analyse three raw same-boot logs, no device access')
    a=p.parse_args()
    if not 5<=a.seconds<=120:p.error('--seconds must be 5..120')
    if a.offline and a.mode=='snapshot':p.error('--offline requires a cycle mode')
    if a.offline and (a.capture or a.postwake_ui or a.wifi_host or a.boot_log):p.error('--offline does not perform live checks')
    if a.mode=='snapshot' and (a.capture or a.postwake_ui or a.wifi_host or a.boot_log):p.error('snapshot only reads the awake console; cycle modes perform postwake checks')
    a.out.mkdir(parents=True,exist_ok=False)
    result={'schema':1,'mode':a.mode,'seconds':a.seconds,'status':'INCOMPLETE'}
    try:
        if a.offline:
            before,after,events=(v.read_bytes() for v in a.offline)
            result['before']=parse_snapshot(before);result['after']=parse_snapshot(after)
            result['assessment']=assess(result['before'],result['after'],events,a.mode,a.seconds)
        else:
            s=SleepSession(a.device,a.out/'usb.log')
            timer_changed=False;prior_timer=0
            try:
                s.pump(.3);raw,before=s.snapshot(gpu=a.mode!='snapshot')
                (a.out/'before.snapshot.log').write_bytes(raw);result['before']=before
                if a.mode=='snapshot':
                    result['status']='SNAPSHOT' if _complete(before) else 'INCOMPLETE'
                else:
                    _preflight(before,a.mode);prior_timer=before['config']['wake_after_s']
                    event_offset=(a.out/'usb.log').stat().st_size
                    s.console.input('hid key power');s.pump(3)
                    # No snapshot commands during the timed dark dwell. Verify
                    # sleep on the *event* log and the postwake state instead.
                    if a.mode=='standby':
                        s.dwell(a.seconds)
                    else:
                        # One read at the pre-dwell boundary, not during the
                        # timer's sleep interval. Never issue a sleep request
                        # on an unexpected screen state.
                        panel=s.command('sleeptcs',TCS)
                        if parse_snapshot(panel)['tcs'].get('screen_off')!=1:
                            raise RuntimeError('screen did not enter dark state; native request not issued')
                        timer_changed=True
                        s.console.send(f's2idle sleep {a.seconds}')
                        if a.mode=='native-physical':
                            print('Wait for the native sleep entry prompt. The timer is a fallback, not a passing physical wake.',flush=True)
                        s.dwell(a.seconds+30,event_offset,a.mode=='native-physical')
                    # Only wake via synthetic Power if the original device
                    # reports it is still dark. An early physical wake must
                    # not be followed by a second Power toggle.
                    after_raw,after=s.snapshot(gpu=False)
                    if a.mode=='standby':
                        result['dark_at_end_of_dwell']=after['tcs'].get('screen_off')==1
                    if timer_changed:
                        # Restore the timer as soon as the original boot is
                        # proven to have responded, before any UI/GPU test.
                        raw=(a.out/'usb.log').read_bytes()[event_offset:]
                        evidence=assess(before,after,raw,a.mode,a.seconds)
                        if not evidence['same_boot_monotonic']:
                            raise RuntimeError('cannot restore wake timer without confirming the same boot')
                        r=after['root']
                        denied=(r.get('last_err',0) or re.search(rb'ELDEN-S2IDLE: demand_sleep rc=0x[0-9a-f]*[1-9a-f][0-9a-f]*\b',raw,re.I))
                        if not (evidence['native']['completed_cycle'] or (r.get('enters')==r.get('exits') and denied)):
                            raise RuntimeError('native request not proven completed/denied; keep its temporary fallback timer pending inspection')
                        restore=s.command(f's2idle wake {prior_timer}',re.compile(rb'ELDEN-S2IDLE: wake_after='+str(prior_timer).encode()+rb's'))
                        result['timer_restored']=bool(restore)
                        timer_changed=False
                    if after['tcs'].get('screen_off')==1:
                        s.console.input('hid key power');s.pump(4)
                    elif after['tcs'].get('screen_off')!=0:
                        raise RuntimeError('screen state unknown after sleep; do not blindly toggle Power')
                    after_raw,after=s.snapshot(gpu=True)
                    (a.out/'after.snapshot.log').write_bytes(after_raw);result['after']=after
                    if after['tcs'].get('screen_off')!=0:
                        raise RuntimeError('postwake panel is not reported awake')
                    raw=(a.out/'usb.log').read_bytes()[event_offset:]
                    (a.out/'cycle-events.log').write_bytes(raw)
                    result['assessment']=assess(before,after,raw,a.mode,a.seconds)
            finally:
                s.close()
                if timer_changed:result['timer_restore_pending']=prior_timer
            if a.capture and a.mode!='snapshot':
                run=subprocess.run([sys.executable,'-B',str(Path(__file__).with_name('elden-usb-shot.py')),'--device',a.device,'--out',str(a.out/'postwake.png')],timeout=30,capture_output=True)
                result['screenshot_ok']=run.returncode==0 and (a.out/'postwake.png').exists()
            if (a.wifi_host or a.boot_log) and a.mode!='snapshot':
                if not result.get('assessment',{}).get('same_boot_monotonic'):
                    raise RuntimeError('skip LAN checks after possible reboot')
                host=a.wifi_host
                if not host:
                    boot=a.boot_log.read_bytes().rsplit(b'[USB XNU connected]',1)[-1]
                    metrics=wifi_log_metrics(boot+b'\n'+(a.out/'usb.log').read_bytes())
                    host=metrics['address']
                    result['wifi_associated']=bool(host and metrics['last_sta_state']==6)
                if host:result['wifi_lan']=check_lan(host)
                else:result['wifi_lan']={'ping_ok':False,'health_pass':0,'unavailable':True}
            if a.postwake_ui:
                if not result.get('assessment',{}).get('same_boot_monotonic'):
                    raise RuntimeError('skip postwake UI after possible reboot')
                ui_path=a.out/'postwake-ui'
                ui=subprocess.run([sys.executable,'-B',str(Path(__file__).with_name('elden_fluidity.py')),
                                   '--device',a.device,'--out',str(ui_path),'--only','home-page-stress','--repeat','1'],timeout=60)
                result['postwake_ui_ok']=ui.returncode==0
        if 'assessment' in result:
            z=result['assessment']; d=z['drivers']; core=z['idle']['totals']
            ok=(z['same_boot_monotonic'] and not d['panic_seen'] and not d['gpu_health_failures'] and
                (a.mode=='standby' and d['panel_sleep'] and d['panel_wake'] and core['err']==0 and result.get('dark_at_end_of_dwell',True) or
                 a.mode.startswith('native') and z['native']['status']=='PASS'))
            if a.capture:ok=ok and result.get('screenshot_ok',False)
            if a.postwake_ui:ok=ok and result.get('postwake_ui_ok',False)
            if a.wifi_host or a.boot_log:
                lan=result.get('wifi_lan',{});ok=ok and lan.get('ping_ok') and lan.get('health_pass')==10
            collapse=all(v['observed'] for v in z['firmware_collapse'].values())
            if a.require_firmware_collapse:ok=ok and collapse
            # Core sleep/recovery is an independent gate; absence of full
            # firmware/driver evidence must never appear as a qualified PASS.
            if ok:
                driver_measured=(d['panel_sleep'] and d['panel_wake'] and d['gpu_resume_seen'] and d['gpu_health_measured'] and
                                 (a.mode=='standby' or (d['ufs_resume_mask_ok'] and d['adsp_sleep_resume_seen'] and
                                                       all(d['wifi'].values()))))
                if not collapse:result['status']='CYCLE_PASS_COLLAPSE_UNPROVEN'
                elif not driver_measured or not result.get('wifi_lan',{}).get('ping_ok') or not result.get('postwake_ui_ok'):
                    result['status']='CYCLE_PASS_POSTWAKE_UNPROVEN'
                else:result['status']='PASS'
            else:result['status']='FAIL'
    except (OSError,TimeoutError,RuntimeError,ValueError,subprocess.TimeoutExpired) as exc:
        result['error']=str(exc);result['status']='INCOMPLETE'
    finally:
        _write_report(a.out,result)
        print(f"{result['status']} ({a.out/'REPORT.md'})",flush=True)
    return 0 if result['status'] in ('SNAPSHOT','PASS','CYCLE_PASS_COLLAPSE_UNPROVEN','CYCLE_PASS_POSTWAKE_UNPROVEN') else 1


if __name__=='__main__':raise SystemExit(main())
