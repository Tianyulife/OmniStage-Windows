"""Local-only regression test for the x64 SPSC object writer."""
import ctypes as c, mmap, struct, uuid
import ost_ingress as src

name = 'Local\\OST.Audio.' + uuid.uuid4().hex
k = c.windll.kernel32
k.CreateEventW.restype = c.c_void_p
events = [k.CreateEventW(None, 0, 0, name + s) for s in ('.data', '.stop')]
assert all(events)
ring = mmap.mmap(-1, 9 << 20, tagname=name)
credits = []
src.start(name)
src.bind(None, lambda: credits.append(1))
pcm = struct.pack('<4f', -0., .5, -.25, 1.) * 120
for i in range(18):
    if i == 17:
        struct.pack_into('<I', ring, 64, 1)
    q = c.c_longlong()
    k.QueryPerformanceCounter(c.byref(q))
    msg = dict(kind='quantum',stream_id=1,frames=480,qpc=q.value,capture_qpc=q.value,
               quantum=i,start_frame=i*480,rows=[[1,2,1,7 if not i else 0,[1,2,3],.5,1,False]])
    src.message({'payload':msg}, pcm)
    assert not src.stopping()
    if i != 16:
        offset = 128 + (i if i < 16 else 0) * (3120+64*2048*4)
        assert struct.unpack_from('<Q',ring,offset+24)[0] == i
        assert struct.unpack_from('<4f',ring,offset+72) == (1,2,3,.5)
        assert ring[offset+3120:offset+3120+len(pcm)] == pcm
assert len(credits)==18 and src.stats()==dict(quanta=17,pcm_bytes=17*1920,local_drops=1)
print('PASS',src.stats())
src.close()
for h in events:
    k.CloseHandle(c.c_void_p(h))
