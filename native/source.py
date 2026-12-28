"""Compatibility adapter for the project's existing game object source.
No network or endpoint loopback here. Only writes the local binary OST ring.
"""
import argparse
import os
import sys
from pathlib import Path
from types import SimpleNamespace


root = Path(__file__).resolve().parents[1]
if not getattr(sys, 'frozen', False):
    sys.path.insert(0, str(root))
import spatial_sender as legacy
import ost_ingress


class LocalSource:
    """Control only. The native receiver consumes all stream and audio messages."""
    def __init__(self, name):
        self.adapter=SimpleNamespace(interface={'mac':'local'},backend='OST C++ SPSC')
        ost_ingress.start(name)

    def accept(self, stop, path):
        self.stop_request=stop
        return self, ('local',0)

    def check(self):
        if ost_ingress.stopping():
            self.stop_request.set()

    def close(self):
        ost_ingress.close()

    def submit(self,kind,*args,**kwargs):
        if kind==legacy.QUANTUM:
            raise RuntimeError('Unexpected audio on the control path')

    def snapshot(self):
        return dict(ost_ingress.stats(),pcm_sha256='')

    heartbeat=snapshot

    def flush(self):
        pass


def main():
    arg=sys.argv[1]
    if not arg.startswith('Local\\OST.Audio.') or len(arg)!=48:raise ValueError('Missing native host')
    data=Path(os.environ['LOCALAPPDATA'])/'SpatialObjectSender'
    data.mkdir(exist_ok=True)
    with (data/'native-source.log').open('a',encoding='utf8') as log:
        sys.stdout=sys.stderr=log
        try:
            return legacy.run(argparse.Namespace(period_receiver=ost_ingress,server_factory=LocalSource,writer_factory=lambda link,*a,**kw:link,transport='l2',interface=arg,port=0,pid=None,bind='',duration=0,
                    status=str(data/'native-source.json'),sample_rate=48000,default_bed=False,self_test=False))
        finally:
            sys.stdout=sys.__stdout__
            sys.stderr=sys.__stderr__


if __name__=='__main__':
    raise SystemExit(0 if main() else 1)

