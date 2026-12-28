"""Use the unchanged reference receiver to validate the native sender's synthetic frames."""
import hashlib, struct, sys, json
from pathlib import Path
root=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(root))
from l2_protocol import parse_frame,Reassembler,DATA
from l2_receiver import decode_record
from ost_protocol import HELLO,QUANTUM,END,STREAM_EVENT

folder=root/'diagnostics'/'native'
reader=Reassembler()
records={}
count=0
with (folder/'switch.bin').open('rb') as f:
    while header:=f.read(4):
        size,=struct.unpack('<I',header)
        frag=parse_frame(f.read(size))
        assert frag.kind==DATA
        count+=1
        result=reader.add(frag)
        if result is not None:
            rec=decode_record(frag.sequence,result)
            if frag.sequence in records:assert rec==records[frag.sequence]
            records[frag.sequence]=rec
opened=set()
ended=set()
seen={}
q=0
for kind,seq,j,pcm in records.values():
    if kind==STREAM_EVENT:
        s=j['stream_id']
        if j['event']=='begin':
            assert s not in opened and s not in ended and s not in seen
            opened.add(s)
        else:
            assert s in opened and s not in ended
            ended.add(s)
    if kind==QUANTUM:
        s=j['stream_id']
        assert s in opened and s not in ended
        n,f=seen.get(s,(0,0))
        assert (j['quantum'],j['start_frame'])==(n,f)
        seen[s]=(n+1,f+j['frames'])
        q+=1
assert q==400 and len(seen)==2 and opened==ended
print('PASS',q,'periods',seen)
print(json.loads((folder/'disconnect.jsonl').read_text().splitlines()[-1])['reason'])
