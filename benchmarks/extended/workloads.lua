local function fib(n)
    if n < 2 then
        return n
    end
    return fib(n - 1) + fib(n - 2)
end

local function fib_recursive()
    return fib(26)
end

local function tak(x, y, z)
    if y < x then
        return tak(tak(x - 1, y, z), tak(y - 1, z, x), tak(z - 1, x, y))
    end
    return z
end

local function tak_workload()
    return tak(18, 12, 6)
end

local Node = {}
Node.__index = Node

local function build_tree(depth, val)
    local node = setmetatable({}, Node)
    node.val = val
    if 0 < depth then
        node.left = build_tree(depth - 1, val * 2)
        node.right = build_tree(depth - 1, val * 2 + 1)
    end
    return node
end

local function tree_sum(node)
    if node.left == nil then
        return node.val
    end
    return node.val + tree_sum(node.left) + tree_sum(node.right)
end

local function binary_trees()
    local total = 0
    local seed = 1
    while seed < 3 do
        total = total + tree_sum(build_tree(12, seed))
        seed = seed + 1
    end
    return total
end

local Body = {}
Body.__index = Body

local function make_body(x, y, z, vx, vy, vz, mass)
    local b = setmetatable({}, Body)
    b.x = x
    b.y = y
    b.z = z
    b.vx = vx
    b.vy = vy
    b.vz = vz
    b.mass = mass
    return b
end

-- Five Newton steps from 1 for the inner planets' range of separations.
local function sqrt(x)
    local r = 1.0
    local i = 0
    while i < 5 do
        r = 0.5 * (r + x / r)
        i = i + 1
    end
    return r
end

-- Round a signed coordinate to the nearest 1/100000 in offset integer units.
local function quantize(x)
    return math.floor((x + 4) * 100000 + 0.5)
end

local function nbody()
    -- Sun and four inner planets. AU, solar masses and G = 1.
    local bodies = {}
    bodies[#bodies + 1] = make_body(0, 0, 0, 0, 0, 0, 1)
    bodies[#bodies + 1] = make_body(0.39, 0, 0.01, 0, 1.60, 0.02, 0.000000166)
    bodies[#bodies + 1] = make_body(0, 0.72, 0.02, -1.18, 0, 0.01, 0.00000245)
    bodies[#bodies + 1] = make_body(-1, 0, 0, 0, -1, 0, 0.00000300)
    bodies[#bodies + 1] = make_body(0, -1.52, 0.03, 0.81, 0, -0.01, 0.000000323)
    local step = 0
    while step < 2000 do
        local i = 1
        while i <= 5 do
            local a = bodies[i]
            local j = i + 1
            while j <= 5 do
                local b = bodies[j]
                local dx = a.x - b.x
                local dy = a.y - b.y
                local dz = a.z - b.z
                local d2 = dx * dx + dy * dy + dz * dz
                local factor = 0.001 / (d2 * sqrt(d2))
                local pull_a = b.mass * factor
                local pull_b = a.mass * factor
                a.vx = a.vx - dx * pull_a
                b.vx = b.vx + dx * pull_b
                a.vy = a.vy - dy * pull_a
                b.vy = b.vy + dy * pull_b
                a.vz = a.vz - dz * pull_a
                b.vz = b.vz + dz * pull_b
                j = j + 1
            end
            i = i + 1
        end
        i = 1
        while i <= 5 do
            local b = bodies[i]
            b.x = b.x + 0.001 * b.vx
            b.y = b.y + 0.001 * b.vy
            b.z = b.z + 0.001 * b.vz
            i = i + 1
        end
        step = step + 1
    end
    local checksum = 0
    local i = 1
    while i <= 5 do
        local b = bodies[i]
        local pos = quantize(b.x) + 3 * quantize(b.y) + 5 * quantize(b.z)
        local vel = quantize(b.vx) + 7 * quantize(b.vy) + 11 * quantize(b.vz)
        checksum = checksum + i * (pos + 13 * vel)
        i = i + 1
    end
    return checksum
end

local function sieve()
    local prime = {}
    local i = 0
    while i < 50001 do
        prime[i] = true
        i = i + 1
    end
    local p = 2
    while p * p < 50001 do
        if prime[p] then
            local multiple = p * p
            while multiple < 50001 do
                prime[multiple] = false
                multiple = multiple + p
            end
        end
        p = p + 1
    end
    local total = 0
    i = 2
    while i < 50001 do
        if prime[i] then
            total = total + i
        end
        i = i + 1
    end
    return total
end

local Shape = {size = 1}

local Circle = setmetatable({}, {__index = Shape})
Circle.__index = Circle

function Circle:advance()
    self.size = self.size + 1
end

function Circle:score()
    return self.size * 2
end

local Rect = setmetatable({}, {__index = Shape})
Rect.__index = Rect

function Rect:advance()
    self.size = self.size + 2
end

function Rect:score()
    return self.size * 3
end

local Triangle = setmetatable({}, {__index = Shape})
Triangle.__index = Triangle

function Triangle:advance()
    self.size = self.size + 3
end

function Triangle:score()
    return self.size * 4
end

local Rhombus = setmetatable({}, {__index = Shape})
Rhombus.__index = Rhombus

function Rhombus:advance()
    self.size = self.size + 4
end

function Rhombus:score()
    return self.size * 5
end

local function poly_dispatch()
    local items = {}
    local group = 0
    while group < 64 do
        items[#items + 1] = setmetatable({}, Circle)
        items[#items + 1] = setmetatable({}, Rect)
        items[#items + 1] = setmetatable({}, Triangle)
        items[#items + 1] = setmetatable({}, Rhombus)
        group = group + 1
    end
    local total = 0
    local frame = 0
    while frame < 128 do
        local i = 1
        while i <= 256 do
            local shape = items[i]
            shape:advance()
            total = total + shape:score()
            i = i + 1
        end
        frame = frame + 1
    end
    return total
end

local function string_dict()
    local suffixes = {}
    local counts = {}
    local hi = 0
    while hi < 16 do
        local a = string.sub("0123456789abcdef", hi + 1, hi + 1)
        local lo = 0
        while lo < 16 do
            local suffix = a .. string.sub("0123456789abcdef", lo + 1, lo + 1)
            suffixes[#suffixes + 1] = suffix
            counts["k_" .. suffix] = hi * 16 + lo
            lo = lo + 1
        end
        hi = hi + 1
    end
    local total = 0
    local index = 0
    local op = 0
    while op < 16384 do
        local key = "k_" .. suffixes[index + 1]
        local value = counts[key] + 1
        counts[key] = value
        total = total + value
        index = index + 73
        if 255 < index then
            index = index - 256
        end
        op = op + 1
    end
    return total
end

local function measure(name, run)
    local start = os.clock()
    local a, b, c, d = run(), run(), run(), run()
    local elapsed = os.clock() - start
    print(name)
    print(elapsed * 250)
    print(a)
    print(b)
    print(c)
    print(d)
end

for batch = 1, 4 do
    measure("fib_recursive", fib_recursive)
    measure("tak", tak_workload)
    measure("binary_trees", binary_trees)
    measure("nbody", nbody)
    measure("sieve", sieve)
    measure("poly_dispatch", poly_dispatch)
    measure("string_dict", string_dict)
end
