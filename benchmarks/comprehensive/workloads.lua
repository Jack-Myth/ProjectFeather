local clock = dofile((arg[0]:match("^(.*[/\\])") or "") .. "clock.lua")
local band, bor, shl, shr
if jit then
    local bit = require("bit")
    band, bor, shl, shr = bit.band, bit.bor, bit.lshift, bit.rshift
else
    -- LuaJIT parses the same source file, so parse 5.4 operators in their own chunk.
    band, bor, shl, shr = assert(load([[
        return function(a,b) return a & b end, function(a,b) return a | b end,
               function(a,b) return a << b end, function(a,b) return a >> b end
    ]]))()
end

local function document()
    local rows = {}
    for i = 0, 899 do
        local active = i % 3 == 0 and "true" or "false"
        local extra = i % 2 == 0 and ',"retry":null' or ''
        local id = tostring(i)
        rows[#rows + 1] = '{"active":' .. active .. ',"delta":-' .. (i % 41) ..
            '.25,"device":"edge-' .. (i % 37) .. '","id":' .. id ..
            ',"meta":{"path":"C:\\\\logs\\\\edge","site":"north"},' ..
            '"note":"probe \\"' .. id .. '\\"\\nline\\tend"' .. extra ..
            ',"samples":[' .. id .. ',null,false,3.5],"tags":["ingest","temperature"]}'
    end
    return "[" .. table.concat(rows, ",") .. "]"
end

local function numbers(s)
    local bytes = {}
    for i = 1, #s do bytes[i] = s:byte(i) end
    return bytes
end

local function hash3(input, i)
    return band((input[i] * 31 + input[i + 1]) * 31 + input[i + 2], 4095)
end

-- Positions are one-based here. Wire distances and flags are identical.
local function compress(input)
    local head, previous, packed = {}, {}, {}
    for i = 0, 4095 do head[i], previous[i] = 0, 0 end
    local n, pos = #input, 1
    while pos <= n do
        local flag_index, flags = #packed + 1, 0
        packed[flag_index] = 0
        for b = 0, 7 do
            if pos > n then break end
            local len, distance = 0, 0
            if pos + 2 <= n then
                local candidate = head[hash3(input, pos)]
                local probes = 0
                while candidate > 0 and pos - candidate <= 4096 and probes < 32 do
                    local k = 0
                    while k < 18 and pos + k <= n and input[pos + k] == input[candidate + k] do
                        k = k + 1
                    end
                    if k > len then len, distance = k, pos - candidate end
                    if k == 18 then break end
                    candidate = previous[band(candidate, 4095)]
                    probes = probes + 1
                end
            end
            if len >= 3 then
                flags = bor(flags, shl(1, b))
                packed[#packed + 1] = band(distance - 1, 255)
                packed[#packed + 1] = bor(shl(shr(distance - 1, 8), 4), len - 3)
            else
                packed[#packed + 1] = input[pos]
                len = 1
            end
            for j = 1, len do
                if pos + 2 <= n then
                    local h = hash3(input, pos)
                    previous[band(pos, 4095)] = head[h]
                    head[h] = pos
                end
                pos = pos + 1
            end
        end
        packed[flag_index] = flags
    end
    return packed
end

local function decompress(packed)
    local output, p, n = {}, 1, #packed
    while p <= n do
        local flags = packed[p]
        p = p + 1
        for b = 0, 7 do
            if p > n then break end
            local low = packed[p]
            p = p + 1
            if band(flags, shl(1, b)) == 0 then
                output[#output + 1] = low
            else
                local high = packed[p]
                p = p + 1
                local from = #output - low - shl(shr(high, 4), 8)
                local len = 3 + band(high, 15)
                for j = 0, len - 1 do output[#output + 1] = output[from + j] end
            end
        end
    end
    return output
end

local function hash_bytes(bytes)
    local h = 1
    for i = 1, #bytes do h = (h * 131 + bytes[i]) % 2147483647 end
    return h
end

local function check_bytes(a, b)
    assert(#a == #b, "LZSS length")
    for i = 1, #a do assert(a[i] == b[i], "LZSS data") end
end

local null = {} -- nil would erase array slots and object values.
local object = {}
object.__index = object
function object:add(key, value)
    local p = self.first
    while p do
        assert(p.key ~= key, "duplicate key")
        p = p.next
    end
    local member = {key = key, value = value}
    if self.last then self.last.next = member else self.first = member end
    self.last = member
end

local reader = {}
reader.__index = reader
function reader:peek()
    return self.source:byte(self.pos) or -1
end
function reader:space()
    local c = self:peek()
    while c == 32 or c == 9 or c == 10 or c == 13 do
        self.pos = self.pos + 1
        c = self:peek()
    end
end
function reader:take(c)
    assert(self:peek() == c, "unexpected JSON token")
    self.pos = self.pos + 1
end
function reader:literal(token)
    assert(self.source:sub(self.pos, self.pos + #token - 1) == token, "invalid literal")
    self.pos = self.pos + #token
end
function reader:hex4()
    local n = 0
    for i = 1, 4 do
        local c = self:peek()
        if c >= 48 and c <= 57 then n = n * 16 + c - 48
        elseif c >= 65 and c <= 70 then n = n * 16 + c - 55
        elseif c >= 97 and c <= 102 then n = n * 16 + c - 87
        else error("invalid hex digit") end
        self.pos = self.pos + 1
    end
    return n
end
local function utf8(point)
    assert(point < 55296 or point > 57343, "invalid surrogate")
    if point < 128 then return string.char(point) end
    if point < 2048 then return string.char(192 + shr(point, 6), 128 + band(point, 63)) end
    if point < 65536 then
        return string.char(224 + shr(point, 12), 128 + band(shr(point, 6), 63), 128 + band(point, 63))
    end
    return string.char(240 + shr(point, 18), 128 + band(shr(point, 12), 63),
        128 + band(shr(point, 6), 63), 128 + band(point, 63))
end
function reader:escape()
    local c = self:peek()
    self.pos = self.pos + 1
    if c == 34 or c == 47 or c == 92 then return string.char(c) end
    if c == 98 then return "\b" end
    if c == 102 then return "\f" end
    if c == 110 then return "\n" end
    if c == 114 then return "\r" end
    if c == 116 then return "\t" end
    assert(c == 117, "invalid escape")
    local point = self:hex4()
    if point >= 55296 and point <= 56319 then
        self:literal("\\u")
        local low = self:hex4()
        assert(low >= 56320 and low <= 57343, "invalid surrogate pair")
        point = 65536 + (point - 55296) * 1024 + low - 56320
    end
    return utf8(point)
end
function reader:read_string()
    self:take(34)
    local start, value = self.pos, ""
    while true do
        local c = self:peek()
        assert(c >= 32, "invalid string")
        if c == 34 or c == 92 then
            value = value .. self.source:sub(start, self.pos - 1)
            self.pos = self.pos + 1
            if c == 34 then return value end
            value = value .. self:escape()
            start = self.pos
        else self.pos = self.pos + 1 end
    end
end
function reader:digits()
    local start, c = self.pos, self:peek()
    while c >= 48 and c <= 57 do
        self.pos = self.pos + 1
        c = self:peek()
    end
    assert(start ~= self.pos, "expected digit")
end
function reader:read_number()
    local start = self.pos
    if self:peek() == 45 then self.pos = self.pos + 1 end
    if self:peek() == 48 then self.pos = self.pos + 1 else self:digits() end
    if self:peek() == 46 then self.pos = self.pos + 1; self:digits() end
    local c = self:peek()
    if c == 101 or c == 69 then
        self.pos = self.pos + 1
        c = self:peek()
        if c == 43 or c == 45 then self.pos = self.pos + 1 end
        self:digits()
    end
    local n = assert(tonumber(self.source:sub(start, self.pos - 1)))
    assert(math.abs(n) < math.huge, "nonfinite number")
    return math.tointeger and (math.tointeger(n) or n) or n
end
function reader:value()
    self:space()
    local c = self:peek()
    if c == 34 then return self:read_string() end
    if c == 110 then self:literal("null"); return null end
    if c == 116 then self:literal("true"); return true end
    if c == 102 then self:literal("false"); return false end
    if c == 91 then
        self.pos = self.pos + 1
        local items = {}
        self:space()
        if self:peek() ~= 93 then
            while true do
                items[#items + 1] = self:value()
                self:space()
                if self:peek() ~= 44 then break end
                self.pos = self.pos + 1
            end
        end
        self:take(93)
        return items
    end
    if c == 123 then
        self.pos = self.pos + 1
        local obj = setmetatable({}, object)
        self:space()
        if self:peek() ~= 125 then
            while true do
                self:space()
                local key = self:read_string()
                self:space()
                self:take(58)
                obj:add(key, self:value())
                self:space()
                if self:peek() ~= 44 then break end
                self.pos = self.pos + 1
            end
        end
        self:take(125)
        return obj
    end
    return self:read_number()
end
local function parse(s)
    local r = setmetatable({source = s, pos = 1}, reader)
    local result = r:value()
    r:space()
    assert(r.pos == #s + 1, "trailing JSON")
    return result
end

local function quote(s)
    local result, start = '"', 1
    for i = 1, #s do
        local c = s:byte(i)
        if c < 32 or c == 34 or c == 92 then
            result = result .. s:sub(start, i - 1)
            if c == 34 then result = result .. '\\"'
            elseif c == 92 then result = result .. '\\\\'
            elseif c == 10 then result = result .. '\\n'
            elseif c == 9 then result = result .. '\\t'
            elseif c == 13 then result = result .. '\\r'
            elseif c == 8 then result = result .. '\\b'
            elseif c == 12 then result = result .. '\\f'
            else result = result .. ('\\u%04x'):format(c) end
            start = i + 1
        end
    end
    return result .. s:sub(start) .. '"'
end
local function write(value, parts)
    if value == null then parts[#parts + 1] = "null"
    elseif type(value) == "boolean" then parts[#parts + 1] = value and "true" or "false"
    elseif type(value) == "number" then parts[#parts + 1] = tostring(value)
    elseif type(value) == "string" then parts[#parts + 1] = quote(value)
    elseif getmetatable(value) ~= object then
        parts[#parts + 1] = "["
        for i = 1, #value do
            if i > 1 then parts[#parts + 1] = "," end
            write(value[i], parts)
        end
        parts[#parts + 1] = "]"
    else
        parts[#parts + 1] = "{"
        local member = value.first
        while member do
            parts[#parts + 1] = quote(member.key)
            parts[#parts + 1] = ":"
            write(member.value, parts)
            member = member.next
            if member then parts[#parts + 1] = "," end
        end
        parts[#parts + 1] = "}"
    end
end
local function stringify(value)
    local parts = {}
    write(value, parts)
    return table.concat(parts)
end
local function check_document(encoded, source)
    assert(encoded == source, "JSON canonical bytes differ")
    return hash_bytes(numbers(encoded))
end
local function report(name, dt, hash)
    print(("%s %.9f %.0f"):format(name, dt * 1000, hash))
end

if arg[1] == "steady-parse" or arg[1] == "steady-stringify" then
    local parsing = arg[1] == "steady-parse"
    local doc = document()
    local graph = parse(doc)
    local encoded = stringify(graph)
    assert(encoded == doc)
    local times = {}
    for i = 1, 24 do
        local start = clock()
        if parsing then graph = parse(doc) else encoded = stringify(graph) end
        times[i] = clock() - start
        if parsing then assert(#graph == 900) else assert(encoded == doc) end
    end
    if parsing then encoded = stringify(graph) end
    local checksum = check_document(encoded, doc)
    for i = 1, #times do report(parsing and "json_parse_script" or "json_stringify_script", times[i], checksum) end
    return
end

local probe = parse(' \r\n[{},[],"\\u96ea\\ud83d\\ude00",-1.25e2,true,false,null]\t')
assert(stringify(probe) == '[{},[],"雪😀",-125,true,false,null]', "JSON grammar")
local doc = document()
local corpus = numbers(doc:sub(1, 65536))
local reference = compress(corpus)
print(("fixture %d %d %d"):format(#doc, #corpus, #reference))
local graph = parse(doc)
local function timed(f, input)
    local start = clock()
    local result = f(input)
    local elapsed = clock() - start
    if jit then return result, elapsed end
    local count = 1
    while elapsed < 0.15 do
        result = f(input)
        count = count + 1
        elapsed = clock() - start
    end
    return result, elapsed / count
end
for batch = 1, 2 do
    local packed, dt = timed(compress, corpus)
    check_bytes(decompress(packed), corpus)
    report("lzss_compress", dt, hash_bytes(packed))

    local decoded, dt = timed(decompress, reference)
    check_bytes(decoded, corpus)
    report("lzss_decompress", dt, hash_bytes(decoded))

    local parsed, dt = timed(parse, doc)
    report("json_parse_script", dt, check_document(stringify(parsed), doc))

    local encoded, dt = timed(stringify, graph)
    report("json_stringify_script", dt, check_document(encoded, doc))
end
