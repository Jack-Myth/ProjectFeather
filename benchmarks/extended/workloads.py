from time import perf_counter


def fib(n):
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)


def fib_recursive():
    return fib(26)


def tak(x, y, z):
    if y < x:
        return tak(tak(x - 1, y, z), tak(y - 1, z, x), tak(z - 1, x, y))
    return z


def tak_workload():
    return tak(18, 12, 6)


class Node:
    __slots__ = ("left", "right", "val")


def build_tree(depth, val):
    node = Node()
    node.left = None
    node.right = None
    node.val = val
    if 0 < depth:
        node.left = build_tree(depth - 1, val * 2)
        node.right = build_tree(depth - 1, val * 2 + 1)
    return node


def tree_sum(node):
    if node.left is None:
        return node.val
    return node.val + tree_sum(node.left) + tree_sum(node.right)


def binary_trees():
    total = 0
    seed = 1
    while seed < 3:
        total = total + tree_sum(build_tree(12, seed))
        seed = seed + 1
    return total


class Body:
    __slots__ = ("x", "y", "z", "vx", "vy", "vz", "mass")


def make_body(x, y, z, vx, vy, vz, mass):
    b = Body()
    b.x = x
    b.y = y
    b.z = z
    b.vx = vx
    b.vy = vy
    b.vz = vz
    b.mass = mass
    return b


# Five Newton steps from 1 for the inner planets' range of separations.
def sqrt(x):
    r = 1.0
    i = 0
    while i < 5:
        r = 0.5 * (r + x / r)
        i = i + 1
    return r


# Round a signed coordinate to the nearest 1/100000 in offset integer units.
def quantize(x):
    return int((x + 4) * 100000 + 0.5)


def nbody():
    # Sun and four inner planets. AU, solar masses and G = 1.
    bodies = []
    bodies.append(make_body(0, 0, 0, 0, 0, 0, 1))
    bodies.append(make_body(0.39, 0, 0.01, 0, 1.60, 0.02, 0.000000166))
    bodies.append(make_body(0, 0.72, 0.02, -1.18, 0, 0.01, 0.00000245))
    bodies.append(make_body(-1, 0, 0, 0, -1, 0, 0.00000300))
    bodies.append(make_body(0, -1.52, 0.03, 0.81, 0, -0.01, 0.000000323))
    step = 0
    while step < 2000:
        i = 0
        while i < 5:
            a = bodies[i]
            j = i + 1
            while j < 5:
                b = bodies[j]
                dx = a.x - b.x
                dy = a.y - b.y
                dz = a.z - b.z
                d2 = dx * dx + dy * dy + dz * dz
                factor = 0.001 / (d2 * sqrt(d2))
                pull_a = b.mass * factor
                pull_b = a.mass * factor
                a.vx = a.vx - dx * pull_a
                b.vx = b.vx + dx * pull_b
                a.vy = a.vy - dy * pull_a
                b.vy = b.vy + dy * pull_b
                a.vz = a.vz - dz * pull_a
                b.vz = b.vz + dz * pull_b
                j = j + 1
            i = i + 1
        i = 0
        while i < 5:
            b = bodies[i]
            b.x = b.x + 0.001 * b.vx
            b.y = b.y + 0.001 * b.vy
            b.z = b.z + 0.001 * b.vz
            i = i + 1
        step = step + 1
    checksum = 0
    i = 0
    while i < 5:
        b = bodies[i]
        pos = quantize(b.x) + 3 * quantize(b.y) + 5 * quantize(b.z)
        vel = quantize(b.vx) + 7 * quantize(b.vy) + 11 * quantize(b.vz)
        checksum = checksum + (i + 1) * (pos + 13 * vel)
        i = i + 1
    return checksum


def sieve():
    prime = []
    i = 0
    while i < 50001:
        prime.append(True)
        i = i + 1
    p = 2
    while p * p < 50001:
        if prime[p]:
            multiple = p * p
            while multiple < 50001:
                prime[multiple] = False
                multiple = multiple + p
        p = p + 1
    total = 0
    i = 2
    while i < 50001:
        if prime[i]:
            total = total + i
        i = i + 1
    return total


class Shape:
    __slots__ = ("size",)

    def __init__(self):
        self.size = 1


class Circle(Shape):
    __slots__ = ()

    def advance(self):
        self.size += 1

    def score(self):
        return self.size * 2


class Rect(Shape):
    __slots__ = ()

    def advance(self):
        self.size += 2

    def score(self):
        return self.size * 3


class Triangle(Shape):
    __slots__ = ()

    def advance(self):
        self.size += 3

    def score(self):
        return self.size * 4


class Rhombus(Shape):
    __slots__ = ()

    def advance(self):
        self.size += 4

    def score(self):
        return self.size * 5


def poly_dispatch():
    items = []
    group = 0
    while group < 64:
        items.append(Circle())
        items.append(Rect())
        items.append(Triangle())
        items.append(Rhombus())
        group = group + 1
    total = 0
    frame = 0
    while frame < 128:
        i = 0
        while i < 256:
            shape = items[i]
            shape.advance()
            total = total + shape.score()
            i = i + 1
        frame = frame + 1
    return total


def string_dict():
    suffixes = []
    counts = {}
    hi = 0
    while hi < 16:
        a = "0123456789abcdef"[hi]
        lo = 0
        while lo < 16:
            suffix = a + "0123456789abcdef"[lo]
            suffixes.append(suffix)
            counts["k_" + suffix] = hi * 16 + lo
            lo = lo + 1
        hi = hi + 1
    total = 0
    index = 0
    op = 0
    while op < 16384:
        key = "k_" + suffixes[index]
        value = counts[key] + 1
        counts[key] = value
        total = total + value
        index = index + 73
        if 255 < index:
            index = index - 256
        op = op + 1
    return total


def measure(name, run):
    start = perf_counter()
    results = run(), run(), run(), run()
    elapsed = perf_counter() - start
    print(name, elapsed * 250, *results, sep="\n")


if __name__ == "__main__":
    for _ in range(4):
        measure("fib_recursive", fib_recursive)
        measure("tak", tak_workload)
        measure("binary_trees", binary_trees)
        measure("nbody", nbody)
        measure("sieve", sieve)
        measure("poly_dispatch", poly_dispatch)
        measure("string_dict", string_dict)
