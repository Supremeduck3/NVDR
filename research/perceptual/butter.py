# SPDX-License-Identifier: Apache-2.0
import ctypes, numpy as np
_L = ctypes.CDLL('libjxl.so.0.7')
class Fmt(ctypes.Structure):
    _fields_ = [('num_channels', ctypes.c_uint32), ('data_type', ctypes.c_int), ('endianness', ctypes.c_int), ('align', ctypes.c_size_t)]
_L.JxlButteraugliApiCreate.restype = ctypes.c_void_p
_L.JxlButteraugliApiCreate.argtypes = [ctypes.c_void_p]
_L.JxlButteraugliCompute.restype = ctypes.c_void_p
_L.JxlButteraugliCompute.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.POINTER(Fmt), ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(Fmt), ctypes.c_void_p, ctypes.c_size_t]
_L.JxlButteraugliResultGetDistance.restype = ctypes.c_float
_L.JxlButteraugliResultGetDistance.argtypes = [ctypes.c_void_p, ctypes.c_float]
_L.JxlButteraugliResultGetMaxDistance.restype = ctypes.c_float
_L.JxlButteraugliResultGetMaxDistance.argtypes = [ctypes.c_void_p]
_L.JxlButteraugliResultDestroy.argtypes = [ctypes.c_void_p]
_api = None
def butter(a, b):
    """a, b: HxWx3 uint8 sRGB. Returns (max distance, 3-norm)."""
    global _api
    if _api is None: _api = _L.JxlButteraugliApiCreate(None)
    h, w, _ = a.shape
    f = Fmt(3, 2, 0, 0)   # UINT8, native endian
    a = np.ascontiguousarray(a); b = np.ascontiguousarray(b)
    r = _L.JxlButteraugliCompute(_api, w, h, ctypes.byref(f), a.ctypes.data, a.nbytes, ctypes.byref(f), b.ctypes.data, b.nbytes)
    if not r: raise RuntimeError('butteraugli failed')
    m, p3 = _L.JxlButteraugliResultGetMaxDistance(r), _L.JxlButteraugliResultGetDistance(r, 3.0)
    _L.JxlButteraugliResultDestroy(r)
    return float(m), float(p3)
