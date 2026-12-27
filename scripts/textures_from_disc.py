#!/usr/bin/env python3
"""Splashdown: Rides Gone Wild: writes every texture on your disc as a PNG, named as the native renderer names them (docs/texture_packs.md).

    python scripts/textures_from_disc.py DISC OUT [--only TEXT]

DISC: the disc image (.iso), or a folder with the disc's files. The result is the same as playing through the whole game with
PS2_TEXTURES_DUMP, without what the game makes itself while it runs. --only: only packs with TEXT in their name. Only Python's own library is needed.
_where.txt in OUT says in which files of the disc each texture is. _levels.txt: a texture that is far away the game gives to the graphics chip
in a smaller size, which has a name of its own; the list says which texture each of those is, so that the pack's picture serves it too.
"""
import argparse, collections, concurrent.futures, os, struct, sys, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_texture_pack import write_png

SECTOR, BLOCK, M64 = 2048, 0x6000, (1 << 64) - 1


class Image:
    """The files of an ISO 9660 image."""
    def __init__(self, path):
        self.f, self.files = open(path, 'rb'), {}
        self.f.seek(16 * SECTOR)
        head = self.f.read(SECTOR)
        if head[:6] != b'\x01CD001':
            sys.exit('not a disc image: ' + path)
        self.walk(*struct.unpack_from('<I4xI', head, 158), '')

    def walk(self, at, size, prefix):
        self.f.seek(at * SECTOR)
        d, o = self.f.read((size + SECTOR - 1) // SECTOR * SECTOR), 0
        while o < size:
            if not d[o]:
                o = (o // SECTOR + 1) * SECTOR
                continue
            start, length = struct.unpack_from('<I4xI', d, o + 2)
            name = d[o + 33:o + 33 + d[o + 32]]
            if name not in (b'\0', b'\1'):
                name = prefix + name.decode('ascii', 'replace').split(';')[0]
                if d[o + 25] & 2:
                    self.walk(start, length, name + '/')
                else:
                    self.files[name] = (start, length)
            o += d[o]

    def read(self, name):
        start, length = self.files[name]
        self.f.seek(start * SECTOR)
        return self.f.read(length)


class Folder:
    def __init__(self, path):
        self.files = {}
        for root, _, names in os.walk(path):
            for n in names:
                p = os.path.join(root, n)
                self.files[os.path.relpath(p, path).replace('\\', '/')] = p

    def read(self, name):
        with open(self.files[name], 'rb') as f:
            return f.read()


def members(d):
    """The files in a .RES pack: name, contents."""
    version, header, _, _, table = struct.unpack_from('<5I', d)
    if version != 3 or not table:
        return
    sizes = [c for c in struct.unpack_from('<%dH' % (table // 2), d, 0x14) if c]
    at = 8 + header
    count, length = struct.unpack_from('<2I', d, at)
    o, entries = at + 8, []
    for _ in range(count):
        n, = struct.unpack_from('<I', d, o)
        name = d[o + 4:o + 4 + n].decode('latin1')
        entries.append((name,) + struct.unpack_from('<2I', d, o + 4 + n))
        o += 12 + n
    places, p = [], at + 8 + length
    for c in sizes:
        places.append(p)
        p += c + 1
    for name, start, size in entries:
        if name.lower().endswith(('.pst', '.atm')):
            first = start // BLOCK
            yield name, b''.join(zlib.decompress(d[places[b]:places[b] + sizes[b]]) for b in range(first, first + (size + BLOCK - 1) // BLOCK))[:size]


def texture(d, o):
    """One texture at o: bits, its levels as (width, height, RGBA as the GS has it), the largest first; and where it ends."""
    version, _, form = struct.unpack_from('<HHI', d, o)
    if version != 2 or form not in (0x28, 0x2E):
        return None, len(d)
    bits = 8 if form == 0x28 else 4
    n, o = 1 << bits, o + 8
    palette = [d[o + 4 * i:o + 4 * i + 4] for i in range(n)]
    if bits == 8:
        palette = [palette[(i & ~0x18) | (i & 8) << 1 | (i & 16) >> 1] for i in range(256)]
    o += 4 * n
    levels, = struct.unpack_from('<I', d, o)
    o, all_of = o + 4, []
    for _ in range(levels):
        h, w, size, _ = struct.unpack_from('<4I', d, o)
        o += 16
        px = d[o:o + size]
        o += size
        if bits == 4:
            px = bytes(v for b in px for v in (b & 15, b >> 4))
        px, out = px[:w * h], bytearray(w * h * 4)
        for ch in range(4):
            out[ch::4] = px.translate(bytes(c[ch] for c in palette).ljust(256, b'\0'))
        if len(px) == w * h and w * h * 4 + 32 > 240:  # (the names are made for no less)
            all_of.append((w, h, bytes(out)))
    all_of.sort(key=lambda t: -t[0] * t[1])
    return (bits, all_of) if all_of else None, o


# ---- XXH3-64 (Yann Collet's xxHash) for more than 240 bytes, with its default secret
SECRET = bytes.fromhex(
    'b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671fcb79e64eccc0e578825ad07dccff7221b8084674f743248ee03590e6813a264c'
    '3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364'
    'eac5ac8334d3ebc3c581a0fffa1363eb170ddd51b7f0da49d316552629d4689e2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e')
P32 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D
P64 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9, 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5


def xxh3(data):
    n = len(data)
    assert n > 240
    acc = [P32[2], P64[0], P64[1], P64[2], P64[3], P32[1], P64[4], P32[0]]
    keys = [struct.unpack_from('<8Q', SECRET, s * 8) for s in range(16)]
    def stripe(at, key):
        for i, v in enumerate(struct.unpack_from('<8Q', data, at)):
            k = v ^ key[i]
            acc[i ^ 1] += v
            acc[i] += (k & 0xFFFFFFFF) * (k >> 32)
    blocks = (n - 1) // 1024
    last = struct.unpack_from('<8Q', SECRET, 128)
    for b in range(blocks):
        for s in range(16):
            stripe(b * 1024 + s * 64, keys[s])
        for i in range(8):
            v = acc[i] & M64
            acc[i] = ((v ^ v >> 47 ^ last[i]) * P32[0]) & M64
    for s in range((n - 1 - blocks * 1024) // 64):
        stripe(blocks * 1024 + s * 64, keys[s])
    stripe(n - 64, struct.unpack_from('<8Q', SECRET, 121))
    total = n * P64[0]
    mix = struct.unpack_from('<8Q', SECRET, 11)
    for i in range(0, 8, 2):
        v = ((acc[i] & M64) ^ mix[i]) * ((acc[i + 1] & M64) ^ mix[i + 1])
        total += (v & M64) ^ (v >> 64)
    total &= M64
    total = ((total ^ total >> 37) * 0x165667919E3779F9) & M64
    return total ^ total >> 32


def name_of(bits, w, h, px):
    code = xxh3(struct.pack('<8I', 0x31544453, w, h, 0x13 if bits == 8 else 0x14, 0, 0, 0, 0) + px)
    return '%016x_%dx%d_%dbit%s.png' % (code, w, h, bits, '_a255' if max(px[3::4]) > 0x80 else '')


def one_pack(job):
    disc, name, out = job
    source, found = (Folder if os.path.isdir(disc) else Image)(disc), []
    d = source.read(name)
    for member, data in members(d) if name.upper().endswith('.RES') else [(os.path.basename(name), d)]:
        o, frames = 0, 1
        if member.lower().endswith('.atm'):  # a texture that moves: its pictures one after the other
            frames, o = struct.unpack_from('<I', data, 4)[0], 12
        for k in range(frames):
            try:
                t, o = texture(data, o)
            except struct.error:
                t = None
            if not t:
                found.append((None, name, member, []))
                break
            bits, all_of = t
            w, h, px = all_of[0]
            file = name_of(bits, w, h, px)
            smaller = [name_of(bits, *t) for t in all_of[1:] if t[0] * h == t[1] * w]
            found.append((file, name, member + (' picture %d' % k if frames > 1 else ''), smaller))
            target = os.path.join(out, file)
            if not os.path.exists(target):
                rgba = bytearray(px)
                if '_a255' not in file:
                    rgba[3::4] = px[3::4].translate(bytes(min((v * 255 + 64) // 128, 255) for v in range(256)))
                try:
                    write_png(target, w, h, rgba, 4)
                except OSError:
                    if not os.path.exists(target):  # (another pack with the same texture was quicker)
                        raise
    return found


def step_back():
    """Lowest priority, for this process and those it starts: the computer stays free for other things."""
    if os.name == 'nt':
        import ctypes
        kernel = ctypes.WinDLL('kernel32')
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        kernel.SetPriorityClass(ctypes.c_void_p(kernel.GetCurrentProcess()), 0x40)
    else:
        os.nice(19)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('disc')
    p.add_argument('out')
    p.add_argument('--only', default='')
    p.add_argument('--jobs', type=int, default=min(4, os.cpu_count() or 1), help='how many processes work at once, 4; more is faster and makes the processor hotter')
    o = p.parse_args()
    step_back()
    os.makedirs(o.out, exist_ok=True)
    source = (Folder if os.path.isdir(o.disc) else Image)(o.disc)
    packs = [n for n in sorted(source.files) if n.upper().endswith(('.RES', '.PST', '.ATM')) and o.only.lower() in n.lower()]
    where, odd, levels = collections.defaultdict(list), [], collections.defaultdict(set)
    with concurrent.futures.ProcessPoolExecutor(o.jobs) as pool:
        for found in pool.map(one_pack, [(o.disc, n, o.out) for n in packs]):
            for file, pack, member, smaller in found:
                for s in smaller:
                    levels[s].add(file)
                where[file].append(pack + ': ' + member) if file else odd.append(pack + ': ' + member)
    with open(os.path.join(o.out, '_levels.txt'), 'w', encoding='utf-8') as f:
        for s, of in sorted(levels.items()):
            if len(of) == 1 and s not in where:  # (some small ones are the same for several textures: plain areas)
                f.write('%s %s\n' % (s[:-4], next(iter(of))[:-4]))
    with open(os.path.join(o.out, '_where.txt'), 'w', encoding='utf-8') as f:
        for file in sorted(where):
            f.write(file + '\n' + ''.join('    ' + w + '\n' for w in sorted(set(where[file]))))
        f.write('not read (too small, or another kind of file):\n' + ''.join('    ' + w + '\n' for w in sorted(set(odd))))
    print('%d textures from %d packs; %d files not read' % (len(where), len(packs), len(set(odd))))


if __name__ == '__main__':
    main()
