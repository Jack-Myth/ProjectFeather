import json
import math
import sys
from time import perf_counter


def document():
    rows = []
    for i in range(900):
        active = "true" if i % 3 == 0 else "false"
        extra = ',"retry":null' if i % 2 == 0 else ""
        sid = str(i)
        rows.append(
            '{"active":' + active + ',"delta":-' + str(i % 41) +
            '.25,"device":"edge-' + str(i % 37) + '","id":' + sid +
            ',"meta":{"path":"C:\\\\logs\\\\edge","site":"north"},' +
            '"note":"probe \\"' + sid + '\\"\\nline\\tend"' + extra +
            ',"samples":[' + sid + ',null,false,3.5],"tags":["ingest","temperature"]}'
        )
    return "[" + ",".join(rows) + "]"


def numbers(s):
    return list(s.encode("utf-8"))


def hash3(inp, i):
    return ((inp[i] * 31 + inp[i + 1]) * 31 + inp[i + 2]) & 4095


def compress(inp):
    head = [-1] * 4096
    previous = [-1] * 4096
    packed = []
    n = len(inp)
    pos = 0
    while pos < n:
        flag_index = len(packed)
        packed.append(0)
        flags = 0
        bit = 0
        while bit < 8 and pos < n:
            length = 0
            distance = 0
            if pos + 2 < n:
                candidate = head[hash3(inp, pos)]
                probes = 0
                while candidate >= 0 and pos - candidate <= 4096 and probes < 32:
                    k = 0
                    while k < 18 and pos + k < n and inp[pos + k] == inp[candidate + k]:
                        k += 1
                    if k > length:
                        length = k
                        distance = pos - candidate
                    if k == 18:
                        break
                    candidate = previous[candidate & 4095]
                    probes += 1
            if length >= 3:
                flags |= 1 << bit
                packed.append((distance - 1) & 255)
                packed.append((((distance - 1) >> 8) << 4) | (length - 3))
            else:
                packed.append(inp[pos])
                length = 1
            j = 0
            while j < length:
                if pos + 2 < n:
                    h = hash3(inp, pos)
                    previous[pos & 4095] = head[h]
                    head[h] = pos
                pos += 1
                j += 1
            bit += 1
        packed[flag_index] = flags
    return packed


def decompress(packed):
    output = []
    p = 0
    n = len(packed)
    while p < n:
        flags = packed[p]
        p += 1
        bit = 0
        while bit < 8 and p < n:
            low = packed[p]
            p += 1
            if (flags & (1 << bit)) == 0:
                output.append(low)
            else:
                high = packed[p]
                p += 1
                from_index = len(output) - (1 + low + ((high >> 4) << 8))
                length = 3 + (high & 15)
                for j in range(length):
                    output.append(output[from_index + j])
            bit += 1
    return output


def hash_bytes(data):
    h = 1
    for b in data:
        h = (h * 131 + b) % 2147483647
    return h


def check_bytes(a, b):
    if a != b:
        raise ValueError("LZSS mismatch")


class Member:
    __slots__ = ("key", "value", "next")

    def __init__(self, key, value):
        self.key = key
        self.value = value
        self.next = None


class JsonObject:
    __slots__ = ("first", "last")

    def __init__(self):
        self.first = None
        self.last = None

    def add(self, key, value):
        p = self.first
        while p is not None:
            if p.key == key:
                raise ValueError("duplicate key")
            p = p.next
        member = Member(key, value)
        if self.last is None:
            self.first = member
        else:
            self.last.next = member
        self.last = member


class Reader:
    __slots__ = ("source", "pos", "length")

    def __init__(self, s):
        self.source = s
        self.pos = 0
        self.length = len(s)

    def peek(self):
        if self.pos == self.length:
            return -1
        return ord(self.source[self.pos])

    def space(self):
        c = self.peek()
        while c == 32 or c == 9 or c == 10 or c == 13:
            self.pos += 1
            c = self.peek()

    def take(self, expected):
        if self.peek() != expected:
            raise ValueError("unexpected JSON token")
        self.pos += 1

    def literal(self, token):
        end = self.pos + len(token)
        if self.source[self.pos:end] != token:
            raise ValueError("invalid literal")
        self.pos = end

    def hex4(self):
        n = 0
        for _ in range(4):
            c = self.peek()
            if 48 <= c <= 57:
                n = n * 16 + c - 48
            elif 65 <= c <= 70:
                n = n * 16 + c - 55
            elif 97 <= c <= 102:
                n = n * 16 + c - 87
            else:
                raise ValueError("invalid hex digit")
            self.pos += 1
        return n

    def escape(self):
        c = self.peek()
        self.pos += 1
        if c == 34 or c == 47 or c == 92:
            return chr(c)
        if c == 98:
            return "\b"
        if c == 102:
            return "\f"
        if c == 110:
            return "\n"
        if c == 114:
            return "\r"
        if c == 116:
            return "\t"
        if c != 117:
            raise ValueError("invalid escape")
        point = self.hex4()
        if 55296 <= point <= 56319:
            self.literal("\\u")
            low = self.hex4()
            if low < 56320 or low > 57343:
                raise ValueError("invalid surrogate pair")
            point = 65536 + (point - 55296) * 1024 + low - 56320
        return chr(point)

    def read_string(self):
        self.take(34)
        start = self.pos
        value = ""
        while True:
            c = self.peek()
            if c < 32:
                raise ValueError("invalid string")
            if c == 34 or c == 92:
                value += self.source[start:self.pos]
                self.pos += 1
                if c == 34:
                    return value
                value += self.escape()
                start = self.pos
            else:
                self.pos += 1

    def digits(self):
        start = self.pos
        c = self.peek()
        while 48 <= c <= 57:
            self.pos += 1
            c = self.peek()
        if start == self.pos:
            raise ValueError("expected digit")

    def read_number(self):
        start = self.pos
        if self.peek() == 45:
            self.pos += 1
        if self.peek() == 48:
            self.pos += 1
        else:
            self.digits()
        is_float = False
        if self.peek() == 46:
            is_float = True
            self.pos += 1
            self.digits()
        c = self.peek()
        if c == 101 or c == 69:
            is_float = True
            self.pos += 1
            c = self.peek()
            if c == 43 or c == 45:
                self.pos += 1
            self.digits()
        text = self.source[start:self.pos]
        if is_float:
            n = float(text)
            if not math.isfinite(n):
                raise ValueError("nonfinite number")
            return int(n) if n.is_integer() else n
        return int(text)

    def value(self):
        self.space()
        c = self.peek()
        if c == 34:
            return self.read_string()
        if c == 110:
            self.literal("null")
            return None
        if c == 116:
            self.literal("true")
            return True
        if c == 102:
            self.literal("false")
            return False
        if c == 91:
            self.pos += 1
            items = []
            self.space()
            if self.peek() != 93:
                while True:
                    items.append(self.value())
                    self.space()
                    if self.peek() != 44:
                        break
                    self.pos += 1
            self.take(93)
            return items
        if c == 123:
            self.pos += 1
            obj = JsonObject()
            self.space()
            if self.peek() != 125:
                while True:
                    self.space()
                    key = self.read_string()
                    self.space()
                    self.take(58)
                    obj.add(key, self.value())
                    self.space()
                    if self.peek() != 44:
                        break
                    self.pos += 1
            self.take(125)
            return obj
        return self.read_number()


def parse(s):
    r = Reader(s)
    val = r.value()
    r.space()
    if r.pos != r.length:
        raise ValueError("trailing JSON")
    return val


HEX = "0123456789abcdef"


def quote(s):
    result = '"'
    start = 0
    for i, ch in enumerate(s):
        c = ord(ch)
        if c >= 32 and c != 34 and c != 92:
            continue
        result += s[start:i]
        if c == 34:
            result += '\\"'
        elif c == 92:
            result += "\\\\"
        elif c == 10:
            result += "\\n"
        elif c == 9:
            result += "\\t"
        elif c == 13:
            result += "\\r"
        elif c == 8:
            result += "\\b"
        elif c == 12:
            result += "\\f"
        else:
            result += "\\u00" + HEX[c >> 4] + HEX[c & 15]
        start = i + 1
    return result + s[start:] + '"'


def write(val, parts):
    if val is None:
        parts.append("null")
    elif isinstance(val, bool):
        parts.append("true" if val else "false")
    elif isinstance(val, (int, float)):
        parts.append(str(val))
    elif isinstance(val, str):
        parts.append(quote(val))
    elif isinstance(val, list):
        parts.append("[")
        for i, item in enumerate(val):
            if i > 0:
                parts.append(",")
            write(item, parts)
        parts.append("]")
    else:
        parts.append("{")
        m = val.first
        while m is not None:
            parts.append(quote(m.key))
            parts.append(":")
            write(m.value, parts)
            m = m.next
            if m is not None:
                parts.append(",")
        parts.append("}")


def stringify(val):
    parts = []
    write(val, parts)
    return "".join(parts)


def check_document(encoded, source):
    if encoded != source:
        raise ValueError("JSON canonical bytes differ")
    return hash_bytes(numbers(encoded))


def report(name, seconds, checksum):
    print(f"{name} {seconds * 1000:.9f} {checksum}")


if __name__ == "__main__":
    doc = document()
    if len(sys.argv) > 1 and sys.argv[1] == "native":
        graph = json.loads(doc)
        for _ in range(2):
            start = perf_counter()
            parsed = json.loads(doc)
            dt = perf_counter() - start
            report("json_native_parse", dt, check_document(json.dumps(parsed, separators=(",", ":")), doc))

            start = perf_counter()
            encoded = json.dumps(graph, separators=(",", ":"))
            dt = perf_counter() - start
            report("json_native_stringify", dt, check_document(encoded, doc))
    else:
        probe = parse(' \r\n[{},[],"\\u96ea\\ud83d\\ude00",-1.25e2,true,false,null]\t')
        if stringify(probe) != '[{},[],"雪😀",-125,true,false,null]':
            raise ValueError("JSON grammar")
        corpus = numbers(doc[:65536])
        reference = compress(corpus)
        print(f"fixture {len(doc.encode('utf-8'))} {len(corpus)} {len(reference)}")
        graph = parse(doc)
        for _ in range(2):
            start = perf_counter()
            packed = compress(corpus)
            dt = perf_counter() - start
            check_bytes(decompress(packed), corpus)
            report("lzss_compress", dt, hash_bytes(packed))

            start = perf_counter()
            decoded = decompress(reference)
            dt = perf_counter() - start
            check_bytes(decoded, corpus)
            report("lzss_decompress", dt, hash_bytes(decoded))

            start = perf_counter()
            parsed = parse(doc)
            dt = perf_counter() - start
            report("json_parse_script", dt, check_document(stringify(parsed), doc))

            start = perf_counter()
            encoded = stringify(graph)
            dt = perf_counter() - start
            report("json_stringify_script", dt, check_document(encoded, doc))
