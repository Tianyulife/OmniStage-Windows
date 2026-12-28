"""Read-only Core Audio endpoint/session/volume inventory, no game injection."""
import ctypes as c
from ctypes import wintypes as w
import json
import uuid
import time


class GUID(c.Structure):
    _fields_ = [('data', c.c_ubyte * 16)]
    def __init__(self, value):
        super().__init__()
        self.data[:] = uuid.UUID(value).bytes_le


class PropertyKey(c.Structure):
    _fields_ = [('guid', GUID), ('pid', w.DWORD)]


class PropVariant(c.Structure):
    _fields_ = [('vt', c.c_ushort), ('reserved', c.c_ushort * 3), ('data', c.c_ubyte * 16)]


ole = c.OleDLL('ole32')
ole.CoInitializeEx(None, 0)
ole.CoCreateInstance.argtypes = [c.POINTER(GUID), c.c_void_p, w.DWORD, c.POINTER(GUID), c.POINTER(c.c_void_p)]
ole.CoTaskMemFree.argtypes = [c.c_void_p]
ole.PropVariantClear.argtypes = [c.POINTER(PropVariant)]


def call(pointer, index, args, *values):
    table = c.cast(pointer, c.POINTER(c.POINTER(c.c_void_p))).contents
    result = c.WINFUNCTYPE(c.c_int32, c.c_void_p, *args)(table[index])(pointer, *values)
    if result < 0:
        raise OSError(hex(result & 0xffffffff))


def release(pointer):
    if pointer:
        table = c.cast(pointer, c.POINTER(c.POINTER(c.c_void_p))).contents
        c.WINFUNCTYPE(c.c_ulong, c.c_void_p)(table[2])(pointer)


def query(pointer, iid):
    result = c.c_void_p()
    call(pointer, 0, [c.POINTER(GUID), c.POINTER(c.c_void_p)], c.byref(GUID(iid)), c.byref(result))
    return result


def device_id(pointer):
    value = c.c_void_p()
    call(pointer, 5, [c.POINTER(c.c_void_p)], c.byref(value))
    try:
        return c.wstring_at(value)
    finally:
        ole.CoTaskMemFree(value)


def main():
    enumerator = c.c_void_p()
    result = ole.CoCreateInstance(c.byref(GUID('bcde0395-e52f-467c-8e3d-c4579291692e')), None, 23,
        c.byref(GUID('a95664d2-9614-4f35-a746-de8db63617e6')), c.byref(enumerator))
    if result < 0:
        raise OSError(hex(result & 0xffffffff))
    defaults = {}
    for role in range(3):
        device = c.c_void_p()
        call(enumerator, 4, [c.c_int, c.c_int, c.POINTER(c.c_void_p)], 0, role, c.byref(device))
        defaults[str(role)] = device_id(device)
        release(device)
    collection = c.c_void_p()
    call(enumerator, 3, [c.c_int, w.DWORD, c.POINTER(c.c_void_p)], 0, 1, c.byref(collection))
    count = w.UINT()
    call(collection, 3, [c.POINTER(w.UINT)], c.byref(count))
    endpoints = []
    for index in range(count.value):
        device, store, manager, sessions, meter = [c.c_void_p() for _ in range(5)]
        call(collection, 4, [w.UINT, c.POINTER(c.c_void_p)], index, c.byref(device))
        entry = dict(id=device_id(device), sessions=[])
        spatial = client = None
        try:
            spatial = c.c_void_p()
            call(device, 3, [c.POINTER(GUID), w.DWORD, c.c_void_p, c.POINTER(c.c_void_p)],
                 c.byref(GUID('bbf8e066-aaaa-49be-9a4d-fd2a858ea27f')), 1, None, c.byref(spatial))
            maximum, mask = c.c_uint32(), c.c_uint32()
            call(spatial, 5, [c.POINTER(c.c_uint32)], c.byref(maximum))
            call(spatial, 4, [c.POINTER(c.c_uint32)], c.byref(mask))
            entry.update(max_dynamic_objects=maximum.value, native_static_mask=hex(mask.value))
        except OSError as error:
            entry['spatial_error'] = str(error)
        finally:
            release(spatial)
        try:
            call(device, 4, [w.DWORD, c.POINTER(c.c_void_p)], 0, c.byref(store))
            key = PropertyKey(GUID('a45c254e-df1c-4efd-8020-67d146a850e0'), 14)
            variant = PropVariant()
            call(store, 5, [c.POINTER(PropertyKey), c.POINTER(PropVariant)], c.byref(key), c.byref(variant))
            if variant.vt == 31:
                entry['name'] = c.wstring_at(c.c_void_p.from_buffer(variant, 8).value)
            ole.PropVariantClear(c.byref(variant))
            call(device, 3, [c.POINTER(GUID), w.DWORD, c.c_void_p, c.POINTER(c.c_void_p)],
                 c.byref(GUID('77aa99a0-1bd6-484f-8bc7-2c654c9a9b6f')), 23, None, c.byref(manager))
            call(manager, 5, [c.POINTER(c.c_void_p)], c.byref(sessions))
            total = c.c_int()
            call(sessions, 3, [c.POINTER(c.c_int)], c.byref(total))
            for idx in range(total.value):
                session = c.c_void_p()
                extended = volume = None
                try:
                    call(sessions, 4, [c.c_int, c.POINTER(c.c_void_p)], idx, c.byref(session))
                    extended = query(session, 'bfb7ff88-7239-4fc9-8fa2-07c950be9c6d')
                    pid, state = w.DWORD(), c.c_int()
                    call(extended, 14, [c.POINTER(w.DWORD)], c.byref(pid))
                    call(session, 3, [c.POINTER(c.c_int)], c.byref(state))
                    value = dict(pid=pid.value, state=state.value)
                    volume = query(session, '87ce5498-68d6-44e5-9215-6da47ef883d8')
                    level, muted = c.c_float(), w.BOOL()
                    call(volume, 4, [c.POINTER(c.c_float)], c.byref(level))
                    call(volume, 6, [c.POINTER(w.BOOL)], c.byref(muted))
                    value.update(volume=level.value, muted=bool(muted.value))
                    session_meter = None
                    try:
                        session_meter = query(session, 'c02216f6-8c67-4b5b-9d00-d008e73e0064')
                        peak = c.c_float()
                        maximum = 0
                        for sample in range(10):
                            call(session_meter, 3, [c.POINTER(c.c_float)], c.byref(peak))
                            maximum = max(maximum, peak.value)
                            time.sleep(0.01)
                        value['peak'] = maximum
                    except OSError:
                        pass
                    finally:
                        release(session_meter)
                    entry['sessions'].append(value)
                except OSError as error:
                    entry['sessions'].append({'error': str(error)})
                finally:
                    release(volume); release(extended); release(session)
        except OSError as error:
            entry['error'] = str(error)
        finally:
            for pointer in (meter, sessions, manager, store, device):
                release(pointer)
        endpoints.append(entry)
    release(collection); release(enumerator)
    print(json.dumps(dict(defaults=defaults, endpoints=endpoints), ensure_ascii=True))


if __name__ == '__main__':
    main()
