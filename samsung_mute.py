"""Windows multimedia render endpoint selected by Core Audio on the caller thread."""
import ctypes as c
from ctypes import wintypes as w
from inspect_audio_sessions import GUID, PropertyKey, PropVariant, call, release, ole, device_id

P = c.c_void_p


def default_output():
    enum, dev, store = P(), P(), P()
    try:
        ole.CoCreateInstance(c.byref(GUID('bcde0395-e52f-467c-8e3d-c4579291692e')), None, 23,
                             c.byref(GUID('a95664d2-9614-4f35-a746-de8db63617e6')), c.byref(enum))
        call(enum, 4, [c.c_int, c.c_int, P], 0, 1, c.byref(dev))  # eRender, eMultimedia
        endpoint = device_id(dev)
        name = endpoint
        value = PropVariant()
        try:
            call(dev, 4, [w.DWORD, P], 0, c.byref(store))
            key = PropertyKey(GUID('a45c254e-df1c-4efd-8020-67d146a850e0'), 14)
            call(store, 5, [P, P], c.byref(key), c.byref(value))
            if value.vt == 31:
                name = c.wstring_at(P.from_buffer(value, 8).value)
        except OSError:
            pass
        finally:
            ole.PropVariantClear(c.byref(value))
        return endpoint, name
    finally:
        for obj in store, dev, enum:
            release(obj)


def mute_output(dev):
    volume = P()
    try:
        call(dev, 3, [P, w.DWORD, P, P], c.byref(GUID('5cdf2c82-841e-4546-9722-0cf74078229a')),
             23, None, c.byref(volume))
        muted = w.BOOL()
        call(volume, 15, [P], c.byref(muted))
        if not muted.value:
            call(volume, 14, [w.BOOL, P], 1, None)
            call(volume, 15, [P], c.byref(muted))
        if not muted.value:
            raise RuntimeError('默认播放设备静音失败')
    finally:
        release(volume)
