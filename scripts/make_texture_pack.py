#!/usr/bin/env python3
"""Makes a texture pack for the native renderer out of a dump of the game's textures (docs/texture_packs.md).

    python scripts/make_texture_pack.py DUMP PACK --upscaler PATH/realesrgan-ncnn-vulkan.exe
    python scripts/make_texture_pack.py DUMP PACK --plain        without an upscaler: a sharpened bicubic enlargement
    python scripts/make_texture_pack.py DUMP PACK --tint         a test: every texture marked, to see which ones are replaced

DUMP is what PS2_TEXTURES_DUMP wrote; several folders can be given with a ; between them. Only Python's own library is needed.
What is in PACK already stays as it is, so a second run only adds what is new (--again makes everything anew).

What it does for the upscaler: colour and alpha go in as two pictures; the colour of what cannot be seen is filled from its neighbours; a side
that tiles gets a border of the other side, any other a border of itself, so that no seams show; both are cut off afterwards. What the upscaler
smoothed away (grain) or changed (colours) is put back by half: the result, made small again, is close to the texture it came from. Small ones,
plain areas and gradients stay the game's own (left out of the pack). Whole-screen pictures become twice as large, everything else four times.
"""
import argparse, concurrent.futures, os, re, shutil, struct, subprocess, sys, tempfile, zlib

NAME = re.compile(r'^([0-9a-f]{16})_(\d+)x(\d+)(_.*)?\.png$', re.I)
BORDER = 16   # texels around a texture on its way through the upscaler
TIMES = 4

# What looking at the pictures decided for the USA release (SLUS-20686); everything else goes by the rules in kind().
# By the start of the texture's name: stays as it is, with the reason
LEAVE = {}
# By words in the names of the disc's files (_where.txt, scripts/textures_from_disc.py): flat drawings, for the model made for those
ART = re.compile(r'ui\\textures\\|fonts\\|logo|sign|banner|arrow|flag|poster|sponsor|billboard', re.I)
where = {}


def read_where(folders):
    """What the files on the disc are called that each texture comes from."""
    for folder in folders:
        name = ''
        if os.path.exists(os.path.join(folder, '_where.txt')):
            for line in open(os.path.join(folder, '_where.txt'), encoding='utf-8'):
                if line[0] != ' ':
                    name = line.strip()
                else:
                    where[name] = where.get(name, '') + line.strip().split(': ')[-1] + '\n'


# ---- PNG
def read_png(path):
    data = open(path, 'rb').read()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG file')
    at, packed, palette, clear = 8, [], b'', b''
    while at + 12 <= len(data):
        size, kind = struct.unpack('>I4s', data[at:at + 8])
        body = data[at + 8:at + 8 + size]
        if kind == b'IHDR':
            w, h, bits, colour, _, _, lace = struct.unpack('>IIBBBBB', body)
        elif kind == b'PLTE':
            palette = body
        elif kind == b'tRNS':
            clear = body
        elif kind == b'IDAT':
            packed.append(body)
        at += 12 + size
    if bits != 8 or lace:
        raise ValueError('not 8 bits a channel, or interlaced')
    n = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour]
    raw, row, rows, last = zlib.decompress(b''.join(packed)), w * n, [], bytes(w * n)
    for y in range(h):
        how = raw[y * (row + 1)]
        line = bytearray(raw[y * (row + 1) + 1:(y + 1) * (row + 1)])
        if how == 1:
            for x in range(n, row):
                line[x] = (line[x] + line[x - n]) & 255
        elif how == 2:
            line = bytearray([(a + b) & 255 for a, b in zip(line, last)])
        elif how == 3:
            for x in range(row):
                line[x] = (line[x] + (((line[x - n] if x >= n else 0) + last[x]) >> 1)) & 255
        elif how == 4:
            for x in range(n):
                line[x] = (line[x] + last[x]) & 255
            for x in range(n, row):
                a, b, c = line[x - n], last[x], last[x - n]
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - c - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        last = line
    flat = b''.join(rows)
    out = bytearray(b'\xff') * (w * h * 4)
    if colour == 3:
        for ch in range(3):
            out[ch::4] = flat.translate(bytes(palette[ch::3]).ljust(256, b'\0'))
        out[3::4] = flat.translate(bytes(clear).ljust(256, b'\xff'))
    else:
        for ch in range(3):
            out[ch::4] = flat[ch if n >= 3 else 0::n]
        if n in (2, 4):
            out[3::4] = flat[n - 1::n]
    return w, h, out


def write_png(path, w, h, pixels, n):
    raw = b''.join(b'\x02' + bytes(pixels[:w * n]) if y == 0 else b'\x02' + bytes(
        [(a - b) & 255 for a, b in zip(pixels[y * w * n:(y + 1) * w * n], pixels[(y - 1) * w * n:y * w * n])]) for y in range(h))
    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    part = "%s.%d.part" % (path, os.getpid())
    with open(part, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, {3: 2, 4: 6}[n], 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))
    os.replace(part, path)


# ---- what kind of texture is it?
def tiles(w, h, px, across):
    """Whether the first and the last column (or row) go together as well as neighbours do."""
    def line(k):
        return b''.join(bytes(px[(y * w + k) * 4:(y * w + k) * 4 + 4]) for y in range(h)) if across else bytes(px[k * w * 4:(k + 1) * w * 4])
    def apart(a, b):
        return sum(abs(p - q) for p, q in zip(a, b)) / len(a)
    size = w if across else h
    steps = sorted(apart(line(k), line(k + 1)) for k in range(0, size - 1, max(1, size // 24)))
    return apart(line(0), line(size - 1)) <= max(steps[len(steps) * 3 // 4] * 1.5, 3.0)


def cut_out(px):
    """Whether alpha hides anything. The game also draws textures without looking at their alpha, or takes it for a shine: then there is a real
    picture where alpha is 0, while under what is hidden there is one plain colour (or a few)."""
    under = {}
    for k in range(0, len(px), 4):
        if px[k + 3] == 0:
            c = (px[k] >> 4, px[k + 1] >> 4, px[k + 2] >> 4)
            under[c] = under.get(c, 0) + 1
    all_of = sum(under.values())
    return all_of > 0 and sum(sorted(under.values())[-3:]) > 0.85 * all_of


def kind(name, w, h, px, files=''):
    """'leave' with the reason, or the way it goes: 'photo', 'art'."""
    code = name[:16].lower()
    if code in LEAVE:
        return 'leave', LEAVE[code]
    if min(w, h) <= 16:
        return 'leave', 'too small'
    hides = cut_out(px)
    if hides and max(px[3::4]) == 0:
        return 'leave', 'nothing in it that can be seen'
    # detail: how far texels are from the mean of the ones beside them; a gradient or a plain area has next to none
    detail = most = 0
    for y in range(h):
        row = px[y * w * 4:(y + 1) * w * 4]
        for x in range(1, w - 1):
            i = x * 4
            for ch in range(4):
                if hides and ch < 3 and row[i + 3] == 0:
                    continue
                d = abs(2 * row[i + ch] - row[i + ch - 4] - row[i + ch + 4])
                detail += d
                most = max(most, d)
    if detail / (w * h) < 1.5 or most < 24:
        return 'leave', 'a plain area or a gradient'
    if ART.search(files):
        return 'art', ''
    return 'photo', ''


# ---- before and after the upscaler
def bordered(w, h, px, n, wrap_x, wrap_y):
    b, rows = BORDER, []
    def at(k, size, wrap):
        if wrap:
            return k % size
        return min(max(k, 0), size - 1)
    for y in range(-b, h + b):
        s = at(y, h, wrap_y) * w * n
        row = px[s:s + w * n]
        if wrap_x:
            long = bytes(row) * (2 * b // w + 3)
            shift = (-b) % w * n
            rows.append(long[shift:shift + (w + 2 * b) * n])
        else:
            rows.append(bytes(row[:n]) * b + bytes(row) + bytes(row[-n:]) * b)
    return w + 2 * b, h + 2 * b, b''.join(rows)


def filled(w, h, px):
    """The colours, with those of what cannot be seen taken from the nearest texels that can."""
    rgb, known = bytearray(w * h * 3), bytearray(w * h)
    for ch in range(3):
        rgb[ch::3] = px[ch::4]
    if not cut_out(px):
        return rgb
    for k in range(w * h):
        if px[k * 4 + 3]:
            known[k] = 1
    if not any(known) or all(known):
        return rgb
    edge = [k for k in range(w * h) if known[k]]
    while edge:
        new = {}
        for k in edge:
            x, y = k % w, k // w
            for nx, ny in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)):
                m = (ny % h) * w + nx % w
                if not known[m]:
                    new.setdefault(m, []).append(k)
        for m, sources in new.items():
            for ch in range(3):
                rgb[m * 3 + ch] = sum(rgb[s * 3 + ch] for s in sources) // len(sources)
        for m in new:
            known[m] = 1
        edge = list(new)
    return rgb


def is_hard(alpha):
    """A cut-out: nearly all of it is either there or not."""
    top = max(alpha)
    return min(alpha) < 12 < top and sum(1 for v in alpha if v < 12 or v > top - 12) > 0.9 * len(alpha)


def halved(w, h, px, n):
    out = bytearray(w * h // 4 * n)
    for y in range(0, h, 2):
        a, b = px[y * w * n:(y + 1) * w * n], px[(y + 1) * w * n:(y + 2) * w * n]
        row = bytearray(w // 2 * n)
        for ch in range(n):
            row[ch::n] = bytes([(p + q + r + s + 2) >> 2 for p, q, r, s in zip(a[ch::2 * n], a[ch + n::2 * n], b[ch::2 * n], b[ch + n::2 * n])])
        out[y // 2 * (w // 2) * n:(y // 2 + 1) * (w // 2) * n] = row
    return w // 2, h // 2, out


def between(row, s, wrap):
    """A row of numbers s times as long, straight lines between them."""
    n, out = len(row), [0.0] * (len(row) * s)
    for k in range(s):
        t = (k + 0.5) / s - 0.5
        if t < 0:
            other, f = (row[-1:] if wrap else row[:1]) + row[:-1], -t
        else:
            other, f = row[1:] + (row[:1] if wrap else row[-1:]), t
        out[k::s] = [a + (b - a) * f for a, b in zip(row, other)]
    return out


def put_back(w, h, small, big, wrap_x, wrap_y, part):
    """What `big` (s times as large) has lost of `small` goes back into it. Both one channel."""
    s, rows = TIMES, []
    for y in range(h):
        sums = [0] * w
        for k in range(s):
            line = big[(y * s + k) * w * s:(y * s + k + 1) * w * s]
            for j in range(s):
                sums = [a + b for a, b in zip(sums, line[j::s])]
        rows.append(between([part * (a - b / (s * s)) for a, b in zip(small[y * w:(y + 1) * w], sums)], s, wrap_x))
    out = bytearray(len(big))
    for y in range(h * s):
        c = (y + 0.5) / s - 0.5
        i = int(c // 1)
        f = c - i
        a, b = ((i % h), (i + 1) % h) if wrap_y else (max(i, 0), min(i + 1, h - 1))
        at = y * w * s
        out[at:at + w * s] = bytes([0 if v < 0 else 255 if v > 255 else int(v) for v in
                                    [0.5 + o + p + (q - p) * f for o, p, q in zip(big[at:at + w * s], rows[a], rows[b])]])
    return out


def within(w, h, small, big, wrap_x, wrap_y):
    """`big` with nothing darker or brighter than the texels around the place in `small` (flat drawings: no specks and no halos)."""
    def around(rows, pick):
        across = []
        for r in rows:
            a, b = (r[-1:] + r[:-1], r[1:] + r[:1]) if wrap_x else (r[:1] + r[:-1], r[1:] + r[-1:])
            across.append(bytes(map(pick, a, r, b)))
        up = across[-1:] + across[:-1] if wrap_y else across[:1] + across[:-1]
        down = across[1:] + across[:1] if wrap_y else across[1:] + across[-1:]
        return [bytes(map(pick, a, r, b)) for a, r, b in zip(up, across, down)]
    rows = [bytes(small[y * w:(y + 1) * w]) for y in range(h)]
    low, high, out, wide = around(rows, min), around(rows, max), bytearray(len(big)), w * TIMES
    for y in range(h):
        lo, hi = (bytes(v for v in r for _ in range(TIMES)) for r in (low[y], high[y]))
        for at in range(y * TIMES * wide, (y + 1) * TIMES * wide, wide):
            out[at:at + wide] = bytes(map(min, map(max, big[at:at + wide], lo), hi))
    return out


def prepare(job):
    source, name, work, files = job
    w, h, px = read_png(source)
    way, why = kind(name, w, h, px, files)
    if way == 'leave':
        return name, way, why, w, h, False
    wrap_x, wrap_y = tiles(w, h, px, True), tiles(w, h, px, False)
    bw, bh, rgb = bordered(w, h, filled(w, h, px), 3, wrap_x, wrap_y)
    write_png(os.path.join(work, way, name), bw, bh, rgb, 3)
    alpha = px[3::4]
    has_alpha = min(alpha) != 255
    if has_alpha and is_hard(alpha):  # (a soft one, of a glow or of smoke, would get edges: it is enlarged plainly)
        grey = bytearray(w * h * 3)
        for ch in range(3):
            grey[ch::3] = alpha
        bw, bh, grey = bordered(w, h, grey, 3, wrap_x, wrap_y)
        write_png(os.path.join(work, 'alpha', name), bw, bh, grey, 3)
    return name, way, ('tiles across ' if wrap_x else '') + ('tiles down' if wrap_y else ''), w, h, has_alpha


def cut(path, w, h):
    bw, bh, px = read_png(path)
    s, b = TIMES, BORDER * TIMES
    if bw != (w + 2 * BORDER) * s:
        raise ValueError('the upscaler gave another size than %d times' % s)
    return b''.join(bytes(px[((y + b) * bw + b) * 4:((y + b) * bw + b + w * s) * 4]) for y in range(h * s))


def finish(job):
    source, name, way, work, pack, w, h, has_alpha = job
    out = bytearray(cut(os.path.join(work, way + '-big', name), w, h))
    _, _, px = read_png(source)
    wrap_x, wrap_y = tiles(w, h, px, True), tiles(w, h, px, False)
    rgb = filled(w, h, px)
    for ch in range(3):
        out[ch::4] = put_back(w, h, rgb[ch::3], out[ch::4], wrap_x, wrap_y, 0.5)
        if way == 'art':
            out[ch::4] = within(w, h, rgb[ch::3], out[ch::4], wrap_x, wrap_y)
    big_w, big_h = w * TIMES, h * TIMES
    if not has_alpha:
        out[3::4] = b'\xff' * (len(out) // 4)
        rgb = bytearray(len(out) // 4 * 3)
        for ch in range(3):
            rgb[ch::3] = out[ch::4]
        if w * h > 65536:
            big_w, big_h, rgb = halved(big_w, big_h, rgb, 3)
        write_png(os.path.join(pack, name), big_w, big_h, rgb, 3)
        return name
    alpha = px[3::4]
    big = os.path.join(work, 'alpha-big', name)
    if os.path.exists(big):
        a = cut(big, w, h)[1::4]
        # what is only there or not there keeps a hard edge, two pixels wide
        top, steep = max(alpha), 2.0
        a = a.translate(bytes(min(max(int((v - top / 2) * steep + top / 2 + 0.5), 0), top) for v in range(256)))
    else:
        a = put_back(w, h, alpha, bytes(len(out) // 4), wrap_x, wrap_y, 1.0)
    out[3::4] = a
    if w * h > 65536:
        big_w, big_h, out = halved(big_w, big_h, out, 4)
    write_png(os.path.join(pack, name), big_w, big_h, out, 4)
    return name


# ---- without an upscaler
def enlarged(job):
    source, name, pack, tint = job
    w, h, px = read_png(source)
    if tint:
        shade = zlib.crc32(name.encode())
        colour = [(shade >> 0 & 1) * 255, (shade >> 1 & 1) * 255, 255 if not shade & 3 else (shade >> 2 & 1) * 255]
        for y in range(h):
            for x in range(w):
                mark = x < max(1, w // 16) or y < max(1, h // 16)
                for ch in range(3):
                    i = (y * w + x) * 4 + ch
                    px[i] = colour[ch] if mark else (px[i] + colour[ch]) // 2
        write_png(os.path.join(pack, name), w, h, px, 4)
        return name
    way, _ = kind(name, w, h, px)
    if way == 'leave':
        return None
    wrap_x, wrap_y = tiles(w, h, px, True), tiles(w, h, px, False)
    rgb = filled(w, h, px)
    full = bytearray(px)
    for ch in range(3):
        full[ch::4] = rgb[ch::3]
    s = TIMES
    def weights(t):  # Catmull and Rom's cubic, a little sharper
        a = -0.75
        near = lambda d: (a + 2) * d ** 3 - (a + 3) * d ** 2 + 1
        far = lambda d: a * d ** 3 - 5 * a * d ** 2 + 8 * a * d - 4 * a
        return far(1 + t), near(t), near(1 - t), far(2 - t)
    def along(size, wrap):
        for k in range(size * s):
            c = (k + 0.5) / s - 0.5
            i = int(c // 1)
            yield weights(c - i), [(j % size if wrap else min(max(j, 0), size - 1)) for j in range(i - 1, i + 3)]
    lines = []
    for y in range(h):
        row = full[y * w * 4:(y + 1) * w * 4]
        line = [0.0] * (w * s * 4)
        for k, (f, j) in enumerate(along(w, wrap_x)):
            for ch in range(4):
                line[k * 4 + ch] = f[0] * row[j[0] * 4 + ch] + f[1] * row[j[1] * 4 + ch] + f[2] * row[j[2] * 4 + ch] + f[3] * row[j[3] * 4 + ch]
        lines.append(line)
    out = bytearray()
    for f, j in along(h, wrap_y):
        out += bytes([0 if v < 0 else 255 if v > 255 else int(v + 0.5) for v in
                      [f[0] * a + f[1] * b + f[2] * c + f[3] * d for a, b, c, d in zip(lines[j[0]], lines[j[1]], lines[j[2]], lines[j[3]])]])
    write_png(os.path.join(pack, name), w * s, h * s, out, 4)
    return name


def step_back():
    """Lowest priority, for this process and those it starts: the computer stays free for other things."""
    if os.name == 'nt':
        import ctypes
        kernel = ctypes.WinDLL('kernel32')
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        kernel.SetPriorityClass(ctypes.c_void_p(kernel.GetCurrentProcess()), 0x40)
    else:
        os.nice(19)


def keep_notes(pack, looked):
    """_pack.txt: what was done with each texture, one line for each."""
    path, notes = os.path.join(pack, '_pack.txt'), {}
    if os.path.exists(path):
        notes = dict(line.rstrip('\n').split(': ', 1) for line in open(path, encoding='utf-8') if ': ' in line)
    for name, way, why, *_ in looked:
        notes[name] = way + (', ' + why.strip() if why else '')
    with open(path, 'w', encoding='utf-8') as f:
        f.writelines('%s: %s\n' % n for n in sorted(notes.items()))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('dump')
    p.add_argument('pack')
    p.add_argument('--upscaler', help='the program realesrgan-ncnn-vulkan')
    p.add_argument('--photo-model', default='realesrgan-x4plus')
    p.add_argument('--art-model', default='realesrgan-x4plus-anime')
    p.add_argument('--plain', action='store_true')
    p.add_argument('--tint', action='store_true')
    p.add_argument('--again', action='store_true')
    p.add_argument('--jobs', type=int, default=min(4, os.cpu_count() or 1), help='how many processes work at once, 4; more is faster and makes the processor hotter')
    o = p.parse_args()
    step_back()
    if not (o.upscaler or o.plain or o.tint):
        p.error('give --upscaler, --plain or --tint')
    found = {}
    for folder in o.dump.split(';'):
        for root, _, files in os.walk(folder):
            for f in sorted(files):
                if NAME.match(f):
                    found.setdefault(f, os.path.join(root, f))
    read_where(o.dump.split(';'))
    os.makedirs(o.pack, exist_ok=True)
    todo = {n: s for n, s in sorted(found.items()) if o.again or not os.path.exists(os.path.join(o.pack, n))}
    print('%d textures in the dump, %d to look at' % (len(found), len(todo)), flush=True)
    make(o, todo)
    # the list of the smaller sizes the game uses far away (textures_from_disc.py), for what is in the pack
    lines = set()
    for folder in o.dump.split(';') + [o.pack]:
        if os.path.exists(os.path.join(folder, '_levels.txt')):
            lines.update(open(os.path.join(folder, '_levels.txt'), encoding='utf-8').read().split('\n'))
    there = {f[:-4] for f in os.listdir(o.pack) if NAME.match(f)}
    lines = sorted(l for l in lines if len(l.split()) == 2 and l.split()[1] in there and l.split()[0] not in there)
    if lines:
        with open(os.path.join(o.pack, '_levels.txt'), 'w', encoding='utf-8') as f:
            f.write('\n'.join(lines) + '\n')


def make(o, todo):
    with concurrent.futures.ProcessPoolExecutor(o.jobs) as pool:
        if o.plain or o.tint:
            made = [n for n in pool.map(enlarged, [(s, n, o.pack, o.tint) for n, s in todo.items()]) if n]
            print('%d written to the pack' % len(made))
            return
        work = tempfile.mkdtemp(prefix='texture-pack-', dir=o.pack)  # on the drive with the room
        work_name = os.path.basename(work)
        try:
            for d in ('photo', 'art', 'alpha'):
                os.makedirs(os.path.join(work, d))
                os.makedirs(os.path.join(work, d + '-big'))
            looked = list(pool.map(prepare, [(s, n, work, where.get(n, '')) for n, s in todo.items()]))
            keep_notes(o.pack, looked)
            for d, model in (('photo', o.photo_model), ('art', o.art_model), ('alpha', o.art_model)):
                if os.listdir(os.path.join(work, d)):
                    print('%s: %d with %s' % (d, len(os.listdir(os.path.join(work, d))), model), flush=True)
                    r = subprocess.run([o.upscaler, '-i', os.path.join(work, d), '-o', os.path.join(work, d + '-big'), '-n', model, '-s', str(TIMES), '-f', 'png'],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                    if r.returncode:
                        sys.exit('the upscaler failed: ' + r.stderr.decode(errors='replace')[-400:])
            jobs = [(todo[n], n, way, work, o.pack, w, h, alpha) for n, way, _, w, h, alpha in looked if way != 'leave']
            made = list(pool.map(finish, jobs))
            print('%d written to the pack, %d left as they are' % (len(made), len(looked) - len(made)))
        finally:
            if work_name.startswith('texture-pack-'):
                shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    main()
