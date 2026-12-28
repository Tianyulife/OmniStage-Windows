from pathlib import Path
import sys, time, statistics, subprocess, ctypes as c, json, mmap, struct, uuid
root=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(root/'native'))
import ost_ingress as src
k=c.windll.kernel32
k.CreateEventW.restype=c.c_void_p
name='Local\\OST.Audio.'+uuid.uuid4().hex
events=[k.CreateEventW(None,0,0,name+s) for s in ('.data','.stop')]
assert all(events)
ring=mmap.mmap(-1,9<<20,tagname=name)
src.start(name)
src.bind(None,lambda:None)
clock=time.perf_counter_ns
q=c.c_longlong()
def test(n,decode):
    rows=[[1,i+1,1,6,[-.25,.75,.5],.5,1,False] for i in range(n)]
    pcm=struct.pack('<512f',*(j/512 for j in range(512)))*((n*480+511)//512)
    pcm=pcm[:n*1920]
    msg={'type':'send','payload':dict(kind='quantum',stream_id=1,frames=480,qpc=0,capture_qpc=0,quantum=0,start_frame=0,rows=rows)}
    times=[]
    for i in range(10500):
        k.QueryPerformanceCounter(c.byref(q))
        msg['payload'].update(qpc=q.value,capture_qpc=q.value,quantum=i,start_frame=i*480)
        if decode: raw=json.dumps(msg,separators=(',',':'))
        start=clock()
        work=json.loads(raw) if decode else msg
        src.message(work,pcm)
        del work
        end=clock()
        if i>=500: times.append(end-start)
        h=struct.unpack_from('<I',ring,0)[0]
        off=128+((h-1)&15)*527408
        assert struct.unpack_from('<Q',ring,off+24)[0]==i
        assert struct.unpack_from('<4f',ring,off+72+48*(n-1))==(-.25,.75,.5,.5)
        assert ring[off+3120:off+3120+len(pcm)]==pcm
        struct.pack_into('<I',ring,64,h)
    return times
def stats(v):
    v.sort()
    return dict(samples=len(v),**{key:round(value/1000,3) for key,value in dict(mean=statistics.mean(v),p50=v[len(v)//2],p95=v[int(.95*len(v))-1],p99=v[int(.99*len(v))-1],peak=v[-1]).items()})
out={}
for n in (12,28):
    out[n]={}
    for mode in ['cpp','python_decoded','python_json']:
        v=list(map(int,subprocess.check_output([str(root/'build/native/compare.exe'),str(n)]).splitlines())) if mode=='cpp' else test(n,mode=='python_json')
        out[n][mode]=stats(v)
        print(n,mode,out[n][mode],flush=True)
assert src.stats()['local_drops']==0
src.close()
(root/'diagnostics/compare/submit-us.json').write_text(json.dumps(out,indent=2))
