"""Run the real sender against an in-memory receiver. Retain counters only."""
from argparse import Namespace
from types import SimpleNamespace
from pathlib import Path
from unittest.mock import patch
from l2_receiver import decode_record
from ost_protocol import QUANTUM
from spatial_sender import run

class Local:
    def __init__(self, interface):
        self.adapter=SimpleNamespace(interface={'mac':'local'},backend='memory')
        self.nonzero=self.blocks=0
    def accept(self,*args): return self,('local',0)
    def close(self): pass
    def check(self): pass
    def snapshot(self): return dict(decoded_blocks=self.blocks,nonzero_blocks=self.nonzero)
    def send_record(self,packet,sequence,deadline):
        kind,_,meta,data=decode_record(sequence,packet)
        if kind==QUANTUM:
            for obj in meta['objects']:
                i=obj['pcm_offset']
                b=data[i:i+obj['pcm_bytes']]
                assert len(b)==4*meta['frames']
                self.blocks+=1
                self.nonzero+=b!=bytes(len(b))
        return 1,len(packet),True

if __name__=='__main__':
    report=Path(__file__).resolve().parent/'diagnostics'/'samsung-bed-test.json'
    with patch('spatial_sender.RawServer', Local):
        ok=run(Namespace(transport='l2',interface='memory',port=0,pid=None,bind='',duration=6,
            status=str(report),sample_rate=48000,default_bed=True,self_test=False))
    raise SystemExit(0 if ok else 1)
