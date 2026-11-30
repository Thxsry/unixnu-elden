import unittest

from elden_allocation_trace import parse


M = 1 << 20


def kernel(tid=1071, at=481545400, bytes_=192*M):
    return (f'ELDEN-A830-MEM-ALLOC: pid=67 tid={tid} at_us={at} bytes={bytes_} spans=49152 '
            'desc_us=315 prep_us=51907 scan_us=1800 finish_us=800 wc=0')


def client(kind='H', sample=1, tid=1071, start=481545376, took=55000, bytes_=177*M):
    return (f'ELDEN-GPU-CLIENT: backboardd: AL {kind} {sample:x} {tid:x} {start:x} '
            f'{took:x} {bytes_:x} 20 1')


class AllocationTraceTests(unittest.TestCase):
    def test_rounded_heap_same_thread_window(self):
        result=parse('\n'.join([kernel(),client()]))
        self.assertEqual(result['summary'],{'matched':1,'unmatched':0,'ambiguous':0})
        e=result['events'][0]
        self.assertEqual(e['bo']['prep_us'],51907)
        self.assertEqual(e['resource']['kind'],'automatic_heap')
        self.assertEqual(e['bo_minus_requested_bytes'],15*M)

    def test_cross_threads_and_partial_intervals_not_matched(self):
        # Separate thread or a call that ended while backing was still being prepared.
        result=parse('\n'.join([kernel(),client(tid=1),client(sample=2,took=52000)]))
        self.assertEqual(result['summary']['unmatched'],1)
        self.assertNotIn('resource',result['events'][0])

    def test_ambiguous_is_not_forced_to_heap(self):
        result=parse('\n'.join([kernel(),client(kind='H'),client(kind='T',sample=2)]))
        self.assertEqual(result['summary']['ambiguous'],1)
        self.assertNotIn('resource',result['events'][0])

    def test_texture_shape_and_repeat_samples(self):
        row=client(kind='T')
        ax='ELDEN-GPU-CLIENT: backboardd: AX 1 2 50 1000 800 1 1 4 2'
        result=parse('\n'.join([kernel(),row,ax,kernel(),row]))
        self.assertEqual(result['client_samples'],1)
        self.assertEqual(result['kernel_samples'],1)
        e=result['events'][0]
        self.assertEqual(e['resource']['shape']['width'],4096)
        self.assertEqual(e['resource']['byte_meaning'],'reported_texture_size')
        self.assertNotIn('bo_minus_requested_bytes',e)

    def test_legacy_192_mib_stays_unattributed(self):
        result=parse('ELDEN-A830-SLOW-MEM: alloc bytes=201326592 spans=49152 desc_ms=0 prep_ms=51 rest_ms=2\n')
        self.assertEqual(result['kernel_samples'],0)
        self.assertEqual(result['legacy_slow'][0]['bytes'],192*M)
        self.assertIn('do not identify',result['warning'])


if __name__=='__main__':
    unittest.main()
