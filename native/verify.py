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
with (folder/'native-wire.bin').open('rb') as f:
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
assert [x[0] for x in records.values()]==[HELLO,STREAM_EVENT,QUANTUM,QUANTUM,QUANTUM,STREAM_EVENT,END]
hello=records[0][2]
assert hello['protocol']=='OST/2' and hello['transport_protocol']=='OST-L2/1'
assert hello['sample_rate']==48000 and hello['compression']=='raw'
assert records[1][2]['event']=='begin' and records[5][2]['event']=='end'
h=hashlib.sha256()
for i in range(3):
    kind,seq,m,pcm=records[i+2]
    assert m['quantum']==i and m['start_frame']==i*480
    assert [o['type'] for o in m['objects']]==[1,2,4,8,16,128,256,32,64]
    o=m['objects'][0]
    assert o['position']==[-.25,.75,.5] and o['effective_gain']==.125 and o['end_after_block']==(i==2)
    assert len(pcm)==480*4*9
    assert struct.unpack_from('<480I',pcm)==(0x80000000,)+tuple(0x3b000000+n for n in range(1,480))
    for c in range(8):
        assert struct.unpack_from('<480I',pcm,(c+1)*1920)==tuple(0x3c000000+n*8+c for n in range(480))
    h.update(pcm)
end=records[6][2]
assert end['clean'] and end['quanta']==3 and end['pcm_bytes']==3*480*4*9 and end['pcm_sha256']==h.hexdigest()
report=dict(fragments=count,unique_records=len(records),pcm_bytes=end['pcm_bytes'],sha256=h.hexdigest(),passed=True)
(folder/'compat.json').write_text(json.dumps(report,indent=2))
print(report)
