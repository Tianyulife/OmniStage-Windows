import struct
import unittest

from samsung_bed import append_bed
from spatial_sender import ObjectState
from ost_protocol import RecordCodec, QUANTUM
from l2_receiver import decode_record


class BedTests(unittest.TestCase):
    def test_mixed_roundtrip(self):
        xyz=[0.5, 0.25, -1.0]
        item=dict(stream_id='1', frames=480, start_frame=0, quantum=0,
            objects=[dict(source_host='4',source_id=1,type=1,flags=7,
            xyz_update=xyz,gain_update=0.75,call_gain=0.5,pcm_offset=0,
            pcm_bytes=1920,pcm_null=False)])
        original=struct.pack('<f',0.375)*480
        channels=[struct.pack('<f',i/16) for i in range(1,9)]
        data=append_bed(item,original,b''.join(channels)*480)
        meta=ObjectState().quantum(item,data)
        packet=RecordCodec(compress=False).encode(QUANTUM,0,meta,data)
        _,_,received,pcm=decode_record(0,packet)
        obj=received['objects']
        self.assertEqual([o['type'] for o in obj],[1,2,4,8,16,128,256,32,64])
        self.assertEqual(obj[0]['position'],xyz)
        self.assertEqual(obj[0]['effective_gain'],0.375)
        self.assertEqual(pcm,original+b''.join(x*480 for x in channels))
        self.assertEqual(len(set(o['object_id'] for o in obj)),9)
        for i,o in enumerate(obj):
            self.assertEqual(o['pcm_offset'],i*1920)

    def test_silence_and_bounds(self):
        item=dict(frames=480,objects=[])
        self.assertEqual(append_bed(item,b'',bytes(480*32)),b'')
        self.assertEqual(item['objects'],[])
        with self.assertRaises(ValueError):
            append_bed(item,b'',bytes(256))
        item['objects']=[{}]*64
        with self.assertRaises(ValueError):
            append_bed(item,b'',struct.pack('<f',1.)*3840)

class DefaultDeviceTests(unittest.TestCase):
    def test_layouts(self):
        from samsung_bed import layout
        for n, mask, types in [(1,4,(8,)), (2,3,(2,4)), (4,51,(2,4,128,256)),
                               (6,63,(2,4,8,16,128,256)), (6,0x60f,(2,4,8,16,32,64))]:
            self.assertEqual(layout(65534,n,48000,n*4,32,mask),types)
            item=dict(frames=2,objects=[])
            block=struct.pack('<'+'f'*n,*range(1,n+1))
            out=append_bed(item,b'',block*2,types)
            self.assertEqual([o['type'] for o in item['objects']],list(types))
            self.assertEqual(out,b''.join(struct.pack('<ff',i,i) for i in range(1,n+1)))
        with self.assertRaises(ValueError):
            layout(65534,2,44100,8,32,3)

    def test_changed_default_reopens_before_mute(self):
        from unittest.mock import patch
        from samsung_bed import DefaultBed
        bed=DefaultBed.__new__(DefaultBed)
        bed.endpoint='old'
        bed.check_at=0
        with patch('samsung_bed.default_output',return_value=('new','Speakers')), patch.object(bed,'reopen') as reopen, patch('samsung_bed.mute_output') as mute:
            self.assertIs(bed.refresh(),reopen.return_value)
            reopen.assert_called_once()
            mute.assert_not_called()

class SyncTests(unittest.TestCase):
    def setUp(self):
        from collections import Counter
        from samsung_bed import DefaultBed
        b=self.b=DefaultBed.__new__(DefaultBed)
        b.status=Counter(qpc_frequency=10000000)
        b.head=b.phase=b.stream=b.last_tick=None
        b.pending=bytearray()
        b.types=(2,4)
        b.stride=8
        b.read=lambda: None
        self.data=struct.pack('<ff',.5,.25)*480

    def test_time_correction(self):
        b=self.b
        b.push(self.data,100000,0)
        self.assertEqual(b.aligned(480,960),self.data)
        b.push(bytes(3840),200000,0)
        b.push(self.data,300000,0)
        self.assertEqual(b.aligned(480,1920),self.data)
        self.assertEqual(b.status['bed_drop_frames'],480)
        b.push(self.data,400000,0)
        self.assertIsNone(b.aligned(480,1920))
        self.assertEqual(b.aligned(480,2400),self.data)
        b.push(self.data,0,4)
        self.assertEqual(b.status['bed_bad_timestamps'],1)
        b.push(self.data,600000,1)
        self.assertEqual(b.status['bed_discontinuities'],1)
        self.assertEqual(len(b.pending),3840)

    def test_shared_mix_once(self):
        b=self.b
        def packet(stream,qpc):
            return dict(qpc=qpc,frames=480,stream_id=stream,objects=[{'type':1}])
        raw=bytes(1920)
        b.push(self.data,100000,0)
        self.assertEqual(len(b.merge(packet('a',200000),raw)),5760)
        b.push(self.data,200000,0)
        self.assertEqual(b.merge(packet('b',200001),raw),raw)
        self.assertEqual(len(b.merge(packet('a',300000),raw)),5760)
        self.assertEqual(b.status['bed_blocks'],4)
        b.merge(packet('b',700000),raw)
        self.assertEqual(b.stream,'b')
        b.retire('b')
        self.assertIsNone(b.stream)

    def test_retry_and_timeout(self):
        from unittest.mock import patch, Mock
        from samsung_bed import OutputManager
        s={}
        with patch('samsung_bed.time.monotonic',return_value=1) as clock, patch('samsung_bed.DefaultBed') as create:
            create.side_effect=[OSError('0x88890004'),Mock()]
            m=OutputManager(s)
            self.assertTrue(s['output_recovering'])
            self.assertEqual(m.merge({'objects':[{}]},b'pcm'),b'pcm')
            m.refresh()
            self.assertEqual(create.call_count,1)
            clock.return_value=2
            m.refresh()
            self.assertEqual(s['output_recoveries'],1)
            m.current.merge.side_effect=OSError('0x88890004')
            self.assertEqual(m.merge({'objects':[{}]},b'xyz'),b'xyz')
            clock.return_value=18
            create.side_effect=OSError('0x80070490')
            with self.assertRaises(RuntimeError):
                m.refresh()
