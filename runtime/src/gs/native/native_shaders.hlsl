// Splashdown 2's Direct3D 11 renderer (native_backend.cpp): the GS pixel pipeline in whole numbers, as runtime/src/gs/raster.cpp does it.

cbuffer VSC : register(b0) {
    float4 vs_scale;  // 2 / width, 2 / height of the target in GS pixels; half a pixel of the card's in GS pixels; the largest depth (ordered path: the first vertex, as an integer)
};

#ifndef ORDERED
#ifndef PSC_AT
#define PSC_AT b0  // vs_main has it at b1
#endif
cbuffer PSC : register(PSC_AT) {
    uint f_flags;  // 1 TME, 2 TCC, 4 FGE, 8 bilinear, 16 FBA, 32 DTHE, 64 COLCLAMP, 128 DATE, 256 DATM, 512 AEM, 1024 mip, 2048 LCM, 4096 PABE, 8192 only factors up to 1, 16384 only factors over 1
    uint f_tfx;
    uint f_atst;   // 0 no test; else the test (1 never .. 8 not equal: ATST + 1)
    uint f_aref;
    uint f_pass;   // 0 failures are dropped, 1 only the pixels that pass the alpha test, 2 only those that fail, 3 all (ps_ordered sorts them out itself)
    uint f_blend;  // what goes out (kBlend*)
    uint f_fix;
    uint f_fbmask;
    uint f_fogcol;
    uint f_ta0;
    uint f_ta1;
    uint f_texkind;    // 0 decoded texture, 1 a 32-bit target, 2 the same read as 24 bit, 3 a 16-bit target, 4 a depth target as PSMZ32, 5 as PSMZ24
    uint f_framekind;  // 0 32 bit, 1 24 bit, 2 16 bit
    float f_zmax;
    uint f_abcd;       // ALPHA A, B, C, D in two bits each
    uint f_csel;       // the factor: 0 As, 1 Ad, 2 FIX
    int f_tw;
    int f_th;
    uint f_wms;
    uint f_wmt;
    int4 f_region;     // MINU, MAXU, MINV, MAXV
    int4 f_dimx[4];
    int f_mxl;
    int f_mmag;
    int f_mmin;
    int f_lodl;
    int f_lodk16;
    int f_levels;      // mip levels the bound texture has
    int f_scale;       // the card's pixels to a GS pixel, each way
    int f_texscale;    // the same for the bound texture when it is a buffer, else 1
    uint f_ztst;       // ps_ordered only: the depth test (1 always, 2 not below, 3 above), whether the depth is written, AFAIL
    uint f_zwrite;
    uint f_afail;
    uint f_first;      // the batch's first vertex in Verts
    uint f_rect;       // 1: sprites, points and lines (two triangles each, a straight run from corner to corner); 0: triangles
    uint3 f_pad;
};
#else
// The ordered path (ps_ordered): many batches in one draw, each with its settings in this list; a triangle's third vertex names its batch.
// The names are those of the block above, so that everything below serves both. Packed as native_backend.cpp's BatchConst says.
struct Batch {
    uint4 a, b, c;
};
StructuredBuffer<Batch> Batches : register(t3);
ByteAddressBuffer Heap : register(t4);  // every texture that was taken from graphics memory, as RGBA in rows, a level after the other
static uint f_flags, f_tfx, f_atst, f_aref, f_afail, f_pass, f_fbmask, f_abcd, f_csel, f_fix, f_framekind, f_texkind, f_ztst, f_zwrite, f_zformat, f_rect, f_early, f_finetex, f_fogcol, f_ta0, f_ta1, f_wms, f_wmt, f_heap;
static int f_tw, f_th, f_mxl, f_mmin, f_mmag, f_lodl, f_lodk16, f_levels, f_scale, f_texscale, f_texw, f_texh;
static int4 f_region;
static uint2 g_dimx;
void load_batch(uint k) {
    Batch q = Batches[k];
    f_flags = q.a.x & 0x7FFF, f_tfx = (q.a.x >> 15) & 3, f_atst = (q.a.x >> 17) & 15, f_aref = (q.a.x >> 21) & 255, f_afail = (q.a.x >> 29) & 3;
    f_pass = 3;
    f_fbmask = q.a.y;
    f_abcd = (q.a.z & 256) != 0 ? 0xFFFFFFFFu : q.a.z & 255, f_csel = (q.a.z >> 4) & 3, f_fix = (q.a.z >> 9) & 255, f_framekind = (q.a.z >> 17) & 3, f_texkind = (q.a.z >> 19) & 7;
    f_ztst = (q.a.z >> 22) & 3, f_zwrite = (q.a.z >> 24) & 1, f_zformat = (q.a.z >> 25) & 3, f_rect = (q.a.z >> 27) & 1, f_early = (q.a.z >> 28) & 1, f_finetex = (q.a.z >> 29) & 1;
    f_heap = q.a.w;
    f_fogcol = q.b.x & 0xFFFFFF, f_ta0 = q.b.x >> 24;
    f_ta1 = q.b.y & 255, f_tw = (q.b.y >> 8) & 15, f_th = (q.b.y >> 12) & 15, f_wms = (q.b.y >> 16) & 3, f_wmt = (q.b.y >> 18) & 3, f_mxl = (q.b.y >> 20) & 7, f_mmin = (q.b.y >> 23) & 7;
    f_mmag = (q.b.y >> 26) & 1, f_lodl = (q.b.y >> 27) & 3, f_scale = q.b.y >> 29;
    f_texw = q.b.z & 0xFFF, f_texh = (q.b.z >> 12) & 0xFFF, f_levels = (q.b.z >> 24) & 7, f_texscale = q.b.z >> 27;
    f_lodk16 = asint(q.b.w);
    f_region = int4(q.c.x & 0xFFFF, q.c.x >> 16, q.c.y & 0xFFFF, q.c.y >> 16);
    g_dimx = q.c.zw;
#ifdef K_FLAGS
    // A shader for one kind of batch or of group (native_backend.cpp, Kind): what decides the way through the code is fixed, and the compiler
    // leaves the rest out. A name whose setting differs within the group stands for what was read above. The numbers a batch brings along
    // (addresses, sizes, references, colours) always come from the list.
    f_tfx = K_TFX, f_atst = K_ATST, f_afail = K_AFAIL, f_abcd = K_ABCD, f_csel = K_CSEL, f_framekind = K_FRAMEKIND, f_texkind = K_TEXKIND;
    f_ztst = K_ZTST, f_zwrite = K_ZWRITE, f_zformat = K_ZFORMAT, f_rect = K_RECT, f_wms = K_WMS, f_wmt = K_WMT, f_mmin = K_MMIN, f_mmag = K_MMAG, f_lodl = K_LODL, f_scale = K_SCALE, f_finetex = K_FINETEX;
#if K_KEEP == 0
    f_fbmask = 0;
#elif K_KEEP == 1
    f_fbmask = 0xFFFFFFFFu;
#endif
#if K_TEXSCALE == 0
    f_texscale = 1;
#elif K_TEXSCALE == 1
    f_texscale = K_SCALE;
#endif
#endif
}
#endif
#ifndef K_ZFLAT
#define K_ZFLAT 0  // every triangle of the batch has one depth
#define K_CFLAT 0  // ... one colour
#define K_Q1 0     // ... Q = 1, all of them rectangles
#endif
// One of the batch's switches (the bits of f_flags; K_VARY: those that differ within a group)
bool flag(uint bit) {
#ifdef K_FLAGS
    return (K_VARY & bit) != 0 ? (f_flags & bit) != 0 : (K_FLAGS & bit) != 0;
#else
    return (f_flags & bit) != 0;
#endif
}
int dither_of(int2 gp) {
#ifdef ORDERED
    int k = ((gp.y & 3) * 4 + (gp.x & 3)) * 4;
    int v = int(((k < 32 ? g_dimx.x >> k : g_dimx.y >> (k - 32))) & 7);
    return v >= 4 ? v - 8 : v;
#else
    return f_dimx[gp.y & 3][gp.x & 3];
#endif
}

// A batch's vertices are read here and not by the card's input stage: the pixel shader needs all three of a triangle's (attributes below).
ByteAddressBuffer Verts : register(t2);  // x, y (float), z, s, t, q (float), rgba, fog in the low byte; the upper half of the last word of a
                                         // triangle's first and second vertex: the two halves of 1 / its doubled area; of its third: its batch

struct VSOut {
    float4 pos : SV_Position;
    nointerpolation float4 p01 : P01;    // the corners' places in GS pixels
    nointerpolation float3 p2i : P2I;    // the third, and 1 / the doubled area
    nointerpolation float3 st0 : STQ0;
    nointerpolation float3 st1 : STQ1;
    nointerpolation float3 st2 : STQ2;
    nointerpolation float4 ca : COLA;    // the first corner's colour, and what the others have over it (whole numbers)
    nointerpolation float4 cb : COLB;
    nointerpolation float4 cc : COLC;
    nointerpolation float3 fog : FOG;    // the same of the fog
    nointerpolation uint3 zz : ZZZ;
#ifdef ORDERED
    nointerpolation uint batch : BATCH;
#endif
};

int4 bytes(uint v) { return int4(v & 255, (v >> 8) & 255, (v >> 16) & 255, v >> 24); }

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
#ifdef ORDERED
    uint first = asuint(vs_scale.w);
#else
    uint first = f_first;
#endif
    uint k = id % 3, at = (first + id - k) * 32;
    uint4 a0 = Verts.Load4(at), a1 = Verts.Load4(at + 16), b0 = Verts.Load4(at + 32), b1 = Verts.Load4(at + 48), c0 = Verts.Load4(at + 64), c1 = Verts.Load4(at + 80);
    o.p01 = asfloat(uint4(a0.xy, b0.xy));
    o.p2i = float3(asfloat(c0.xy), asfloat((a1.w >> 16) | (b1.w & 0xFFFF0000u)));
    o.st0 = asfloat(uint3(a0.w, a1.xy)), o.st1 = asfloat(uint3(b0.w, b1.xy)), o.st2 = asfloat(uint3(c0.w, c1.xy));
    int4 col = bytes(a1.z);
    o.ca = float4(col), o.cb = float4(bytes(b1.z) - col), o.cc = float4(bytes(c1.z) - col);
    o.zz = uint3(a0.z, b0.z, c0.z);
    int f0 = int(a1.w & 255);
    o.fog = float3(f0, int(b1.w & 255) - f0, int(c1.w & 255) - f0);
    float2 pos = k == 0 ? o.p01.xy : k == 1 ? o.p01.zw : o.p2i.xy;
    // a GS pixel centre is a whole number, Direct3D's is half a pixel further. At a larger scale a GS pixel is a block of the card's
    // pixels and the first of them stands at the GS pixel's place: what covered a GS pixel covers its whole block.
#ifdef ORDERED
    float z = 0.0;  // the shader works the depth out itself
    o.batch = c1.w >> 16;
#else
    uint zk = k == 0 ? a0.z : k == 1 ? b0.z : c0.z;
    float z = min(float(zk) * (1.0 / 4294967296.0), vs_scale.w);
#endif
    o.pos = float4((pos.x + vs_scale.z) * vs_scale.x - 1.0, 1.0 - (pos.y + vs_scale.z) * vs_scale.y, z, 1.0);
    return o;
}

Texture2D<float4> Tex : register(t0);
Texture2D<float4> Dst : register(t1);

// Which of a block's pixels stands for the GS pixel where one is wanted
// SAMPLE_X, SAMPLE_Y (PS2_NATIVE_SAMPLE, a test): each of a block's pixels is a picture of its own, drawn at its own place in the GS pixel, and
// goes by the exact rules of 1x; raster.cpp makes the same pictures with PS2_GS_SAMPLE.
int2 within(int sc) {
#ifdef SAMPLE_X
    return int2(SAMPLE_X, SAMPLE_Y);
#else
    return int2(sc / 2, sc / 2);
#endif
}
static int2 g_sub = int2(0, 0);

// What the card would interpolate, worked out as raster.cpp does it (triangle, sprite, lerp3), operation by operation in 32-bit floats:
// the same numbers on every maker's card, and the software renderer's.
struct Attr {
    float3 stq;
    int4 col;
    int fog;
};
// a / b rounded as the processor does it (Direct3D lets the card be one step off): the remainder, worked out without loss, mends it
precise float2 div_exact(float2 a, float b) {
    precise float2 q = a / b;
    precise float2 p = q * b;
    precise float2 cq = q * 4097.0;
    precise float2 qh = cq - (cq - q);
    precise float2 ql = q - qh;
    precise float cb = b * 4097.0;
    precise float bh = cb - (cb - b);
    precise float bl = b - bh;
    precise float2 e = ((qh * bh - p) + qh * bl + ql * bh) + ql * bl;
    precise float2 left = (a - p) - e;
    precise float2 o = q + left / b;
    return o;
}
// the place of a pixel of the card in GS pixels
float2 on_gs(int2 ip) {
#ifdef SAMPLE_X
    return div_exact(float2(ip), float(f_scale));  // (a third of a pixel to the last bit, as raster.cpp has it)
#else
    return f_scale > 1 ? float2(ip) / float(f_scale) : float2(ip);
#endif
}
// how much of each corner a pixel has
float3 weights(VSOut i, float2 p) {
    float2 a = i.p01.xy, b = i.p01.zw, c = i.p2i.xy;
    precise float e0 = (b.x - p.x) * (c.y - p.y) - (c.x - p.x) * (b.y - p.y);
    precise float e1 = (c.x - p.x) * (a.y - p.y) - (a.x - p.x) * (c.y - p.y);
    precise float w0 = e0 * i.p2i.z;
    precise float w1 = e1 * i.p2i.z;
    precise float w2 = 1.0 - w0 - w1;
    return float3(w0, w1, w2);
}
Attr attributes(VSOut i, float2 p, float3 w) {
    Attr o;
    if (f_rect != 0) {
        // the first corner is (left, bottom), the second (right, top) of the two the sprite was given by
        float2 from = float2(i.p01.x, i.p01.w), to = float2(i.p01.z, i.p01.y);
        float2 sfrom = float2(i.st0.x, i.st1.y), sto = float2(i.st1.x, i.st0.y);
        precise float2 d = to - from;
        precise float2 n = p - from;
        precise float2 t = float2(div_exact(n.xx, d.x).x, div_exact(n.yy, d.y).x);
        precise float2 st = sfrom + (sto - sfrom) * t;
        o.stq = float3(st, i.st0.z);
        o.col = int4(i.ca);
        o.fog = int(i.fog.x);
        return o;
    }
    float w0 = w.x, w1 = w.y, w2 = w.z;
    precise float3 stq = i.st0 * w0 + i.st1 * w1 + i.st2 * w2;
    precise float4 col = i.ca;
    if (!K_CFLAT) col = i.ca + i.cb * w1 + i.cc * w2;
    precise float fog = i.fog.x + i.fog.y * w1 + i.fog.z * w2;
    o.stq = stq;
    o.col = int4(col);
    o.fog = int(fog);
    return o;
}

// The depth at a pixel as the whole number the GS keeps: z0 + (z1 - z0) * w1 + (z2 - z0) * w2 with the fraction cut off, as raster.cpp has it in
// doubles. The differences go in as two halves of 16 bits, every product with its rounding error.
// A sum: n + f + e, 0 <= f + e < 1
struct Sum {
    uint n;
    float f, e;
};
void sum_whole(inout Sum s) {  // the whole numbers in f + e over to n
    precise float all = s.f + s.e;
    precise float part = all - s.f;
    precise float err = (s.f - (all - part)) + (s.e - part);
    float below = floor(all);
    if (all == below && err < 0.0) below -= 1.0;
    s.n += uint(int(below));
    precise float f = all - below;
    precise float lost = all - (f + below);  // a little below 0 has no room beside the 1 it gets: then f is 1 and e below 0
    precise float e = err + lost;
    s.f = f, s.e = e;
}
void sum_add(inout Sum s, float4 t) {
    [unroll] for (int k = 0; k < 4; ++k) {
        precise float all = s.f + t[k];
        precise float part = all - s.f;
        precise float err = (s.f - (all - part)) + (t[k] - part);
        precise float e = s.e + err;
        s.f = all, s.e = e;
    }
    sum_whole(s);
    if (s.n == 0 || s.n > 0x80000000u) return;
    float step = exp2(float(int(firstbithigh(s.n)) - 52));  // between two doubles there
    precise float near = round(s.f / step) * step;
    precise float rest = round(((s.f - near) + s.e) / step) * step;
    s.f = near, s.e = rest;
    sum_whole(s);
}
uint depth_at(VSOut i, float3 w) {
    uint z0 = i.zz.x;
    if (K_ZFLAT || f_rect != 0 || (i.zz.y == z0 && i.zz.z == z0)) return z0;
    bool2 below = bool2(i.zz.y < z0, i.zz.z < z0);
    uint2 d = uint2(below.x ? z0 - i.zz.y : i.zz.y - z0, below.y ? z0 - i.zz.z : i.zz.z - z0);
    float2 sign = float2(below.x ? -1.0 : 1.0, below.y ? -1.0 : 1.0);
    // Plain floats first: what they give is off by less than `off`, and where no whole number lies that near, the fraction is cut off right.
    precise float2 part2 = float2(d) * sign * w.yz;
    precise float guess = part2.x + part2.y;
    float under = floor(guess), off = (abs(part2.x) + abs(part2.y)) * (1.0 / 2097152.0) + 1.0 / 1048576.0;
    precise float over = guess - under;
    float near = float(z0) + under;
    [branch] if (over > off && over < 1.0 - off && near >= 0.0 && near < 4294900000.0) return z0 + uint(int(under));
    float4 v = float4(float2(d >> 16) * sign, float2(d & 0xFFFF) * sign), ww = w.yzyz;
    precise float4 pr = v * ww;
    precise float4 c = ww * 4097.0;
    precise float4 wh = c - (c - ww);
    precise float4 wl = ww - wh;
    float4 vh = trunc(v / 256.0) * 256.0, vl = v - vh;
    precise float4 er = ((vh * wh - pr) + vh * wl + vl * wh) + vl * wl;
    const float4 up = float4(65536.0, 65536.0, 1.0, 1.0);
    precise float4 pu = pr * up;
    precise float4 eu = er * up;
    precise float4 whole = trunc(pu);  // (not floor: what is left must be exact, and 1 - a very little is not)
    precise float4 rest = pu - whole;
    // The software renderer adds in doubles: the first corner's depth and the second's part, rounded; that and the third's, rounded. Each sum
    // here is a whole number and two floats for the fraction, without loss, and then rounded as a double of that size is.
    float4 high = floor(whole / 65536.0);
    int4 lo = int4(whole - high * 65536.0), hi = int4(high);
    Sum sum;
    sum.n = z0, sum.f = 0.0, sum.e = 0.0;
    sum.n += (uint(hi.x + hi.z) << 16) + uint(lo.x + lo.z);
    sum_add(sum, float4(rest.x, rest.z, eu.x, eu.z));
    sum.n += (uint(hi.y + hi.w) << 16) + uint(lo.y + lo.w);
    sum_add(sum, float4(rest.y, rest.w, eu.y, eu.w));
    uint z = sum.n;
    // a hair outside the corners' range must not go round past 0 or the top
    float about = float(z0) + float(d.x) * sign.x * w.y + float(d.y) * sign.y * w.z;
    if (about < 65536.0 && z > 0x80000000u) z = 0;
    else if (about > 4294900000.0 && z < 0x80000000u) z = 0xFFFFFFFFu;
    return z;
}

struct PSOut {
    float4 c0 : SV_Target0;
    float4 c1 : SV_Target1;
#ifndef CARDS_DEPTH
    float depth : SV_Depth;
#endif
};

// Texels are kept as two words of two channels each (red and blue, green and alpha): weighing two channels takes one multiplication.
uint2 halves(uint v) { return uint2(v & 0xFF00FF, (v >> 8) & 0xFF00FF); }
uint2 weigh(uint2 a, uint2 b, uint g) { return ((a * (16 - g) + b * g) >> 4) & 0xFF00FF; }

// the two columns (or rows) of a sample as the wrap mode has them; ts: the card's pixels to a texel, whose place inside the texel stays
int2 wrap_pair(int2 v, int bits, uint mode, int lo, int hi, int ts) {
    int2 sub = int2(0, 0);
    if (ts > 1) {
        int2 g = int2(floor(float2(v) / float(ts)));
        sub = v - g * ts;
        v = g;
    }
    int top = (1 << bits) - 1;
    [branch] if (mode == 0) v = v & top;
    else if (mode == 1) v = clamp(v, 0, top);
    else if (mode == 2) v = clamp(v, lo, hi);
    else v = (v & lo) | hi;
    return v * ts + sub;
}

#ifndef ORDERED
uint texel(int2 p, int level) {
    bool aem = flag(512);
    if (f_texkind >= 4) {
        // a depth buffer read as a texture: its number, byte by byte
        uint z = uint(min(Tex.Load(int3(p, 0)).r * 4294967296.0, 4294967040.0));
        if (f_texkind == 5) z = (z & 0xFFFFFF) | (((aem && (z & 0xFFFFFF) == 0) ? 0 : f_ta0) << 24);
        return z;
    }
#else
uint buffer_texel(int2 p) {  // of a buffer the game drew
    const int level = 0;
    bool aem = flag(512);
#endif
    uint4 c = uint4(Tex.Load(int3(p, level)) * 255.0 + 0.5);
    uint rgb = c.r | (c.g << 8) | (c.b << 16);
    if (f_texkind == 2) c.a = (aem && rgb == 0) ? 0 : f_ta0;
    else if (f_texkind == 3) c.a = c.a >= 128 ? f_ta1 : ((aem && rgb == 0) ? 0 : f_ta0);
    return rgb | (c.a << 24);
}

// The texels in columns x.x, x.y and rows y.x, y.y: (x.x, y.x), (x.y, y.x), (x.x, y.y), (x.y, y.y); only the first where !four.
uint4 texels(int2 x, int2 y, int level, bool four) {
#ifdef SAMPLE_X
    x = wrap_pair(x, max(f_tw - level, 0), f_wms, f_region.x >> level, f_region.y >> level, 1) * f_texscale + (f_texscale > 1 ? g_sub.x : 0);
    y = wrap_pair(y, max(f_th - level, 0), f_wmt, f_region.z >> level, f_region.w >> level, 1) * f_texscale + (f_texscale > 1 ? g_sub.y : 0);
#else
    x = wrap_pair(x, max(f_tw - level, 0), f_wms, f_region.x >> level, f_region.y >> level, f_texscale);
    y = wrap_pair(y, max(f_th - level, 0), f_wmt, f_region.z >> level, f_region.w >> level, f_texscale);
#endif
    uint4 t = uint4(0, 0, 0, 0);
#ifdef ORDERED
    [branch] if (f_texkind == 0) {
        int w = f_texw >> level, h = f_texh >> level;
        uint at = f_heap;
        if (level > 0) {
            // the levels before it: size * (1 + 1/4 + ...) = (size - size / 4^level) * 4 / 3, a whole number (only 2^n by 2^m textures have levels)
            uint size = uint(f_texw) * uint(f_texh);
            at += (size - (size >> (2 * level))) * 0xAAAAAAABu * 4;
        }
        bool2 cx = uint2(x) < uint2(w, w), cy = uint2(y) < uint2(h, h);  // (nothing outside the texture: 0)
        uint2 row = (at + uint2(y) * uint(w)) * 4, col = uint2(x) * 4;
        t.x = Heap.Load(row.x + col.x);
        [branch] if (four) t.yzw = uint3(Heap.Load(row.x + col.y), Heap.Load(row.y + col.x), Heap.Load(row.y + col.y));
        return uint4(cx.x && cy.x ? t.x : 0, cx.y && cy.x ? t.y : 0, cx.x && cy.y ? t.z : 0, cx.y && cy.y ? t.w : 0);
    }
    t.x = buffer_texel(int2(x.x, y.x));
    [branch] if (four) t.yzw = uint3(buffer_texel(int2(x.y, y.x)), buffer_texel(int2(x.x, y.y)), buffer_texel(int2(x.y, y.y)));
#else
    t.x = texel(int2(x.x, y.x), level);
    [branch] if (four) t.yzw = uint3(texel(int2(x.y, y.x), level), texel(int2(x.x, y.y), level), texel(int2(x.y, y.y), level));
#endif
    return t;
}

// The GS weighs the four texels in whole sixteenths and cuts the fractions off (raster.cpp, sample_with).
// uv: in texels of level 0. At a larger scale (g_fine): the coordinate at this pixel of the card; g_uv0 is the one at the first pixel of
// its GS pixel's block, where the GS takes its sample, and g_duv the change from one of the card's pixels to the next (across plus down).
static float2 g_uv0 = float2(0, 0), g_duv = float2(0, 0);
static bool g_fine = false;
uint2 sample_level(float2 uv, int level, bool lin) {
#ifdef SAMPLE_X
    float ts = 1.0;
#else
    float ts = float(f_texscale);
#endif
    float lv = 1.0 / float(1 << level);
    int2 p0, g = int2(0, 0);
    if (lin) {
        if (g_fine) uv = (uv - g_duv * (float(f_scale - 1) * 0.5)) * lv * ts;
        else uv = uv * lv * ts;
        uv -= 0.5;
        p0 = int2(floor(uv));
        g = int2((uv - float2(p0)) * 16.0);
    } else if (!g_fine) {
        // (exactly the software renderer's numbers, so nothing is added against rounding: a coordinate may be a hair below a whole one)
        p0 = int2(floor(uv * lv)) * int(ts) + int(ts) / 2;  // of a larger buffer: the middle of the texel's block
    } else {
        // Nearest at a larger scale. Where the texture goes texel for pixel, every pixel of the block takes the texel the GS takes for
        // the block (of a buffer: its own pixel of that texel's block), whichever part of a texel the game aims at. Elsewhere the
        // coordinate is taken as if the GS's sample stood in the middle of the block (so the picture stays where it is at 1x).
        float2 per = abs(g_duv) * float(f_scale) * lv;           // texels to a GS pixel
        bool2 same = abs(per - 1.0) < 1.0 / 32.0;
        float2 mid = (uv - g_duv * (float(f_scale - 1) * 0.5)) * lv;
        float2 base = floor(g_uv0 * lv + 1.0 / 1024.0);
        float2 inside = round((uv - g_uv0) * lv * ts);           // which of the texel's own pixels, for a buffer
        if (g_duv.x < 0) inside.x += ts - 1.0;
        if (g_duv.y < 0) inside.y += ts - 1.0;
        float2 t;
        t.x = same.x ? base.x * ts + clamp(inside.x, 0.0, ts - 1.0) : floor(mid.x * ts + 1.0 / 1024.0);
        t.y = same.y ? base.y * ts + clamp(inside.y, 0.0, ts - 1.0) : floor(mid.y * ts + 1.0 / 1024.0);
        p0 = int2(t);
    }
    uint4 t = texels(int2(p0.x, p0.x + 1), int2(p0.y, p0.y + 1), level, lin);
    if (!lin) return halves(t.x);
    uint2 top = weigh(halves(t.x), halves(t.y), uint(g.x)), bottom = weigh(halves(t.z), halves(t.w), uint(g.x));
    return weigh(top, bottom, uint(g.y));
}

static const uint kLodSteps[128] = {
    0x00000000u, 0x01010000u, 0x03020100u, 0x04020100u, 0x06030201u, 0x07040201u, 0x08040201u, 0x0A050201u,
    0x0B060301u, 0x0D070302u, 0x0E070402u, 0x0F080402u, 0x11090402u, 0x12090402u, 0x130A0502u, 0x140A0502u,
    0x160B0603u, 0x170C0603u, 0x180C0603u, 0x1A0D0603u, 0x1B0E0703u, 0x1C0E0703u, 0x1D0F0703u, 0x1F100804u,
    0x20100804u, 0x21110804u, 0x22110904u, 0x23120904u, 0x25130905u, 0x26130905u, 0x27140A05u, 0x28140A05u,
    0x29150A05u, 0x2A150A05u, 0x2C160B05u, 0x2D170B05u, 0x2E170C06u, 0x2F180C06u, 0x30180C06u, 0x31190C06u,
    0x32190D06u, 0x331A0D06u, 0x341A0D06u, 0x351B0D06u, 0x371C0E07u, 0x381C0E07u, 0x391D0E07u, 0x3A1D0E07u,
    0x3B1E0F07u, 0x3C1E0F07u, 0x3D1F0F07u, 0x3E1F0F07u, 0x3F201008u, 0x40201008u, 0x41211008u, 0x42211008u,
    0x43221108u, 0x44221108u, 0x45231108u, 0x46231108u, 0x47241209u, 0x48241209u, 0x49251209u, 0x4A251209u,
    0x4B261309u, 0x4C261309u, 0x4D271309u, 0x4E271309u, 0x4F28140Au, 0x5028140Au, 0x5129140Au, 0x5129140Au,
    0x5229150Au, 0x532A150Au, 0x542A150Au, 0x552B150Au, 0x562B160Bu, 0x572C160Bu, 0x582C160Bu, 0x592D160Bu,
    0x5A2D170Bu, 0x5B2E170Bu, 0x5B2E170Bu, 0x5C2E170Bu, 0x5D2F170Cu, 0x5E2F170Cu, 0x5F30180Cu, 0x6030180Cu,
    0x6131180Cu, 0x6131180Cu, 0x6231190Cu, 0x6332190Cu, 0x6432190Du, 0x6533190Du, 0x66331A0Du, 0x67341A0Du,
    0x67341A0Du, 0x68341A0Du, 0x69351A0Du, 0x6A351A0Du, 0x6B361B0Du, 0x6B361B0Du, 0x6C361B0Du, 0x6D371B0Du,
    0x6E371C0Eu, 0x6F381C0Eu, 0x6F381C0Eu, 0x70381C0Eu, 0x71391C0Eu, 0x72391C0Eu, 0x733A1D0Eu, 0x733A1D0Eu,
    0x743A1D0Fu, 0x753B1D0Fu, 0x763B1E0Fu, 0x763B1D0Eu, 0x773C1E0Fu, 0x783C1E0Fu, 0x793D1E0Fu, 0x793D1E0Fu,
    0x7A3D1F0Fu, 0x7B3E1F0Fu, 0x7C3E1F0Fu, 0x7C3E1F0Fu, 0x7D3F1F10u, 0x7E3F1F10u, 0x7F402010u, 0x7F402010u,
};

#if defined(ORDERED) && defined(FINE)
// ---- The finer way to read a texture, which the console does not have: a pack's picture in place of the game's (f_texscale times as large, with
// smaller levels), and with PS2_ANISO (FINE: the most samples) the game's own where they are seen at a slant. The level is chosen by what a
// pixel of the card covers.
static float2 g_dx = float2(0, 0), g_dy = float2(0, 0);  // what the coordinate changes to the next pixel across, and down
// One coordinate of a texel of a level as the wrap mode has it. bits: the size the game gave, held: the one there is
int fine_wrap(int v, int level, int bits, uint mode, int lo, int hi, int held) {
    int ts = f_texscale, size = max((ts << bits) >> level, 1), there = max((held * ts) >> level, 1);
    [branch] if (mode == 0) {
        v -= int(floor(float(v) / float(size))) * size;
        if (v >= size) v -= size;
        if (v < 0) v += size;
    } else if (mode == 2) {
        int a = (lo * ts) >> level;
        v = clamp(v, a, max((((hi + 1) * ts) >> level) - 1, a));
    } else if (mode == 3) {
        // the GS puts a texel's number together from two masks: so with the texel this one is a part of
        int whole = v << level, g = int(floor(float(whole) / float(ts)));
        v = (((g & lo) | hi) * ts + (whole - g * ts)) >> level;
    }
    return clamp(v, 0, there - 1);
}
float4 fine_level(float2 uv, int level, bool lin) {
    int ts = f_texscale, w = (f_texw * ts) >> level;
    uint size = uint(f_texw * ts) * uint(f_texh * ts), at = f_heap + (size - (size >> (2 * level))) * 0xAAAAAAABu * 4;
    float2 t = uv * (float(ts) / float(1 << level));
    if (!lin) {
        int2 p = int2(floor(t + 1.0 / 1024.0));
        p = int2(fine_wrap(p.x, level, f_tw, f_wms, f_region.x, f_region.y, f_texw), fine_wrap(p.y, level, f_th, f_wmt, f_region.z, f_region.w, f_texh));
        return float4(bytes(Heap.Load((at + uint(p.y * w + p.x)) * 4)));
    }
    t -= 0.5;
    int2 p = int2(floor(t));
    float2 g = t - float2(p);
    int2 x, y;
    x.x = fine_wrap(p.x, level, f_tw, f_wms, f_region.x, f_region.y, f_texw), x.y = fine_wrap(p.x + 1, level, f_tw, f_wms, f_region.x, f_region.y, f_texw);
    y.x = fine_wrap(p.y, level, f_th, f_wmt, f_region.z, f_region.w, f_texh), y.y = fine_wrap(p.y + 1, level, f_th, f_wmt, f_region.z, f_region.w, f_texh);
    uint2 row = at + uint2(y * w);
    float4 a = float4(bytes(Heap.Load((row.x + uint(x.x)) * 4))), b = float4(bytes(Heap.Load((row.x + uint(x.y)) * 4)));
    float4 c = float4(bytes(Heap.Load((row.y + uint(x.x)) * 4))), d = float4(bytes(Heap.Load((row.y + uint(x.y)) * 4)));
    return lerp(lerp(a, b, g.x), lerp(c, d, g.x), g.y);
}
// false: a texel is no smaller than a pixel, and the game's own texture is read as the console does
bool fine_sample(float2 uv, bool lin, out uint4 t) {
    t = uint4(0, 0, 0, 0);
    float across = dot(g_dx, g_dx), down = dot(g_dy, g_dy), ts = float(f_texscale);
    float longer = sqrt(max(across, down)) * ts, shorter = sqrt(min(across, down)) * ts;
    [branch] if (ts == 1.0 && longer <= 1.0) return false;
    if (g_fine) uv -= g_duv * (float(f_scale - 1) * 0.5);
    float n = 1.0;
    if (FINE > 1 && lin) n = clamp(ceil(longer / max(shorter, 0.001) - 0.01), 1.0, float(FINE));
    n = min(n, max(ceil(longer), 1.0));
    float lod = clamp(log2(max(max(longer / n, shorter), 1.0)), 0.0, float(f_levels - 1));
    if (!lin) lod = round(lod);
    int level = int(lod);
    float part = lod - float(level);
    float2 way = across >= down ? g_dx : g_dy;
    float4 sum = float4(0, 0, 0, 0);
    int taps = int(n), last = part > 1.0 / 64.0 ? 1 : 0;
    [loop] for (int k = 0; k < taps * (last + 1); ++k) {
        int tap = k >> last, up = k & last;
        float4 c = fine_level(uv + way * ((float(tap) + 0.5) / n - 0.5), level + up, lin);
        sum += c * (last == 0 ? 1.0 : up == 0 ? 1.0 - part : part);
    }
    t = uint4(clamp(sum / n + 0.5, 0.0, 255.0));
    return true;
}
#endif

// raster.cpp, sample_mip and pick_level; lod.hpp
uint4 sample_tex(float2 uv, float q) {
#if defined(ORDERED) && defined(FINE)
    [branch] if (f_finetex != 0) {
        uint4 t;
        if (fine_sample(uv, flag(8) || (flag(1024) && (f_mmag != 0 || f_mmin == 1 || f_mmin >= 4)), t)) return t;
    }
#endif
    int level = 0, frac = 0;
    bool lin = flag(8);
    if (flag(1024)) {
        int lod = f_lodk16;
        if (!flag(2048)) {
            uint bin = (asuint(q) >> 16) & 0x7FFF;
            int exponent = int(bin >> 7) - 127;
            int stepv = int((kLodSteps[bin & 127] >> (8 * uint(f_lodl))) & 255);
            lod = f_lodk16 - (16 << f_lodl) * exponent - stepv;
        }
        if (lod <= 0) lin = f_mmag != 0;
        else if (f_mmin < 2) lin = (f_mmin & 1) != 0;
        else {
            lin = f_mmin >= 4;
            int capped = min(lod, 16 * min(f_mxl, f_levels - 1));
            level = (f_mmin & 1) == 0 ? (capped + 8) >> 4 : capped >> 4;
            frac = (f_mmin & 1) == 0 ? 0 : capped & 15;
        }
    }
    // one loop and not two calls: the compiler writes the sampling out at every call, and the shader took 0.7 s to compile
    uint2 c = uint2(0, 0);
    int last = frac != 0 ? 1 : 0;
    [loop] for (int k = 0; k <= last; ++k) {
        uint2 d = sample_level(uv, level + k, lin);
        c = k == 0 ? d : weigh(c, d, uint(frac));
    }
    return uint4(c.x & 255, c.y & 255, c.x >> 16, c.y >> 16);
}

// The pixel before the blend: texture, fog, the alpha test (a pixel that is not to be drawn in this pass is discarded). passed: the test's
// answer, for the passes that draw either way.
// place: what must be known before anything is discarded, for the differences between neighbours.
void place(VSOut i, float2 at_px, float3 w, out Attr at, out float2 uv, out float q, out int2 gp) {
    int2 ip = int2(i.pos.xy);
    gp = ip;  // the GS pixel
    at = attributes(i, at_px, w);
    q = at.stq.z != 0.0 ? at.stq.z : 1.0;
    uv = K_Q1 || (f_rect != 0 && q == 1.0) ? at.stq.xy : div_exact(at.stq.xy, q);
#if defined(ORDERED) && defined(FINE)
    g_dx = ddx(uv), g_dy = ddy(uv);
#endif
    if (f_scale > 1) {
        gp = ip / f_scale;
        int2 k = ip - gp * f_scale;
        float2 dx = ddx(uv), dy = ddy(uv);
        g_duv = dx + dy;
        g_uv0 = uv - dx * float(k.x) - dy * float(k.y);
#ifdef SAMPLE_X
        g_sub = k;
#else
        g_fine = true;
#endif
    }
}
int4 shade(Attr at, float2 uv, float q, out bool passed) {
    passed = true;
    int4 c = at.col;
    if (flag(1)) {
        int4 t = int4(sample_tex(uv, q));
        bool tcc = flag(2);
        int a = c.a;
        [branch] if (f_tfx == 0) {
            c.rgb = min((t.rgb * c.rgb) >> 7, 255);
            c.a = tcc ? min((t.a * a) >> 7, 255) : a;
        } else if (f_tfx == 1) {
            c.rgb = t.rgb;
            c.a = tcc ? t.a : a;
        } else if (f_tfx == 2) {
            c.rgb = min(((t.rgb * c.rgb) >> 7) + a, 255);
            c.a = tcc ? min(t.a + a, 255) : a;
        } else {
            c.rgb = min(((t.rgb * c.rgb) >> 7) + a, 255);
            c.a = tcc ? t.a : a;
        }
    }
    if (flag(4)) {
        int f = at.fog;
        int3 fc = int3(f_fogcol & 255, (f_fogcol >> 8) & 255, (f_fogcol >> 16) & 255);
        c.rgb = (f * c.rgb + (255 - f) * fc) >> 8;
    }
    if (f_atst != 0) {
        uint av = uint(c.a);
        bool ok;
        if (f_atst == 1) ok = false;
        else if (f_atst == 2) ok = true;
        else if (f_atst == 3) ok = av < f_aref;
        else if (f_atst == 4) ok = av <= f_aref;
        else if (f_atst == 5) ok = av == f_aref;
        else if (f_atst == 6) ok = av >= f_aref;
        else if (f_atst == 7) ok = av > f_aref;
        else ok = av != f_aref;
        passed = ok;
        if (f_pass != 3 && (f_pass == 2 ? ok : !ok)) discard;
    }
    return c;
}

// The GS's own sum for a pixel over what the buffer holds (draw), as the 32 bits that go into the buffer. mask: the bits that stay.
uint blend_exact(int4 c, uint4 drawu, int2 gp, uint m, out bool refused) {
    int4 d = int4(drawu);
    if (f_framekind == 1) d.a = 128;
    refused = flag(128) && ((d.a >= 128) != (flag(256)));  // the test of the alpha that stands there
    int3 rgb = c.rgb;
    uint abcd = f_abcd;
    if (abcd != 0xFFFFFFFF && (!flag(4096) || c.a >= 128)) {
        [branch] if (abcd == 0x44) rgb = clamp((((c.rgb - d.rgb) * c.a) >> 7) + d.rgb, (flag(64)) ? 0 : -65536, (flag(64)) ? 255 : 65535) & 255;  // the usual one
        else {
        int cc = f_csel == 0 ? c.a : f_csel == 1 ? d.a : int(f_fix);
        uint sa = abcd & 3, sb = (abcd >> 2) & 3, sd = (abcd >> 6) & 3;
        int3 av = sa == 0 ? c.rgb : sa == 1 ? d.rgb : int3(0, 0, 0);
        int3 bv = sb == 0 ? c.rgb : sb == 1 ? d.rgb : int3(0, 0, 0);
        int3 dv = sd == 0 ? c.rgb : sd == 1 ? d.rgb : int3(0, 0, 0);
        rgb = (((av - bv) * cc) >> 7) + dv;
        rgb = (flag(64)) ? clamp(rgb, 0, 255) : (rgb & 255);
        }
    }
    int oa = c.a & 255;
    if (flag(16)) oa |= 128;
    if (f_framekind == 2) {
        // at a larger scale a 16-bit buffer keeps all eight bits on the card (no dither pattern in blocks, no banding); memory gets five
        if (f_scale == 1) {
            if (flag(32)) rgb = clamp(rgb + dither_of(gp), 0, 255);
            rgb &= 0xF8;
        }
#ifdef SAMPLE_X
        rgb &= 0xF8;
#endif
        oa &= 128;
    }
    uint src = uint(rgb.r) | (uint(rgb.g) << 8) | (uint(rgb.b) << 16) | (uint(oa) << 24);
    uint old = drawu.r | (drawu.g << 8) | (drawu.b << 16) | (drawu.a << 24);
    return (src & ~m) | (old & m);
}

#ifdef ORDERED
// Everything is done here and nothing by the card's own test and blending: the shader reads the colour and the depth buffer, tests, blends
// and writes them back, primitive after primitive, however they lie over each other. Both buffers are 32-bit whole numbers.
// Three ways to keep the primitives that touch one pixel in order:
//  - the card does it (rasterizer ordered views): ps_ordered
//  - none of a draw's primitives lie over each other: ps_ordered with plain views (ALONE); draws wait for each other by themselves
//  - else, for cards without ordered views: ps_collect only notes what each primitive brings to a pixel, in a list for every pixel, and
//    ps_resolve then goes through each list in the order of the primitives
#if defined(ALONE) || defined(LISTS)
RWTexture2D<uint> Rov : register(u0);
RWTexture2D<uint> RovZ : register(u1);
#else
RasterizerOrderedTexture2D<uint> Rov : register(u0);
RasterizerOrderedTexture2D<uint> RovZ : register(u1);
#endif

// Where the primitive touches the pixel, and how deep
void piece_place(VSOut i, out Attr at, out float2 uv, out float q, out int2 gp, out uint z) {
    int2 ip = int2(i.pos.xy);
    float2 at_px = on_gs(ip);
    float3 w = f_rect != 0 || (K_ZFLAT && K_CFLAT && !flag(5)) ? float3(1, 0, 0) : weights(i, at_px);
    z = 0;
    if (f_ztst >= 2 || f_zwrite != 0) z = min(depth_at(i, w), f_zformat == 1 ? 0xFFFFFFu : f_zformat == 2 ? 0xFFFFu : 0xFFFFFFFFu);
    place(i, at_px, w, at, uv, q, gp);
}
bool z_fails(uint z, uint stands) {
    uint was = f_zformat == 1 ? stands & 0xFFFFFF : stands;
    return f_ztst == 2 ? z < was : f_ztst == 3 ? z <= was : false;
}

#ifndef LISTS
void ps_ordered(VSOut i) {
    load_batch(i.batch);
    int2 ip = int2(i.pos.xy), gp;
    uint z, old = 0;
    Attr at;
    float2 uv;
    float q;
    piece_place(i, at, uv, q, gp, z);
    if (f_ztst >= 2 || f_zwrite != 0) {
        old = RovZ[ip];
        if (z_fails(z, old)) discard;
    }
    bool passed;
    int4 c = shade(at, uv, q, passed);
    if (!passed && f_afail == 0) discard;
    uint m = f_fbmask;
    if (!passed && f_afail == 3) m |= 0xFF000000u;
    if (m != 0xFFFFFFFFu || flag(128)) {
        uint v = Rov[ip];
        bool refused;
        uint o = blend_exact(c, uint4(v & 255, (v >> 8) & 255, (v >> 16) & 255, v >> 24), gp, m, refused);
        if (refused) discard;
        if (passed || (f_afail & 1) != 0) Rov[ip] = o;                                                              // FB_ONLY, RGB_ONLY
    }
    if (f_zwrite != 0 && (passed || f_afail == 2)) RovZ[ip] = f_zformat == 1 ? (old & 0xFF000000u) | z : z;  // ZB_ONLY
}
#else
// A pixel's list: Heads has the number of its last entry + 1, 0 for none. An entry: x the next one's number + 1, and in the top bit whether the
// alpha test was passed; y the primitive's number in the draw above its batch (14 bits); z the depth; w the colour.
RWTexture2D<uint> Heads : register(u2);
RWStructuredBuffer<uint4> Entries : register(u3);
void ps_collect(VSOut i, uint prim : SV_PrimitiveID) {
    load_batch(i.batch);
    int2 ip = int2(i.pos.xy), gp;
    uint z;
    Attr at;
    float2 uv;
    float q;
    piece_place(i, at, uv, q, gp, z);
    // what is nearer already will still be when this one's turn comes, unless something before it writes depths without a test
    if (f_early != 0 && f_ztst >= 2 && z_fails(z, RovZ[ip])) discard;
    bool passed;
    int4 c = shade(at, uv, q, passed);
    if (!passed && f_afail == 0) discard;
    uint n = Entries.IncrementCounter(), most, stride, next;
    Entries.GetDimensions(most, stride);
    if (n >= most) discard;  // (never: the draws are cut so that they fit, native_backend.cpp)
    InterlockedExchange(Heads[ip], n + 1, next);
    uint4 b = uint4(c) & 255;
    Entries[n] = uint4(next | (passed ? 0x80000000u : 0u), (prim << 14) | i.batch, z, b.r | (b.g << 8) | (b.b << 16) | (b.a << 24));
}

float4 vs_whole(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0); }
void ps_resolve(float4 pos : SV_Position) {
    int2 ip = int2(pos.xy);
    uint at = Heads[ip];
    if (at == 0) discard;
    Heads[ip] = 0;
    // In the order of the primitives, 48 at a time: the lowest numbers not yet done, sorted with the highest first. Most lists are short, and
    // come nearly in that order.
    const uint kMost = 48;
    uint2 list[48];
    uint n = 0, seen = 0;  // seen: below this number everything is done
    bool more = true;
    uint colour = Rov[ip], depth = RovZ[ip], batch = 0xFFFFFFFFu;
    uint before = colour, before_z = depth;
    int2 gp = ip;
    [loop] for (;;) {
        if (n == 0) {
            if (!more) break;
            [loop] for (uint walk = at; walk != 0;) {
                uint2 e = Entries[walk - 1].xy;
                if (e.y >= seen) {
                    uint k;
                    if (n < kMost) {
                        k = n++;
                        [loop] while (k > 0 && list[k - 1].x < e.y) {
                            list[k] = list[k - 1];
                            --k;
                        }
                        list[k] = uint2(e.y, walk - 1);
                    } else if (e.y < list[0].x) {  // the highest goes out
                        k = 0;
                        [loop] while (k + 1 < kMost && list[k + 1].x > e.y) {
                            list[k] = list[k + 1];
                            ++k;
                        }
                        list[k] = uint2(e.y, walk - 1);
                    }
                }
                walk = e.x & 0x7FFFFFFF;
            }
            if (n == 0) break;
            more = n == kMost;
            seen = list[0].x + 1;
        }
        uint entry = list[--n].y;
        uint4 e = Entries[entry];
        if ((e.y & 0x3FFF) != batch) {
            batch = e.y & 0x3FFF;
            load_batch(batch);
            gp = f_scale > 1 ? ip / f_scale : ip;
        }
        bool passed = (e.x >> 31) != 0;
        if (!z_fails(e.z, depth)) {
            uint m = f_fbmask;
            bool refused = false;
            if (!passed && f_afail == 3) m |= 0xFF000000u;
            if (m != 0xFFFFFFFFu || flag(128)) {
                uint o = blend_exact(int4(e.w & 255, (e.w >> 8) & 255, (e.w >> 16) & 255, e.w >> 24), uint4(colour & 255, (colour >> 8) & 255, (colour >> 16) & 255, colour >> 24), gp, m, refused);
                if (!refused && (passed || (f_afail & 1) != 0)) colour = o;
            }
            if (!refused && f_zwrite != 0 && (passed || f_afail == 2)) depth = f_zformat == 1 ? (depth & 0xFF000000u) | e.z : e.z;
        }
    }
    if (colour != before) Rov[ip] = colour;
    if (depth != before_z) RovZ[ip] = depth;
}
#endif
#endif

#ifndef ORDERED
PSOut ps_main(VSOut i) {
    PSOut o;
    int2 ip = int2(i.pos.xy);
    int2 gp;
    bool passed;
    float2 at_px = on_gs(ip);
    float3 w = f_rect != 0 ? float3(1, 0, 0) : weights(i, at_px);
#ifndef CARDS_DEPTH  // set for AMD's cards: their driver (32.0.13018) loses the depth of some draws, all of it, when the shader puts one out
    float depth = float(min(depth_at(i, w), uint(f_zmax))) / 4294967296.0;
#endif
    Attr at;
    float2 uv;
    float q;
    place(i, at_px, w, at, uv, q, gp);
    int4 c = shade(at, uv, q, passed);
    int factor = f_csel == 0 ? c.a : int(f_fix);
    if (flag(8192) && factor > 128) discard;
    if (flag(16384) && factor <= 128) discard;
    int3 rgb = c.rgb;
    float f1 = min(float(factor) / 128.0, 1.0);
    if (f_blend == 1) rgb = min((c.rgb * factor) >> 7, 255);
    else if (f_blend == 2) rgb = min(c.rgb + ((c.rgb * factor) >> 7), 255);
    else if (f_blend == 3) rgb = max(c.rgb - ((c.rgb * factor) >> 7), 0);
    else if (f_blend == 7) rgb = min((c.rgb * factor) >> 7, 255);            // Cs*f, the part up to 255
    else if (f_blend == 8) rgb = max(((c.rgb * factor) >> 7) - 255, 0);     // and what is over it
    else if (f_blend == 5) {
        // the destination is read from a copy: the GS's own sum
        bool refused;
        uint v = blend_exact(c, uint4(Dst.Load(int3(ip, 0)) * 255.0 + 0.5), gp, f_fbmask, refused);
        if (refused) discard;
        o.c0 = float4(float(v & 255), float((v >> 8) & 255), float((v >> 16) & 255), float(v >> 24)) / 255.0;
        o.c1 = float4(0, 0, 0, 0);
#ifndef CARDS_DEPTH
        o.depth = depth;
#endif
        return o;
    }
    int oa = c.a & 255;
    if (flag(16)) oa |= 128;
    if (f_framekind == 2) {
        // at a larger scale a 16-bit buffer keeps all eight bits on the card (no dither pattern in blocks, no banding); memory gets five
        if (f_scale == 1) {
            if (flag(32)) rgb = clamp(rgb + dither_of(gp), 0, 255);
            rgb &= 0xF8;
        }
#ifdef SAMPLE_X
        rgb &= 0xF8;
#endif
        oa &= 128;
    }
    o.c0 = float4(float3(rgb), float(oa)) / 255.0;
    if (f_blend == 4) o.c0.rgb = float3(f1, f1, f1);
    o.c1 = float4(f1, f1, f1, f1);
    if (f_blend == 6) {
        // a factor over 1, first step: the destination times what the factor has over 1
        float g = float(factor - 128) / 128.0;
        o.c1 = float4(g, g, g, g);
    }
#ifndef CARDS_DEPTH
    o.depth = depth;
#endif
    return o;
}

// ---- helpers: a rectangle of a target or of the window
struct QuadOut0 {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

// The channel shuffle (native_backend.cpp, try_shuffle): the lower half of each source pixel into the upper half of the frame's pixel at
// the same place in the bytes. f_fbmask: the 16 bits the frame keeps; f_tw, f_th: the frame's and the source's width in pages.
float4 ps_shuffle(QuadOut0 i) : SV_Target0 {
    int2 cp = int2(i.pos.xy);  // the card's pixel; p: the GS pixel it belongs to
    int sc = max(f_scale, 1);
    int2 p = cp / sc;
    int2 sub = cp - p * sc;
    uint q = uint(p.x) / 64 + (uint(p.y) / 32) * uint(f_tw);
    int2 sp = int2(int(q % uint(f_th)) * 64 + (p.x & 63), int(q / uint(f_th)) * 32 + (p.y & 31));
    uint4 s = uint4(Tex.Load(int3(sp * sc + sub, 0)) * 255.0 + 0.5);
    uint4 d = uint4(Dst.Load(int3(cp, 0)) * 255.0 + 0.5);
    uint keep_b = f_fbmask & 255, keep_a = (f_fbmask >> 8) & 255;
    uint b = (d.b & keep_b) | (s.r & ~keep_b & 255);
    uint a = (d.a & keep_a) | (s.g & ~keep_a & 255);
    return float4(float(d.r), float(d.g), float(b), float(a)) / 255.0;
}

struct QuadOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

cbuffer QC : register(b0) {
    float4 q_pos;  // left, top, right, bottom in clip space
    float4 q_uv;   // the same corners in texels (some passes: other numbers, as they say)
};

QuadOut vs_quad(uint id : SV_VertexID) {
    QuadOut o;
    float2 t = float2(id & 1, id >> 1);
    o.pos = float4(lerp(q_pos.x, q_pos.z, t.x), lerp(q_pos.y, q_pos.w, t.y), 0.0, 1.0);
    o.uv = float2(lerp(q_uv.x, q_uv.z, t.x), lerp(q_uv.y, q_uv.w, t.y));
    return o;
}

Texture2D<float> DepthTex : register(t0);
Texture2D<uint> UintTex : register(t0);
SamplerState LinearSampler : register(s0);
Texture2D<uint2> Lut : register(t1);

// depth of a target as the whole number the GS keeps
// q_uv.x: the card's pixels to a GS pixel in the depth target; the output is one to one
uint ps_depth_out(QuadOut i) : SV_Target0 {
    int sc = max(int(q_uv.x), 1);
    float d = DepthTex.Load(int3(int2(i.pos.xy) * sc + within(sc), 0));
    return uint(min(d * 4294967296.0, 4294967040.0));
}

// The same for a depth buffer of the ordered path, which is a 32-bit whole number in a colour buffer's format.
float4 ps_point_down(QuadOut i) : SV_Target0 {
    int sc = max(int(q_uv.x), 1);
    return Tex.Load(int3(int2(i.pos.xy) * sc + within(sc), 0));
}
float4 ps_number_as_colour(QuadOut i) : SV_Target0 {  // ps_depth_as_colour for it
    int sc = max(int(q_uv.z), 1), from = max(int(q_uv.w), 1);
    int2 cp = int2(i.pos.xy);
    int2 p = cp / sc;
    uint2 at = Lut.Load(int3(p.x & 63, p.y & 31, 0));
    int2 sub = from == sc ? cp - p * sc : within(from);
    return Tex.Load(int3((int2(q_uv.xy) + int2(at)) * from + sub, 0));
}

// and back: a whole number from graphics memory into a depth target
float ps_depth_in(QuadOut i) : SV_Depth {
    uint z = UintTex.Load(int3(int2(i.uv), 0));
    return float(z) * (1.0 / 4294967296.0);
}

float4 ps_show(QuadOut i) : SV_Target0 {
    float2 size;
    Tex.GetDimensions(size.x, size.y);
    // A picture drawn at much more than the window has (PS2_SCALE above it, against jagged edges): the mean of all that lies under this pixel
    float2 per = float2(ddx(i.uv.x), ddy(i.uv.y));
    [branch] if (max(per.x, per.y) > 1.5) {
        int2 n = clamp(int2(ceil(per)), 1, 8);
        float3 sum = float3(0, 0, 0);
        [loop] for (int k = 0; k < n.x * n.y; ++k) sum += Tex.SampleLevel(LinearSampler, (i.uv + per * ((float2(k % n.x, k / n.x) + 0.5) / float2(n) - 0.5)) / size, 0).rgb;
        return float4(sum / float(n.x * n.y), 1.0);
    }
    return float4(Tex.SampleLevel(LinearSampler, i.uv / size, 0).rgb, 1.0);
}

float4 ps_overlay(QuadOut i) : SV_Target0 {
    float2 size;
    Tex.GetDimensions(size.x, size.y);
    return Tex.SampleLevel(LinearSampler, i.uv / size, 0);
}

// A page of a depth buffer as the colours the same bytes are in a 32-bit colour buffer (the two layouts order a page's blocks differently).
// Lut: for a pixel of the colour page, the pixel of the depth page at the same bytes. q_uv.xy: the depth page's corner.
// Work of the kind the pixels of a race bring, to time the card with (native_backend.cpp, fitting_scale): nothing uses the picture
float4 ps_measure(QuadOut i) : SV_Target0 {
    uint a = uint(i.pos.x) * 0x9E3779B1u + uint(i.pos.y);
    float f = i.uv.x, g = i.uv.y;
    [loop] for (int k = 0; k < 24; ++k) {
        float h = f * g + 0.37, w = floor(h);
        f = h - w, g = g * 0.93 + f;
        uint c = (a >> 7) & 0xFF00FF, d = uint(w * 16.0) & 255;
        a = ((c * d + 0x800080) >> 8 & 0xFF00FF) + a * 5 + 1;
    }
    return float4(f, g, float(a & 255) / 255.0, 1.0);
}
// Whole rows of pages of a 32-bit colour buffer from another one, or (q_uv.w = 1) from a depth buffer, which has the pixels of a page in another
// order: the bytes at the same addresses, however wide the two are. q_uv.x: how many pages this buffer begins after the other; y: the pages in
// a row here + 64 * there; z: the card's pixels to a GS pixel here + 16 * there
float4 ps_pages(QuadOut i) : SV_Target0 {
    int here = int(q_uv.y) & 63, there = int(q_uv.y) >> 6, sc = int(q_uv.z) & 15, from = int(q_uv.z) >> 4, high = q_uv.w >= 2.0 ? 64 : 32;
    int2 cp = int2(i.pos.xy);
    int2 p = cp / sc;
    uint n = uint(p.y / high * here + p.x / 64 + int(q_uv.x)), wide = uint(there);
    int2 at = int2(p.x & 63, p.y & (high - 1));
    if (q_uv.w == 1.0) at = int2(Lut.Load(int3(at, 0)));
    int2 sub = from == sc ? cp - p * sc : within(from);
    return Tex.Load(int3((int2(int(n % wide) * 64, int(n / wide) * high) + at) * from + sub, 0));
}
float4 ps_depth_as_colour(QuadOut i) : SV_Target0 {
    int sc = max(int(q_uv.z), 1), from = max(int(q_uv.w), 1);  // the card's pixels to a GS pixel in the colour buffer and in the depth buffer
    int2 cp = int2(i.pos.xy);
    int2 p = cp / sc;
    uint2 at = Lut.Load(int3(p.x & 63, p.y & 31, 0));
    int2 sub = from == sc ? cp - p * sc : within(from);
    uint z = uint(min(DepthTex.Load(int3((int2(q_uv.xy) + int2(at)) * from + sub, 0)) * 4294967296.0, 4294967040.0));
    return float4(float(z & 255), float((z >> 8) & 255), float((z >> 16) & 255), float(z >> 24)) / 255.0;
}

// A buffer at a larger scale as it is one to one: each GS pixel from the middle of its block (two by two: the mean of the four).
// q_uv.x: the scale.
float4 ps_down(QuadOut i) : SV_Target0 {
    float2 size;
    Tex.GetDimensions(size.x, size.y);
#ifdef SAMPLE_X
    return ps_point_down(i);
#else
    return Tex.SampleLevel(LinearSampler, i.pos.xy * q_uv.x / size, 0);
#endif
}

// One-to-one pixels (from graphics memory) into a buffer at a larger scale: each into its whole block. uv: in those pixels.
float4 ps_up(QuadOut i) : SV_Target0 {
    return Tex.Load(int3(int2(i.uv), 0));
}
#endif
