-- PUC-Lua uses the CRT millisecond clock. Its caller batches timed operations.
if not jit then return os.clock end
local ffi = require("ffi")
ffi.cdef[[
int QueryPerformanceCounter(int64_t*);
int QueryPerformanceFrequency(int64_t*);
]]
local counter = ffi.new("int64_t[1]")
assert(ffi.C.QueryPerformanceFrequency(counter) ~= 0)
local frequency = tonumber(counter[0])
return function()
    assert(ffi.C.QueryPerformanceCounter(counter) ~= 0)
    return tonumber(counter[0]) / frequency
end
