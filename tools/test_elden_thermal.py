# SPDX-License-Identifier: BSD-2-Clause-Patent
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from elden_thermal import cpu_samples, idle_samples, heat_samples, transitions, phase_delta


class ThermalTests(unittest.TestCase):
    def test_snapshot_and_transition(self):
        raw=(b'ELDEN-CPUGOV: query mode=3 cpu0=40.0C(max=78.1) cpu1=50.0C(max=91.9) gpu=48.0C(max=67.0) tier=0(t1=252,t2=53,t3=15) ncc0=2(748MHz/pk3532) ncc1=0(1017MHz/pk4320) rec=0x3f(p=81) wi=23346 sets=8067 busy=0 err=0\n'
             b'ELDEN-CPUGOV: heat policy=1 episodes=8 tier4=3 high_ms=1700 urgent=129 slack=444 wakes=94 busy_mask=0x3f\n'
             b'ELDEN-THERMAL: t=1200ms tier=2>3 cluster=1/3 cpu=700/830 gpu=550 sensor=2/6/3 opp=11/13 util=20/65 active=2/1 hints=1/1/0\n'
             b'ELDEN-PSCI-IDLE: cpu=7 wfi=10 c4=20(400ms) cl5=2(100ms) ss3=0(0ms) den=0 veto=0/0 err=0(rc=0 st=0x0)\n')
        cpu=cpu_samples(raw)[0];heat=heat_samples(raw)[0];idle=idle_samples(raw);t=transitions(raw)[0]
        self.assertEqual(cpu['t3plus'],15);self.assertEqual(cpu['cpu1_max_c'],91.9)
        self.assertEqual(heat['busy_mask'],0x3f);self.assertEqual(t['cpu1_deci'],830)
        self.assertEqual(idle['7']['c4_ms'],400)
        a={'time_s':0,'cpu':dict(cpu,t3plus=12),'heat':dict(heat,high_ms=1200),'idle':{'7':dict(idle['7'],c4_ms=100,cl5_ms=0)}}
        b={'time_s':2,'cpu':cpu,'heat':heat,'idle':idle}
        d=phase_delta(a,b,raw);self.assertEqual(d['counter_delta']['t3plus'],3);self.assertEqual(d['heat_delta']['high_ms'],500)
        self.assertEqual(d['c4_core_ms'],300);self.assertEqual(d['cl5_core_ms'],100)
        self.assertEqual(d['thermal_transitions'][0]['sensor1'],6)

    @unittest.skipUnless(shutil.which('cc'), 'native C compiler unavailable')
    def test_native_policy_header(self):
        # Test the exact portable policy added by the XNU patch, not a copy.
        patch=(Path(__file__).resolve().parents[1]/'xnu-patches/elden-24b156-r40-ui-power.patch').read_text()
        end=patch.split('+++ b/osfmk/arm64/elden/elden_ui_power_policy.h\n',1)[1]
        header='\n'.join(l[1:] for l in end.splitlines() if l.startswith('+'))+'\n'
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'policy.h').write_text(header)
            (p/'test.c').write_text('''#include "policy.h"
#include <assert.h>
int main(void) {
    assert(!elden_ui_interval_pressured(1000000,1020000,1160000,1140000,1020000));
    assert(elden_ui_interval_pressured(1000000,1120000,1160000,1170000,1120000));
    assert(elden_ui_interval_pressured(1000000,1020000,1160000,1030000,1020000));
    assert(elden_ui_interval_pressured(1000000,1160001,1160000,1200000,1160001));
    assert(elden_ui_interval_pressured(0,0,0,0,0));
    assert(elden_ui_cold_prime(true,0,9));
    assert(!elden_ui_cold_prime(true,2,6));
    assert(!elden_ui_cold_prime(true,3,4));
    assert(!elden_ui_cold_prime(false,0,0));
    assert(!elden_ui_c4_allowed(false,true,false,100000,19200));
    assert(!elden_ui_c4_allowed(true,true,true,100000,19200));
    assert(!elden_ui_c4_allowed(true,true,false,76799,19200));
    assert(elden_ui_c4_allowed(true,true,false,76800,19200));
    assert(elden_ui_c4_allowed(false,false,true,19200,19200));
    assert(!elden_ui_c4_allowed(true,false,false,19199,19200));
    return 0;
}
''')
            subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror',str(p/'test.c'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True)


if __name__=='__main__':unittest.main()
