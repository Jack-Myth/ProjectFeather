import ctypes
from time import perf_counter

lib = ctypes.CDLL("./ffi-bench-lib.dll")

lib.MixStep.argtypes = (ctypes.c_double, ctypes.c_int32, ctypes.c_float, ctypes.c_uint32)
lib.MixStep.restype = ctypes.c_double

lib.TransformAndHash.argtypes = (ctypes.POINTER(ctypes.c_uint8), ctypes.c_uint32, ctypes.c_uint32)
lib.TransformAndHash.restype = ctypes.c_uint32

lib.AccumulateRecord.argtypes = (ctypes.c_char_p, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_double))
lib.AccumulateRecord.restype = ctypes.c_int32

StepProc = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_int32, ctypes.c_int32)
lib.RunCallbackLoop.argtypes = (StepProc, ctypes.c_int32, ctypes.c_int32)
lib.RunCallbackLoop.restype = ctypes.c_int32


def report(name, seconds, result):
    print(f"{name} {seconds * 1000:.9f} {int(result)}")


def step(acc, i):
    return (acc * 3 + i) % 65521


def batch():
    acc = 0.0
    mix = lib.MixStep
    start = perf_counter()
    for i in range(65536):
        acc = mix(acc, i, 0.25, 255)
    report("ffi_scalar_loop", perf_counter() - start, acc)

    buf = (ctypes.c_uint8 * 65536)()
    h = 2166136261
    transform = lib.TransformAndHash
    start = perf_counter()
    for _ in range(256):
        h = transform(buf, 65536, h)
    report("ffi_buffer_ptr", perf_counter() - start, h)

    count = ctypes.c_uint32(0)
    total = ctypes.c_double(0.0)
    count_p = ctypes.byref(count)
    total_p = ctypes.byref(total)
    sums = 0
    tags = [b"sensor:a", "telemetry/雪".encode("utf-8")]
    accum = lib.AccumulateRecord
    start = perf_counter()
    for i in range(20000):
        sums += accum(tags[i & 1], count_p, total_p)
    report("ffi_byref_string", perf_counter() - start, total.value * 4 + sums + count.value)
    if count.value != 20000 or sums != 24130000 or total.value != 6032500.0:
        raise ValueError("record writeback")

    cb = StepProc(step)
    start = perf_counter()
    result = lib.RunCallbackLoop(cb, 10000, 17)
    report("ffi_callback_loop", perf_counter() - start, result)


if __name__ == "__main__":
    batch()
    batch()
