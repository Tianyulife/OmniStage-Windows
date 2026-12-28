"""Offline tests for the sender's private metadata transport and backlog recovery."""
import json
from pathlib import Path
from argparse import Namespace
from unittest.mock import patch
import tempfile
import threading
import time
import unittest

from l2_receiver import decode_record
from ost_protocol import QUANTUM
from sender_latency import StatusWriter, LatencyStats
from spatial_sender import run, unpack_period
from verify_samsung_bed import Local


class PerformanceTests(unittest.TestCase):
    def test_summary_never_blocks_submitter(self):
        tid = threading.get_ident()
        gate = threading.Event()
        started = threading.Event()
        owners = []

        class Busy:
            def summary(self):
                owners.append(threading.get_ident())
                started.set()
                gate.wait(2)
                return {'done': True}

        with tempfile.TemporaryDirectory() as folder:
            p = Path(folder)/'status.json'
            worker = StatusWriter()
            try:
                worker.submit(p, {'state':'live'}, Busy())
                self.assertTrue(started.wait(1))
                worker.submit(p, {'state':'stopped'}, Busy())
            finally:
                gate.set()
                worker.close()
            self.assertNotIn(tid, owners)
            self.assertEqual(json.loads(p.read_text()), {'state':'stopped','latency_ms':{'done':True}})

    def test_compact_null_and_exact_float_bytes(self):
        first = ['1',1,2,0,None,None,1,False]
        silent = ['1',2,4,0,None,None,1,True]
        last = ['1',3,8,0,None,None,1,False]
        pcm = bytes.fromhex('00000080000000000100803f000000bf')
        m = dict(rows=[first,silent,last],frames=2)
        self.assertEqual(unpack_period(m,pcm),pcm[:8]+bytes(8)+pcm[8:])
        self.assertEqual([o['pcm_offset'] for o in m['objects']], [0,8,16])
        self.assertIs(unpack_period(dict(rows=[first,last],frames=2),pcm),pcm)
        with self.assertRaises(ValueError):
            unpack_period(dict(rows=[first],frames=2),b'')

    def test_2136ms_backlog(self):
        results=[]
        credits=[]
        first_pcm=bytes.fromhex('000000800000803f')*240
        class Memory(Local):
            def send_record(self,packet,sequence,deadline):
                kind,_,meta,data=decode_record(sequence,packet)
                if kind==QUANTUM:
                    results.append((meta,data))
                return 1,len(packet),True

        class Source:
            def __init__(self):
                self.exports_sync=self
                self.sent=False
            def on(self,name,callback): self.cb=callback
            def post(self,value): credits.append(value['count'])
            def stop(self): pass
            def emit(self,k,stamp,flags,only):
                item=dict(kind='quantum',stream_id='1',frames=480,start_frame=k*480,
                          quantum=k,qpc=str(stamp),capture_qpc=str(stamp),
                          rows=[['99',1,1,flags,[0,1,-1] if flags&4 else None,
                                0.25 if flags&2 else None,1,False]],state_only=only)
                self.cb({'type':'send','payload':item},None if only else first_pcm)
            def load(self):
                self.cb({'type':'send','payload':dict(kind='ready',qpc_frequency='1000000000',hooks=1)},None)
                start=time.perf_counter_ns()-2136000000
                for k in range(214):
                    self.emit(k,start+10000000*k,1 if k==0 else 6 if k==204 else 0,k>=64)
            def status(self):
                if not self.sent:
                    self.sent=True
                    self.emit(214,time.perf_counter_ns(),0,False)
                return dict(failure=None,inflight=0,active_passes=0)

        with tempfile.TemporaryDirectory() as folder:
            args=Namespace(transport='l2',interface='memory',port=0,pid=None,bind='',duration=.1,
                sample_rate=48000,status=str(Path(folder)/'status.json'),self_test=False)
            with patch('spatial_sender.RawServer',Memory), patch('spatial_sender.debug_privilege',return_value={'enabled':True}), patch('spatial_sender.targets',return_value=('test',[])), patch('spatial_sender.audio_pid',return_value=1), patch('spatial_sender.qpc_clock',return_value=int), patch('spatial_sender.AudioScheduling') as sched, patch('spatial_sender.frida.attach') as attach, patch('builtins.print'):
                sched.return_value.info={}
                attach.return_value.create_script.return_value=Source()
                self.assertTrue(run(args))
            report=json.loads(Path(args.status).read_text())
        self.assertEqual(report['ipc_skipped'],214)
        self.assertEqual(report['ipc_recoveries'],1)
        self.assertEqual(sum(credits),215)
        self.assertEqual(len(results),1)
        meta,data=results[0]
        self.assertEqual(data,first_pcm)
        self.assertEqual(meta['start_frame'],214*480)
        self.assertEqual(meta['objects'][0]['position'],[0,1,-1])
        self.assertEqual(meta['objects'][0]['effective_gain'],.25)
        self.assertNotIn('rows',meta)
        self.assertNotIn('state_only',meta)
