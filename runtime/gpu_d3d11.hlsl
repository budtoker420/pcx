/* Shaders of the D3D11 back end (gpu_d3d11.c), shader model 5.0.
 *
 * build.bat compiles them with fxc into obj\shaders\*.h when the Windows SDK
 * is present, and always embeds this text (obj\gpu_d3d11_hlsl.h) so the
 * program can compile them at run time with D3DCompile instead.
 *
 * Every VRAM and CLUT read is an integer texel fetch (Load) with wrapped or
 * clamped coordinates: nothing depends on filtering, half-texel rounding or
 * out-of-bounds behaviour, which differ between GPU vendors. The only filtered
 * read is the final scale to the window (ps_blit), clamped to valid texels. */

cbuffer G : register(b0) {
  float2 rt_size; uint scale; uint swap_rb;
  int4 rect;
  uint mask_or; uint depth24; float2 uvscale;
  float4 uvclamp;     /* ps_blit: min.xy, max.xy of the sampled region */
  float4 fill;        /* ps_fill: colour */
};
Texture2D<float4> vram : register(t0);
Texture2D<uint> upl : register(t1);
Texture2D<float4> src : register(t2);
Texture2D<float4> pal : register(t3);   /* CLUT cache copies, one per row (gpu_d3d11.c pal_snapshot) */
Texture2D<float4> tcs : register(t4);   /* texel cache old copies (gpu_d3d11.c hw_tc_save) */
StructuredBuffer<uint2> tct : register(t5);   /* per cache line: tag of the old copy, raster position it ends at */
SamplerState lin : register(s0);

/* Primitives carry, besides the vertex values, the triangle's attribute
   planes with 12 fractional bits (gpu.c gpu_tri_planes, shared with the
   software renderer): ga/gb = d/dx, d/dy of r, g, b, u per native pixel;
   gc = their values at the origin `org` (target pixels); gd = d/dx, d/dy and
   origin value of v, and w = 1 when the planes are valid. They are evaluated
   as gpu.c hires_at() does (sub-pixel centres; the exact native value on
   the top-left sub-pixel of each native pixel), in integers that wrap at 32
   bits as in C, so every GPU gives the same colour and texel; float
   interpolation (the fallback) differs between vendors near texel edges. */
struct VIn { float2 pos : POSITION; uint color : COLOR; float2 uv : TEXCOORD0; uint tex : TEX; uint misc : MISC;
             int2 org : ORG; int4 ga : GA; int4 gb : GB; int4 gc : GC; int4 gd : GD; int4 uvb : UVB; };
/* w is always 1, so linear (noperspective) interpolation is exact and avoids a
   per-pixel divide whose precision is implementation-defined */
struct VOut { float4 pos : SV_Position; noperspective float3 col : COLOR; noperspective float2 uv : TEXCOORD0;
              nointerpolation uint tex : TEX; nointerpolation uint misc : MISC;
              nointerpolation int2 org : ORG; nointerpolation int4 ga : GA; nointerpolation int4 gb : GB;
              nointerpolation int4 gc : GC; nointerpolation int4 gd : GD;
              nointerpolation int4 uvb : UVB; };

VOut vs_prim(VIn i) {
  VOut o;
  /* native integer grid on hi-res pixel centres, relative to the viewport,
     which starts at rect.xy (target pixels) and is rt_size big (powers of two,
     so this is exact) */
  float2 p = i.pos * scale + 0.5 - float2(rect.xy);
  o.pos = float4(p.x / rt_size.x * 2 - 1, 1 - p.y / rt_size.y * 2, 0, 1);
  o.col = float3(i.color & 255, (i.color >> 8) & 255, (i.color >> 16) & 255);
  o.uv = i.uv; o.tex = i.tex; o.misc = i.misc;
  o.org = i.org; o.ga = i.ga; o.gb = i.gb; o.gc = i.gc; o.gd = i.gd; o.uvb = i.uvb;
  return o;
}

struct FOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
FOut vs_full(uint id : SV_VertexID) {
  FOut o; float2 t = float2((id << 1) & 2, id & 2);
  o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t; return o;
}

/* a stored VRAM texel back to the native 16-bit word (5 bits per channel are
   stored as k/31 in 8 bits, far from any rounding boundary) */
uint word16(float4 c) { uint4 q = uint4(round(saturate(c) * float4(31, 31, 31, 1))); return q.r | (q.g << 5) | (q.b << 10) | (q.a << 15); }
uint load16(int2 p) { p = int2(p.x & 1023, p.y & 511); return word16(vram.Load(int3(p * (int)scale, 0))); }

/* a hi-res VRAM coordinate wrapped at the edges (1024 x 512 native pixels
   times the scale, not a power of two at 3x, 5x, 6x, 7x) */
int2 wraph(int2 h) { return int2(uint2(h) % uint2(1024 * scale, 512 * scale)); }

static const int dith[16] = { -4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2 };

/* floor(n / k) per component, exact for any sign */
int4 floordiv(int4 n, uint k) {
  uint4 a = uint4(abs(n)), q = a / k, r = a - q * k;
  return n >= 0 ? int4(q) : -int4(q + (r != 0 ? 1 : 0));
}
/* a plane at target pixel offset d from its origin: see gpu.c hires_at() */
int4 plane(int4 g0, int4 gx, int4 gy, int2 d, bool native) {
  if (native) return g0 + floordiv(gx * d.x + gy * d.y, scale);
  int2 c = 2 * d + 1 - (int)scale;
  return g0 + floordiv(gx * c.x + gy * c.y, 2 * scale);
}

struct POut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
POut ps_prim(VOut i) {
  uint misc = i.misc;
  int2 hp = int2(i.pos.xy);                          /* hi-res pixel, inside the target */
  int2 np = int2(uint2(hp) / scale);
  bool fixedp = i.gd.w != 0;
  int2 d = hp - i.org;
  bool nat = all((uint2(hp) % scale) == 0);          /* the native sample of its block */
  int4 at = plane(i.gc, i.ga, i.gb, d, nat);          /* r, g, b, u (20.12) */
  int atv = plane(i.gd.zzzz, i.gd.xxxx, i.gd.yyyy, d, nat).x;   /* v */
  /* the up-scaled sub-texel always comes from the sub-pixel centre */
  int2 atc = int2(plane(i.gc, i.ga, i.gb, d, false).w, plane(i.gd.zzzz, i.gd.xxxx, i.gd.yyyy, d, false).x);
  float3 col = fixedp ? float3(at.xyz >> 12) : floor(i.col + 0.001);
  bool textured = (misc & 1) != 0, raw = (misc & 2) != 0, dither = (misc & 4) != 0, semi = (misc & 16) != 0;
  uint pss = (misc >> 6) & 3, smode = (misc >> 29) & 3, mask = (misc >> 3) & 1;
  float3 c; bool ps = semi;
  if ((misc & 32) && (word16(vram.Load(int3(wraph(hp), 0))) & 0x8000)) discard;   /* mask check */
  if (textured) {
    int2 uvi; uint2 frac16;
    if (fixedp) {
      /* up-scaled sub-pixels stay within the vertices' u, v range, as in
         gpu.c raster(): past a top or left edge they would fetch a
         neighbouring texel; the native sample is never changed */
      int2 a = int2(at.w, atv);
      if (!nat) a = clamp(a, i.uvb.xy, i.uvb.zw);
      uvi = a >> 12; frac16 = (uint2(clamp(atc, i.uvb.xy, i.uvb.zw)) & 0xFFF) << 4;
    }
    else {
      float2 uvb = i.uv + 1.0 / 512;
      float2 fl = floor(uvb);
      uvi = int2(fl); frac16 = min(uint2(saturate(uvb - fl) * 65536), 65535);
    }
    uint twmx = (misc >> 8) & 31, twmy = (misc >> 13) & 31, twox = (misc >> 18) & 31, twoy = (misc >> 23) & 31;
    uint u = (((uint)uvi.x & ~(twmx * 8)) | ((twox & twmx) * 8)) & 255;
    uint v = (((uint)uvi.y & ~(twmy * 8)) | ((twoy & twmy) * 8)) & 255;
    uint tpx = (i.tex & 15) * 64, tpy = ((i.tex >> 4) & 1) * 256, depth = (i.tex >> 5) & 3;
    uint slot = (i.tex >> 7) & 0x7FFF;               /* the cached palette */
    /* the VRAM word holding the texel; with a texel cache table (gpu.c
       tex_word) it may come from the cache's old copy of its line */
    int2 a = int2((tpx + (depth == 0 ? u >> 2 : depth == 1 ? u >> 1 : u)) & 1023, (tpy + v) & 511);
    bool old = false; int2 cp = int2(0, 0);
    if (misc & (1u << 28)) {
      bool four = depth == 0;
      uint l = four ? (((uint)a.x >> 2) & 3) | (((uint)a.y & 63) << 2) : (((uint)a.x >> 2) & 7) | (((uint)a.y & 31) << 3);
      uint2 e = tct[l];
      old = e.x == (((uint)a.y << 10) | ((uint)a.x & ~3u)) && ((((uint)np.y) << 10) | (uint)np.x) < e.y;
      cp = int2(a.x & (four ? 15 : 31), a.y & (four ? 63 : 31));
    }
    uint t;
    if (depth < 2) {
      uint w = old ? word16(tcs.Load(int3(cp * (int)scale, 0))) : load16(a);
      uint idx = depth == 0 ? (w >> ((u & 3) * 4)) & 15 : (w >> ((u & 1) * 8)) & 255;
      t = word16(pal.Load(int3(idx * scale, slot, 0)));
    }
    else {  /* 15-bit: the up-scaled texel keeps rendered textures sharp */
      uint2 sub = (frac16 * scale) >> 16;           /* sub-texel of the up-scaled texture */
      if (old) t = word16(tcs.Load(int3(cp * (int)scale + int2(sub), 0)));
      else {
        int2 h = int2(a.x * scale + sub.x, a.y * scale + sub.y);
        t = word16(vram.Load(int3(wraph(h), 0)));
      }
    }
    if (t == 0) discard;
    ps = semi && (t & 0x8000) != 0;
    float3 tc = float3(t & 31, (t >> 5) & 31, (t >> 10) & 31) * 8;
    c = raw ? tc : floor(tc * col / 128);
    mask |= t >> 15;
  } else c = col;
  if (dither && !(textured && raw)) c += dith[(np.y & 3) * 4 + (np.x & 3)];
  c = clamp(c, 0, 255);
  float3 c5 = floor(c / 8) / 31;
  if (pss == 1 && ps) discard;      /* opaque texels only */
  if (pss >= 2 && !ps) discard;     /* subtract passes: semi-transparent pixels only */
  POut o;
  o.c0 = float4(c5, mask); o.c1 = float4(0, 0, 0, 0);
  /* B/2 + F/2 rounds down on the PlayStation. Pass 0 blends to (B+F)/2, which
     can sit on a .5 step whose rounding would depend on the GPU's blend
     precision; pass 3 (reverse subtract) then takes a quarter step off, so
     every stored value is a quarter step from the nearest boundary and reads
     back as floor((B+F)/2) on any GPU */
  if (pss == 3) { o.c0.rgb = 0.25 / 31; return o; }
  if (ps && pss != 2) {             /* dual-source blend: dst * c1 + c0 */
    if (smode == 0) { o.c0.rgb = c5 * 0.5; o.c1 = float4(0.5, 0.5, 0.5, 0); }
    else if (smode == 1) { o.c1 = float4(1, 1, 1, 0); }
    else if (smode == 3) { o.c0.rgb = floor(c5 * 31 / 4) / 31; o.c1 = float4(1, 1, 1, 0); }   /* B + F/4, F/4 rounded down */
  }
  return o;
}

/* mask_or: bit 15 forces the mask bit on written pixels (GP0(E6h) bit 0);
   bit 16 leaves pixels whose mask bit is set (E6h bit 1), read from the
   texture copy of VRAM, which is current when this flag is used */
bool masked(int2 hp) { return (mask_or & 0x10000) && (word16(vram.Load(int3(hp, 0))) & 0x8000); }

float4 ps_upload(float4 pos : SV_Position) : SV_Target0 {
  int2 hp = int2(pos.xy), np = int2(uint2(hp) / scale);
  if (masked(hp)) discard;
  uint w = (upl.Load(int3(np.x & 1023, np.y & 511, 0)) & 0xFFFF) | (mask_or & 0x8000);
  return float4(float3(w & 31, (w >> 5) & 31, (w >> 10) & 31) / 31, (w >> 15) & 1);
}

/* VRAM to VRAM copy: rect.xy = source - destination (native pixels); the
   source is a snapshot of VRAM in `src`, read texel for texel with the
   coordinates wrapped at the VRAM edges as on the PlayStation */
float4 ps_copy(float4 pos : SV_Position) : SV_Target0 {
  int2 hp = int2(pos.xy), np = int2(uint2(hp) / scale), sub = hp - np * (int)scale;
  if (masked(hp)) discard;
  int2 sp = int2((np.x + rect.x) & 1023, (np.y + rect.y) & 511) * (int)scale + sub;
  float4 c = src.Load(int3(sp, 0));
  if (mask_or & 0x8000) c.a = 1;
  return c;
}

uint ps_readback(float4 pos : SV_Position) : SV_Target0 { return load16(int2(pos.xy)); }

float4 ps_display(float4 pos : SV_Position) : SV_Target0 {
  int2 p = int2(pos.xy);
  if (depth24) {
    int y = (rect.y + p.y) & 511; int bx = rect.x * 2 + p.x * 3;
    uint w = load16(int2((bx >> 1) & 1023, y)) | (load16(int2(((bx >> 1) + 1) & 1023, y)) << 16);
    uint sh = (bx & 1) * 8;
    return float4((w >> sh) & 255, (w >> (sh + 8)) & 255, (w >> (sh + 16)) & 255, 255) / 255;
  }
  int2 h = wraph(int2(rect.x * (int)scale + p.x, rect.y * (int)scale + p.y));
  float3 c5 = round(saturate(vram.Load(int3(h, 0)).rgb) * 31);
  return float4((c5 * 8 + floor(c5 / 4)) / 255, 1);
}

float4 ps_blit(FOut i) : SV_Target0 {
  float3 c = src.Sample(lin, clamp(i.uv * uvscale, uvclamp.xy, uvclamp.zw)).rgb;
  return float4(swap_rb ? c.bgr : c, 1);
}

float4 ps_fill(float4 pos : SV_Position) : SV_Target0 { return fill; }
