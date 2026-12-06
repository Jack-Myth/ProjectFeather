local ffi = require("ffi")
local clock = dofile((arg[0]:match("^(.*[/\\])") or "") .. "clock.lua")
ffi.cdef[[
double MixStep(double, int32_t, float, uint32_t);
uint32_t TransformAndHash(uint8_t*, uint32_t, uint32_t);
int32_t AccumulateRecord(const char*, uint32_t*, double*);
typedef int32_t (*StepProc)(int32_t, int32_t);
int32_t RunCallbackLoop(StepProc, int32_t, int32_t);
]]
local lib = ffi.load("./ffi-bench-lib.dll")

local function report(name, seconds, result)
    local ms = seconds * 1000
    print(("%s %.9f %.0f"):format(name, ms, result))
end

local function batch()
    local acc = 0
    local start = clock()
    for i = 0, 65535 do acc = lib.MixStep(acc, i, 0.25, 255) end
    report("ffi_scalar_loop", clock() - start, acc)

    local buffer = ffi.new("uint8_t[65536]")
    local hash = 2166136261
    start = clock()
    for i = 1, 256 do hash = lib.TransformAndHash(buffer, 65536, hash) end
    report("ffi_buffer_ptr", clock() - start, hash)

    local count, total = ffi.new("uint32_t[1]"), ffi.new("double[1]")
    local sums, tags = 0, {"sensor:a", "telemetry/雪"}
    start = clock()
    for i = 0, 19999 do
        sums = sums + lib.AccumulateRecord(tags[i % 2 + 1], count, total)
    end
    report("ffi_byref_string", clock() - start, total[0] * 4 + sums + count[0])

    assert(count[0] == 20000 and sums == 24130000 and total[0] == 6032500, "record writeback")

    local cb = ffi.cast("StepProc", function(acc, i) return (acc * 3 + i) % 65521 end)
    start = clock()
    local result = lib.RunCallbackLoop(cb, 10000, 17)
    report("ffi_callback_loop", clock() - start, result)
    cb:free()
end

batch()
batch()
