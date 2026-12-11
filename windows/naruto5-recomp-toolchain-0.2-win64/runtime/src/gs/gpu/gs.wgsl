struct Params {
    v: array<vec4<u32>, 16>,
}

@group(0) @binding(0) var<storage, read_write> vram: array<atomic<u32>>;
@group(0) @binding(1) var<storage, read> tables: array<u32>;
@group(0) @binding(2) var<uniform> params: Params;
@group(0) @binding(3) var<storage, read> data: array<u32>;
@group(0) @binding(4) var<storage, read_write> clut: array<u32>;
@group(0) @binding(5) var<storage, read_write> scratch: array<u32>;
@group(0) @binding(6) var<storage, read> cache: array<u32>;
@group(0) @binding(7) var<storage, read_write> decoded: array<u32>;
// PS2_HIDE_SHADOW_HOLES: per-native-pixel coverage of the body pass, used to
// skip the untextured self-shadow hull where the body has no geometry.
@group(0) @binding(8) var<storage, read_write> cover: array<atomic<u32>>;

override SCALE: u32 = 1u;
// Specialisation switches (pipeline-overridable constants). The bicubic and the
// per-pixel texture-coordinate modes are large code blocks whose registers are
// allocated for the whole raster entry point even when disabled at run time:
// keeping them compiled in cut the raster through-put by ~2.4x (register
// pressure), so the host compiles a pipeline with them only when the settings
// actually ask for them.
override SMOOTH: u32 = 0u;
override TEXPIX: u32 = 0u;

const PSMCT32: u32 = 0x00u;
const PSMCT24: u32 = 0x01u;
const PSMCT16: u32 = 0x02u;
const PSMCT16S: u32 = 0x0Au;
const PSMT8: u32 = 0x13u;
const PSMT4: u32 = 0x14u;
const PSMT8H: u32 = 0x1Bu;
const PSMT4HL: u32 = 0x24u;
const PSMT4HH: u32 = 0x2Cu;
const PSMZ32: u32 = 0x30u;
const PSMZ24: u32 = 0x31u;
const PSMZ16: u32 = 0x32u;
const PSMZ16S: u32 = 0x3Au;

const T_OFF32: u32 = 0u;
const T_OFFZ32: u32 = 2048u;
const T_OFF16: u32 = 4096u;
const T_OFF16S: u32 = 8192u;
const T_OFFZ16: u32 = 12288u;
const T_OFFZ16S: u32 = 16384u;
const T_OFF8: u32 = 20480u;
const T_OFF4: u32 = 28672u;

const CLUT_ENTRIES: u32 = 512u;

fn prm(i: u32) -> u32 {
    return params.v[i / 4u][i % 4u];
}

struct Loc {
    word: u32,
    shift: u32,
    mask: u32,
}

fn page_addr(bp: u32, bw: u32, x: u32, y: u32, pw: u32, ph: u32) -> u32 {
    let per_row = max(1u, bw * 64u / pw);
    return bp * 256u + ((x / pw) + (y / ph) * per_row) * 8192u;
}

fn locate(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> Loc {
    var a = 0u;
    var shift = 0u;
    var mask = 0xFFFFFFFFu;
    switch psm {
        case 0x30u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFFZ32 + (y & 31u) * 64u + (x & 63u)];
        }
        case 0x31u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFFZ32 + (y & 31u) * 64u + (x & 63u)];
            mask = 0xFFFFFFu;
        }
        case 0x01u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            mask = 0xFFFFFFu;
        }
        case 0x02u {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFF16 + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x0Au {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFF16S + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x32u {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFFZ16 + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x3Au {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFFZ16S + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x13u {
            a = page_addr(bp, bw, x, y, 128u, 64u) + tables[T_OFF8 + (y & 63u) * 128u + (x & 127u)];
            shift = (a & 3u) * 8u;
            mask = 0xFFu;
        }
        case 0x14u {
            let n = tables[T_OFF4 + (y & 127u) * 128u + (x & 127u)];
            a = page_addr(bp, bw, x, y, 128u, 128u) + n / 2u;
            shift = (a & 3u) * 8u + (n & 1u) * 4u;
            mask = 0xFu;
        }
        case 0x1Bu {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            shift = 24u;
            mask = 0xFFu;
        }
        case 0x24u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            shift = 24u;
            mask = 0xFu;
        }
        case 0x2Cu {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            shift = 28u;
            mask = 0xFu;
        }
        default {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
        }
    }
    return Loc((a & 0x3FFFFFu) >> 2u, shift, mask);
}

struct Fmt {
    base: u32,
    per_row: u32,
    table: u32,
    bits: u32,
    mask: u32,
}

fn fmt_of(psm: u32, bp: u32, bw: u32) -> Fmt {
    var pws = 6u;
    var phs = 5u;
    var table = T_OFF32;
    var amask = 0u;
    var nbit = 0u;
    var fixed = 0u;
    var mask = 0xFFFFFFFFu;
    switch psm {
        case 0x30u {
            table = T_OFFZ32;
        }
        case 0x31u {
            table = T_OFFZ32;
            mask = 0xFFFFFFu;
        }
        case 0x01u {
            mask = 0xFFFFFFu;
        }
        case 0x02u {
            phs = 6u;
            table = T_OFF16;
            amask = 2u;
            mask = 0xFFFFu;
        }
        case 0x0Au {
            phs = 6u;
            table = T_OFF16S;
            amask = 2u;
            mask = 0xFFFFu;
        }
        case 0x32u {
            phs = 6u;
            table = T_OFFZ16;
            amask = 2u;
            mask = 0xFFFFu;
        }
        case 0x3Au {
            phs = 6u;
            table = T_OFFZ16S;
            amask = 2u;
            mask = 0xFFFFu;
        }
        case 0x13u {
            pws = 7u;
            phs = 6u;
            table = T_OFF8;
            amask = 3u;
            mask = 0xFFu;
        }
        case 0x14u {
            pws = 7u;
            phs = 7u;
            table = T_OFF4;
            amask = 3u;
            nbit = 1u;
            mask = 0xFu;
        }
        case 0x1Bu {
            fixed = 24u;
            mask = 0xFFu;
        }
        case 0x24u {
            fixed = 24u;
            mask = 0xFu;
        }
        case 0x2Cu {
            fixed = 28u;
            mask = 0xFu;
        }
        default {
        }
    }
    return Fmt(bp * 256u, max(1u, (bw * 64u) >> pws), table, pws | (phs << 4u) | (amask << 8u) | (nbit << 10u) | (fixed << 11u), mask);
}

fn addr(f: Fmt, x: u32, y: u32) -> Loc {
    let pws = f.bits & 15u;
    let phs = (f.bits >> 4u) & 15u;
    let amask = (f.bits >> 8u) & 3u;
    let nbit = (f.bits >> 10u) & 1u;
    let n = tables[f.table + ((y & ((1u << phs) - 1u)) << pws) + (x & ((1u << pws) - 1u))];
    let a = f.base + ((x >> pws) + (y >> phs) * f.per_row) * 8192u + (n >> nbit);
    return Loc((a & 0x3FFFFFu) >> 2u, (f.bits >> 11u) + (a & amask) * 8u + (n & nbit) * 4u, f.mask);
}

fn load_at(l: Loc, k: u32) -> u32 {
    return (atomicLoad(&vram[l.word * SCALE * SCALE + k]) >> l.shift) & l.mask;
}

fn read_sample(psm: u32, bp: u32, bw: u32, x: u32, y: u32, k: u32) -> u32 {
    let l = locate(psm, bp, bw, x, y);
    return (atomicLoad(&vram[l.word * SCALE * SCALE + k]) >> l.shift) & l.mask;
}

fn read_pixel(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> u32 {
    return read_sample(psm, bp, bw, x, y, 0u);
}

fn store(l: Loc, k: u32, value: u32) {
    let w = l.word * SCALE * SCALE + k;
    if (l.mask == 0xFFFFFFFFu) {
        atomicStore(&vram[w], value);
        return;
    }
    atomicAnd(&vram[w], ~(l.mask << l.shift));
    atomicOr(&vram[w], (value & l.mask) << l.shift);
}

fn write_sample(psm: u32, bp: u32, bw: u32, x: u32, y: u32, k: u32, value: u32) {
    store(locate(psm, bp, bw, x, y), k, value);
}

fn write_pixel(psm: u32, bp: u32, bw: u32, x: u32, y: u32, value: u32, replicate: bool) {
    let l = locate(psm, bp, bw, x, y);
    if (replicate) {
        for (var k = 0u; k < SCALE * SCALE; k = k + 1u) {
            store(l, k, value);
        }
    } else {
        // Uploaded (CPU-side) texels are native data: the decode pass reads
        // subtexel 0 only (see decode()), so writing the other SCALE^2-1
        // copies is pure work. Rendered texels still use write_sample().
        store(l, 0u, value);
    }
}

fn bits_at(offset: u32, bit: u32, count: u32) -> u32 {
    let w = offset + bit / 32u;
    let s = bit % 32u;
    var v = data[w] >> s;
    if (s + count > 32u) {
        v = v | (data[w + 1u] << (32u - s));
    }
    if (count == 32u) {
        return v;
    }
    return v & ((1u << count) - 1u);
}

fn cache_bits_at(offset: u32, bit: u32, count: u32) -> u32 {
    let w = offset + bit / 32u;
    let s = bit % 32u;
    var v = cache[w] >> s;
    if (s + count > 32u) {
        v = v | (cache[w + 1u] << (32u - s));
    }
    if (count == 32u) {
        return v;
    }
    return v & ((1u << count) - 1u);
}


@compute @workgroup_size(64)
fn upload(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) {
        return;
    }
    let records = prm(0u);
    var lo = 0u;
    var hi = prm(1u);
    while (hi - lo > 1u) {
        let mid = (lo + hi) / 2u;
        if (data[records + mid * 12u + 11u] <= i) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    let r = records + lo * 12u;
    let k = i - data[r + 11u];
    let rrw = data[r + 5u];
    let p = data[r + 6u] + k;
    let x = (data[r + 3u] + p % rrw) & 0x7FFu;
    let y = (data[r + 4u] + p / rrw) & 0x7FFu;
    let bpp = data[r + 10u] & 0xFFu;
    var v = 0u;
    if ((data[r + 10u] & 0x80000000u) != 0u) {
        v = cache_bits_at(data[r + 8u], data[r + 9u] + k * bpp, bpp);
    } else {
        v = bits_at(data[r + 8u], data[r + 9u] + k * bpp, bpp);
    }
    write_pixel(data[r + 2u], data[r], data[r + 1u], x, y, v, prm(3u) == 0u);
}

@compute @workgroup_size(64)
fn copy_read(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    let w = prm(5u);
    let n = SCALE * SCALE;
    if (i >= w * prm(6u) * n) {
        return;
    }
    let pixel = i / n;
    let x = (prm(3u) + pixel % w) & 0x7FFu;
    let y = (prm(4u) + pixel / w) & 0x7FFu;
    scratch[i] = read_sample(prm(2u), prm(0u), prm(1u), x, y, i % n);
}

@compute @workgroup_size(64)
fn copy_write(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    let w = prm(5u);
    let h = prm(6u);
    let n = SCALE * SCALE;
    if (i >= w * h * n) {
        return;
    }
    let dir = prm(7u);
    let k = i % n;
    let x = (i / n) % w;
    let y = (i / n) / w;
    var sx = x;
    var sy = y;
    if ((dir & 1u) != 0u) {
        sx = w - 1u - x;
    }
    if ((dir & 2u) != 0u) {
        sy = h - 1u - y;
    }
    write_sample(prm(2u), prm(0u), prm(1u), (prm(3u) + x) & 0x7FFu, (prm(4u) + y) & 0x7FFu, k, scratch[(sy * w + sx) * n + k]);
}

@compute @workgroup_size(256)
fn load_clut(@builtin(local_invocation_index) k: u32) {
    let count = prm(1u);
    for (var n = 0u; n < count; n = n + 1u) {
        let r = prm(0u) + n * 12u;
        let src = data[r] * CLUT_ENTRIES;
        let dst = data[r + 1u] * CLUT_ENTRIES;
        clut[dst + k] = clut[src + k];
        clut[dst + k + 256u] = clut[src + k + 256u];
        storageBarrier();
        let cbp = data[r + 2u];
        let cpsm = data[r + 3u];
        let csm = data[r + 4u];
        let csa = data[r + 5u];
        let eight = data[r + 6u] != 0u;
        var entries = 16u;
        if (eight) {
            entries = 256u;
        }
        if (k < entries) {
            if (csm != 0u) {
                clut[dst + ((csa * 16u + k) & 511u)] = read_pixel(cpsm, cbp, data[r + 7u], data[r + 8u] * 16u + k, data[r + 9u]);
            } else {
                var x = k & 7u;
                var y = k >> 3u;
                var slot = ((csa & 15u) * 16u + k) & 255u;
                if (eight) {
                    let j = (k & ~0x18u) | ((k & 0x08u) << 1u) | ((k & 0x10u) >> 1u);
                    x = j & 15u;
                    y = j >> 4u;
                    slot = k;
                }
                clut[dst + slot] = read_pixel(cpsm, cbp, 1u, x, y);
            }
        }
        storageBarrier();
    }
}

fn mix_rgba(a: u32, b: u32) -> u32 {
    var out = 0u;
    for (var sh = 0u; sh < 32u; sh = sh + 8u) {
        out = out | (((((a >> sh) & 0xFFu) + ((b >> sh) & 0xFFu)) / 2u) << sh);
    }
    return out;
}

@compute @workgroup_size(8, 8)
fn display(@builtin(global_invocation_id) gid: vec3<u32>) {
    let w = prm(5u) * SCALE;
    let h = prm(6u) * SCALE;
    if (gid.x >= w || gid.y >= h) {
        return;
    }
    let psm = prm(2u);
    let mode = prm(7u);
    let blend_fields = (prm(9u) & 0x100u) != 0u;
    let native_y = gid.y / SCALE;
    var sy = native_y;          // source line inside the framebuffer (native units)
    var sub = gid.y % SCALE;    // sub-line inside the scaled framebuffer
    if (mode == 1u) {
        // FFMD: the buffer is a half-height field, stretch it back to full height.
        sy = native_y / 2u;
    } else if (mode == 2u) {
        // Interlaced frame: show a single field (every other line, doubled).
        sy = (native_y & ~1u) + (prm(9u) & 1u);
    }
    var c: u32;
    if (mode == 2u && blend_fields) {
        // Blend: average the two fields of the same frame (no temporal jitter,
        // no weave combing; the fields are one line apart).
        let base = native_y & ~1u;
        let a = read_sample(psm, prm(0u), prm(1u), prm(3u) + gid.x / SCALE, prm(4u) + base, sub * SCALE + gid.x % SCALE);
        let b = read_sample(psm, prm(0u), prm(1u), prm(3u) + gid.x / SCALE, prm(4u) + base + 1u, sub * SCALE + gid.x % SCALE);
        c = mix_rgba(a, b);
    } else {
        c = read_sample(psm, prm(0u), prm(1u), prm(3u) + gid.x / SCALE, prm(4u) + sy, sub * SCALE + gid.x % SCALE);
    }
    if (psm == PSMCT16 || psm == PSMCT16S) {
        c = ((c & 0x1Fu) << 3u) | ((c & 0x3E0u) << 6u) | ((c & 0x7C00u) << 9u);
    }
    scratch[prm(8u) + gid.y * w + gid.x] = c | 0xFF000000u;
}

struct Setup {
    flags: u32,
    fbp: u32,
    fbw: u32,
    fpsm: u32,
    fbmsk: u32,
    zbp: u32,
    zpsm: u32,
    modes: u32,
    aref: u32,
    fix: u32,
    scax0: i32,
    scax1: i32,
    scay0: i32,
    scay1: i32,
    tbp: u32,
    tbw: u32,
    tpsm: u32,
    tw: u32,
    th: u32,
    cpsm: u32,
    csa: u32,
    minu: u32,
    maxu: u32,
    minv: u32,
    maxv: u32,
    ta0: u32,
    ta1: u32,
    fogcol: u32,
    clut: u32,
    zmax: u32,
    dec: u32,
    // Texel rect the draw actually samples (packed). 0xFFFF means "no clamp":
    // clamping stops the bilinear tap at a sprite's border from pulling in the
    // neighbouring atlas texels, which is what draws the bright rim around 2D
    // elements once the image is supersampled.
    rect0: u32,
    rect1: u32,
    atst: u32,
    aref_gs: u32,
    alpha_reg: u32,
    cover: u32,
    tf: Fmt,
    ff: Fmt,
    zf: Fmt,
}

const F_IIP: u32 = 1u;
const F_TME: u32 = 2u;
const F_FGE: u32 = 4u;
const F_ABE: u32 = 8u;
const F_FST: u32 = 16u;
const F_ZMSK: u32 = 32u;
const F_ATE: u32 = 64u;
const F_DATE: u32 = 128u;
const F_DATM: u32 = 256u;
const F_ZTE: u32 = 512u;
const F_PABE: u32 = 1024u;
const F_COLCLAMP: u32 = 2048u;
const F_FBA: u32 = 4096u;
// PS2_FBA_ALPHA: store the GS fixed 0x80 alpha in 32-bit framebuffers when FBA=0.
const F_FBA_FIX: u32 = 1048576u;
const F_TCC: u32 = 8192u;
const F_BILINEAR: u32 = 16384u;
const F_AEM: u32 = 32768u;
// Host-selected native texel grid for render targets that are replicated
// SCALE x SCALE in VRAM (minimap, save effect). Bit 17 of Setup.flags.
const F_NATIVE: u32 = 131072u;
// Framebuffer-sourced texture: sprites sample at the pixel centre (the texels
// are centred on the native pixels), not at the pixel edge.
const F_RT_CENTRE: u32 = 262144u;
// Framebuffer-sourced texture: average the 2x2 sub-texels around the texel
// centre (PS2_RT_SOFT). The glow pass minifies the framebuffer, and a single
// bilinear tap there leaves a hard-edged copy of the frame.
const F_RT_AVG: u32 = 524288u;
// PS2_RT_SHIFT diagnostic: apply prm(15) as an extra texel offset.
const F_RT_SHIFT: u32 = 2097152u;
// PS2_RT_DIM diagnostic: scale the composite alpha by prm(16).
const F_RT_DIM: u32 = 4194304u;
// Half-pixel offset for framebuffer-sourced draws (PCSX2 halfPixelOffset).
const F_HPO: u32 = 8388608u;
// PS2_NATIVE_TGT: this draw renders into a post-effect (downscale) target. The
// target must hold ONE sample per native texel (PCSX2 nativeScaling=2), so the
// colour is evaluated at the native pixel centre and replicated to all
// sub-texels.
const F_NATIVE_TGT: u32 = 16777216u;
// Native-texel bilinear step (PS2_BILIN_STEP_TBP): blend between native texel
// CENTRES, one sample per texel. Restores the save effect / minimap look.
const F_NATIVE_STEP: u32 = 33554432u;
// PS2_SHADOW_FADE: drop the black shadow overlay while the body is fading in.
const F_NO_SHADOW: u32 = 67108864u;
// PS2_SHADOW_BIAS: push the self-shadow pass towards the far plane.
const F_ZBIAS: u32 = 134217728u;
// PS2_SHADOW_ZLESS: inverted depth test for the shadow pass (diagnostic).
const F_ZLESS: u32 = 268435456u;
// PS2_OUTLINE_BIAS: push the untextured toon-outline hull back in depth by
// prm(23)/256 of z (see gpu.cpp).
const F_ZSHIFT: u32 = 536870912u;
// PS2_OUTLINE_ALPHA: cap the blend alpha of the untextured self-shadow hull.
const F_A044CAP: u32 = 1073741824u;
// PS2_TEX_SMOOTH: widen the tent filter for magnified perspective draws
// (small world text/cloth textures); the 2D/HUD layer keeps the crisp path.
const F_TEX_SMOOTH: u32 = 65536u;
const F_NCOV: u32 = 2147483648u;

fn load_setup(at: u32) -> Setup {
    var s: Setup;
    s.flags = data[at];
    s.fbp = data[at + 1u];
    s.fbw = data[at + 2u];
    s.fpsm = data[at + 3u];
    s.fbmsk = data[at + 4u];
    s.zbp = data[at + 5u];
    s.zpsm = data[at + 6u];
    s.modes = data[at + 7u];
    s.aref = data[at + 8u];
    s.fix = data[at + 9u];
    s.scax0 = i32(data[at + 10u] & 0xFFFFu);
    s.scax1 = i32(data[at + 10u] >> 16u);
    s.scay0 = i32(data[at + 11u] & 0xFFFFu);
    s.scay1 = i32(data[at + 11u] >> 16u);
    s.tbp = data[at + 12u];
    s.tbw = data[at + 13u];
    s.tpsm = data[at + 14u];
    s.tw = data[at + 15u] & 0xFFu;
    s.th = data[at + 15u] >> 8u;
    s.cpsm = data[at + 16u];
    s.csa = data[at + 17u];
    s.minu = data[at + 18u] & 0xFFFFu;
    s.maxu = data[at + 18u] >> 16u;
    s.minv = data[at + 19u] & 0xFFFFu;
    s.maxv = data[at + 19u] >> 16u;
    s.ta0 = data[at + 20u] & 0xFFu;
    s.ta1 = (data[at + 20u] >> 8u) & 0xFFu;
    s.fogcol = data[at + 21u];
    s.clut = data[at + 22u];
    s.zmax = data[at + 23u];
    s.dec = data[at + 24u];
    s.rect0 = data[at + 25u];
    s.rect1 = data[at + 26u];
    s.atst = data[at + 27u];
    s.aref_gs = data[at + 28u];
    s.alpha_reg = data[at + 29u];
    s.cover = data[at + 30u];
    s.tf = fmt_of(s.tpsm, s.tbp, s.tbw);
    s.ff = fmt_of(s.fpsm, s.fbp, s.fbw);
    s.zf = fmt_of(s.zpsm, s.zbp, s.fbw);
    return s;
}

fn has(s: Setup, f: u32) -> bool {
    return (s.flags & f) != 0u;
}

fn mode(s: Setup, shift: u32, bits: u32) -> u32 {
    return (s.modes >> shift) & ((1u << bits) - 1u);
}

fn clamp255(v: i32) -> i32 {
    return clamp(v, 0, 255);
}

fn expand16(c: u32, s: Setup) -> u32 {
    let r = (c & 0x1Fu) << 3u;
    let g = ((c >> 5u) & 0x1Fu) << 3u;
    let b = ((c >> 10u) & 0x1Fu) << 3u;
    var a = s.ta0;
    if ((c & 0x8000u) != 0u) {
        a = s.ta1;
    } else if (has(s, F_AEM) && (c & 0x7FFFu) == 0u) {
        a = 0u;
    }
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

fn wrap_coord(v: i32, size: i32, m: u32, mn: u32, mx: u32) -> i32 {
    switch m {
        case 0u {
            return v & (size - 1);
        }
        case 1u {
            return clamp(v, 0, size - 1);
        }
        case 2u {
            return clamp(v, i32(mn), i32(mx));
        }
        default {
            return i32((u32(v) & mn) | mx);
        }
    }
}

fn texel_x(s: Setup, xi: i32) -> u32 {
    // FMV strips are 64x512 (tw=6, th=9) drawn 1:1. Their right edge must clamp
    // to the strip's last texel; with REPEAT the bilinear tap wraps to the next
    // strip (texel 0), showing a vertical seam every strip boundary at >1x.
    var m = mode(s, 24u, 2u);
    if (s.tw == 6u && s.th == 9u) { m = 1u; }
    return u32(wrap_coord(xi, 1 << s.tw, m, s.minu, s.maxu));
}

fn texel_y(s: Setup, yi: i32) -> u32 {
    var m = mode(s, 26u, 2u);
    if (s.tw == 6u && s.th == 9u) { m = 1u; }
    return u32(wrap_coord(yi, 1 << s.th, m, s.minv, s.maxv));
}

var<private> snapshot_lo: u32 = 0u;
var<private> snapshot_hi: u32 = 0u;

fn load_texel(l: Loc, k: u32) -> u32 {
    if (l.word >= snapshot_lo && l.word < snapshot_hi) {
        return (scratch[(l.word - snapshot_lo) * SCALE * SCALE + k] >> l.shift) & l.mask;
    }
    return load_at(l, k);
}

fn fetch(s: Setup, xi: i32, yi: i32, k: u32) -> u32 {
    var x = i32(texel_x(s, xi));
    var y = i32(texel_y(s, yi));
    if (s.rect0 != 0xFFFFFFFFu) {
        let x0 = i32(s.rect0 & 0xFFFFu);
        let y0 = i32(s.rect0 >> 16u);
        let x1 = i32(s.rect1 & 0xFFFFu);
        let y1 = i32(s.rect1 >> 16u);
        x = clamp(x, x0, max(x0, x1));
        y = clamp(y, y0, max(y0, y1));
    }
    if (s.dec != 0xFFFFFFFFu) {
        return decoded[s.dec + (u32(y) << s.tw) + u32(x)];
    }
    return convert(s, load_texel(addr(s.tf, u32(x), u32(y)), k));
}

fn convert(s: Setup, raw: u32) -> u32 {
    switch s.tpsm {
        case 0x00u, 0x30u {
            return raw;
        }
        case 0x01u, 0x31u {
            var a = s.ta0;
            if (has(s, F_AEM) && (raw & 0xFFFFFFu) == 0u) {
                a = 0u;
            }
            return (raw & 0xFFFFFFu) | (a << 24u);
        }
        case 0x02u, 0x0Au, 0x32u, 0x3Au {
            return expand16(raw, s);
        }
        case 0x13u, 0x1Bu {
            let e = clut[s.clut * CLUT_ENTRIES + (raw & 255u)];
            if (s.cpsm == PSMCT32 || s.cpsm == PSMCT24) {
                return e;
            }
            return expand16(e, s);
        }
        case 0x14u, 0x24u, 0x2Cu {
            let e = clut[s.clut * CLUT_ENTRIES + (((s.csa & 15u) * 16u + (raw & 15u)) & 511u)];
            if (s.cpsm == PSMCT32 || s.cpsm == PSMCT24) {
                return e;
            }
            return expand16(e, s);
        }
        default {
            return raw;
        }
    }
}

// --- texture sampling domain (PS2_TEX_GRID, default "sub") -------------------
// The VRAM holds SCALE x SCALE sub-texels per native pixel (see load_at/store),
// so a position in the supersampled domain maps to (native texel, k):
//   native = floor(pos / SCALE), k = (pos mod SCALE) in [0, SCALE)
// Integer floor division (b > 0), so negative taps used by bilinear and by the
// repeat wrap behave the same as the native path.
// One floor-division per axis: returns (native texel index, sub index). The
// remainder is derived from the quotient, so there is no second division and no
// modulo (SCALE is a pipeline override, i.e. a compile-time constant here).
fn sub_coord(v: i32) -> vec2<i32> {
    let n = i32(SCALE);
    var q = v / n;
    var r = v - q * n;
    if (r < 0) {
        q = q - 1;
        r = r + n;
    }
    return vec2<i32>(q, r);
}

// Fetch one sub-texel from an already converted coordinate pair. Wrap/clamp stay
// in the native texel domain (texel_x / texel_y); the sub index is kept within
// the tapped texel.
fn sub_fetch(s: Setup, cx: vec2<i32>, cy: vec2<i32>) -> u32 {
    return fetch(s, cx.x, cy.x, u32(cy.y * i32(SCALE) + cx.y));
}

// Sub-grid sampling is the default; the host selects it via prm 7 (PS2_TEX_GRID,
// "native" disables it) and it applies only to textures read straight out of the
// supersampled VRAM. Decoded textures live in `decoded[]` at native resolution,
// where a sub grid does not exist.
fn sub_grid(s: Setup) -> bool {
    return prm(7u) != 0u && s.dec == 0xFFFFFFFFu;
}
// ---------------------------------------------------------------------------

// One unfiltered texel: used for sprite coverage, where the GS resolves the
// silhouette to whole texels (bilinear alpha is what draws the translucent
// halo around cutscene characters at 2x+).
fn sample_nearest(s: Setup, u: f32, v: f32, k: u32) -> u32 {
    return fetch(s, i32(floor(u)), i32(floor(v)), k);
}

// Average of the SCALE x SCALE sub-texels that make up one native texel.
// A texture produced by draws holds real supersampled data, so filtering one
// sub-texel per sample (the native grid) or interpolating between them per
// sub-pixel (the sub grid) both leave a sub-texel pattern on screen; averaging
// the footprint is the correct reconstruction and matches the console.
fn tap_avg(s: Setup, xi: i32, yi: i32) -> u32 {
    var acc = vec4<u32>(0u);
    for (var k = 0u; k < SCALE * SCALE; k = k + 1u) {
        let t = fetch(s, xi, yi, k);
        acc = acc + vec4<u32>(t & 0xFFu, (t >> 8u) & 0xFFu, (t >> 16u) & 0xFFu, (t >> 24u) & 0xFFu);
    }
    let cnt = SCALE * SCALE;
    return (acc.x / cnt) | ((acc.y / cnt) << 8u) | ((acc.z / cnt) << 16u) | ((acc.w / cnt) << 24u);
}

fn sub_lerp(s: Setup, u: f32, v: f32) -> u32 {
    let x0 = i32(floor(u));
    let y0 = i32(floor(v));
    return blend4(sub_fetch(s, sub_coord(x0), sub_coord(y0)),
                  sub_fetch(s, sub_coord(x0 + 1), sub_coord(y0)),
                  sub_fetch(s, sub_coord(x0), sub_coord(y0 + 1)),
                  sub_fetch(s, sub_coord(x0 + 1), sub_coord(y0 + 1)),
                  u - f32(x0), v - f32(y0));
}

fn avg2(a: u32, b: u32) -> u32 {
    return ((((a & 0xFFu) + (b & 0xFFu)) / 2u))
         | (((((a >> 8u) & 0xFFu) + ((b >> 8u) & 0xFFu)) / 2u) << 8u)
         | (((((a >> 16u) & 0xFFu) + ((b >> 16u) & 0xFFu)) / 2u) << 16u)
         | (((((a >> 24u) & 0xFFu) + ((b >> 24u) & 0xFFu)) / 2u) << 24u);
}

fn tap_avg2(s: Setup, xi: i32, yi: i32) -> u32 {
    // Half-footprint: the 2x2 sub-texels around the native texel centre.
    let c = SCALE / 2u;
    let k0 = c * SCALE + c;
    let k1 = min(c + 1u, SCALE - 1u) * SCALE + min(c + 1u, SCALE - 1u);
    let a = fetch(s, xi, yi, k0);
    let b = fetch(s, xi, yi, k1);
    return (((a & 0xFFu) + (b & 0xFFu)) / 2u) | ((((a >> 8u) & 0xFFu) + ((b >> 8u) & 0xFFu)) / 2u << 8u)
         | ((((a >> 16u) & 0xFFu) + ((b >> 16u) & 0xFFu)) / 2u << 16u)
         | ((((a >> 24u) & 0xFFu) + ((b >> 24u) & 0xFFu)) / 2u << 24u);
}

fn sample_core(s: Setup, uin: f32, vin: f32, k: u32) -> u32 {
    if (has(s, F_NATIVE_STEP)) {
        // Bilinear on the native texel grid: four taps at the centres of the
        // native texels (the centre sub-texel represents each of them).
        let nu = uin - 0.5;
        let nv = vin - 0.5;
        let x0 = i32(floor(nu));
        let y0 = i32(floor(nv));
        let kk = 0u;
        return blend4(fetch(s, x0, y0, kk), fetch(s, x0 + 1, y0, kk),
                      fetch(s, x0, y0 + 1, kk), fetch(s, x0 + 1, y0 + 1, kk),
                      nu - f32(x0), nv - f32(y0));
    }
    // Minified render-target source (PCSX2 m_downscale_source): average the
    // whole native texel footprint so the glow layer is a proper downscale
    // instead of one aliased tap.
    if (has(s, F_RT_AVG)) {
        let u = uin - 0.5;
        let v = vin - 0.5;
        let x0 = i32(floor(u));
        let y0 = i32(floor(v));
        return blend4(tap_avg(s, x0, y0), tap_avg(s, x0 + 1, y0),
                      tap_avg(s, x0, y0 + 1), tap_avg(s, x0 + 1, y0 + 1),
                      u - f32(x0), v - f32(y0));
    }
    if (!has(s, F_NATIVE) && sub_grid(s)) {
        let n = f32(SCALE);
        if (!has(s, F_BILINEAR)) {
            return sub_fetch(s, sub_coord(i32(floor(uin * n))), sub_coord(i32(floor(vin * n))));
        }
        // Bilinear on the sub-texel grid: sub-texel m has its centre at
        // (m + 0.5) / SCALE in native texel units, so the filter position is
        // u * SCALE - 0.5 (with SCALE == 1 this is exactly the native path).
        let u = uin * n - 0.5;
        let v = vin * n - 0.5;
        return sub_lerp(s, u, v);
    }
    // Textures that are read straight out of VRAM are supersampled (SCALE x
    // SCALE sub-texels per pixel). The sub-texel has to follow the *texture*
    // coordinate: reusing the destination pixel's sub-texel samples the
    // neighbouring sub-texel whenever the mapping is shifted or scaled, which
    // makes each texel look split in two. Decoded/clutted textures are native
    // resolution, where kk == k.
    var kk = k;
    if (s.dec == 0xFFFFFFFFu) {
        let ku = u32(clamp(floor(fract(uin) * f32(SCALE)), 0.0, f32(SCALE - 1u)));
        let kv = u32(clamp(floor(fract(vin) * f32(SCALE)), 0.0, f32(SCALE - 1u)));
        kk = kv * SCALE + ku;
    }
    if (!has(s, F_BILINEAR)) {
        return fetch(s, i32(floor(uin)), i32(floor(vin)), kk);
    }
    let u = uin - 0.5;
    let v = vin - 0.5;
    let x0 = i32(floor(u));
    let y0 = i32(floor(v));
    return blend4(fetch(s, x0, y0, kk), fetch(s, x0 + 1, y0, kk), fetch(s, x0, y0 + 1, kk), fetch(s, x0 + 1, y0 + 1, kk), u - f32(x0), v - f32(y0));
}

fn sample(s: Setup, uin: f32, vin: f32, k: u32) -> u32 {
    // PS2_TEX_SMOOTH=<0..1>: bicubic (Catmull-Rom) reconstruction for magnified
    // small world textures. The in-game banners/signs are 1-texel raster art;
    // at 2x+ bilinear keeps their staircases and a tent just blurs them.
    // Catmull-Rom rounds the staircase while keeping the stroke edges crisp.
    // 0 = plain GS bilinear. The host only flags small perspective draws with
    // textures <=64 px wide, so the HUD/body atlas/1:1 layers are untouched.
    if (SMOOTH == 0u) {
        return sample_core(s, uin, vin, k);
    }
    let strength = clamp(bitcast<f32>(prm(26u)), 0.0, 1.0);
    if (strength <= 0.0 || !has(s, F_TEX_SMOOTH)) {
        return sample_core(s, uin, vin, k);
    }
    let u = uin - 0.5;
    let v = vin - 0.5;
    let x0 = i32(floor(u));
    let y0 = i32(floor(v));
    let fx = u - f32(x0);
    let fy = v - f32(y0);
    let fx2 = fx * fx;
    let fx3 = fx2 * fx;
    let fy2 = fy * fy;
    let fy3 = fy2 * fy;
    let wx = 0.5 * vec4<f32>(-fx3 + 2.0 * fx2 - fx,
                             3.0 * fx3 - 5.0 * fx2 + 2.0,
                            -3.0 * fx3 + 4.0 * fx2 + fx,
                             fx3 - fx2);
    let wy = 0.5 * vec4<f32>(-fy3 + 2.0 * fy2 - fy,
                             3.0 * fy3 - 5.0 * fy2 + 2.0,
                            -3.0 * fy3 + 4.0 * fy2 + fy,
                             fy3 - fy2);
    let w0 = wx.x; let w1 = wx.y; let w2 = wx.z; let w3 = wx.w;
    let h0 = wy.x; let h1 = wy.y; let h2 = wy.z; let h3 = wy.w;
    let kk = (SCALE / 2u) * SCALE + SCALE / 2u;
    let plain = !has(s, F_TCC) || prm(17u) != 0u;
    var acc = vec4<f32>(0.0);
    var acca = 0.0;
    for (var j = 0; j < 4; j = j + 1) {
        var row = vec4<f32>(0.0);
        let c0 = fetch(s, x0 - 1, y0 + j - 1, kk);
        let c1 = fetch(s, x0, y0 + j - 1, kk);
        let c2 = fetch(s, x0 + 1, y0 + j - 1, kk);
        let c3 = fetch(s, x0 + 2, y0 + j - 1, kk);
        let v0 = vec4<f32>(f32(c0 & 0xFFu), f32((c0 >> 8u) & 0xFFu), f32((c0 >> 16u) & 0xFFu), f32(c0 >> 24u));
        let v1 = vec4<f32>(f32(c1 & 0xFFu), f32((c1 >> 8u) & 0xFFu), f32((c1 >> 16u) & 0xFFu), f32(c1 >> 24u));
        let v2 = vec4<f32>(f32(c2 & 0xFFu), f32((c2 >> 8u) & 0xFFu), f32((c2 >> 16u) & 0xFFu), f32(c2 >> 24u));
        let v3 = vec4<f32>(f32(c3 & 0xFFu), f32((c3 >> 8u) & 0xFFu), f32((c3 >> 16u) & 0xFFu), f32(c3 >> 24u));
        let hh = select(select(select(h3, h2, j < 3), h1, j < 2), h0, j < 1);
        if (plain) {
            row = v0 * w0 + v1 * w1 + v2 * w2 + v3 * w3;
            acc = acc + row * hh;
        } else {
            // Alpha-premultiplied: keeps the RGB of transparent texels from
            // bleeding around cut-out sprites (same idea as blend4).
            let a0 = v0.w * (1.0 / 255.0);
            let a1 = v1.w * (1.0 / 255.0);
            let a2 = v2.w * (1.0 / 255.0);
            let a3 = v3.w * (1.0 / 255.0);
            row = (vec4<f32>(v0.xyz, 1.0) * a0 * w0 + vec4<f32>(v1.xyz, 1.0) * a1 * w1
                 + vec4<f32>(v2.xyz, 1.0) * a2 * w2 + vec4<f32>(v3.xyz, 1.0) * a3 * w3);
            acc = acc + row * hh;
            acca = acca + (a0 * w0 + a1 * w1 + a2 * w2 + a3 * w3) * hh;
        }
    }
    if (!plain) {
        if (abs(acca) < 1e-5) {
            // Fully transparent footprint: no colour and no coverage. (Using 1
            // here would turn the sprite's transparent background opaque.)
            acc = vec4<f32>(0.0);
        } else {
            acc = vec4<f32>(acc.x / acca, acc.y / acca, acc.z / acca, acca * 255.0);
        }
    }
    let bicubic = (u32(clamp(acc.x + 0.5, 0.0, 255.0)))
                | (u32(clamp(acc.y + 0.5, 0.0, 255.0)) << 8u)
                | (u32(clamp(acc.z + 0.5, 0.0, 255.0)) << 16u)
                | (u32(clamp(acc.w + 0.5, 0.0, 255.0)) << 24u);
    if (strength >= 1.0) {
        return bicubic;
    }
    let base = sample_core(s, uin, vin, k);
    var out = 0u;
    for (var sh = 0u; sh < 32u; sh = sh + 8u) {
        let a = f32((base >> sh) & 0xFFu);
        let b = f32((bicubic >> sh) & 0xFFu);
        out = out | (u32(clamp(a + (b - a) * strength + 0.5, 0.0, 255.0)) << sh);
    }
    return out;
}

fn blend4(c00: u32, c10: u32, c01: u32, c11: u32, fx: f32, fy: f32) -> u32 {
    // Filter the colour premultiplied by alpha. The GS interpolates RGB and A
    // independently, so the RGB of the transparent texels around a sprite bleeds
    // into its border; at 1x that is a single pixel, but at 2x+ it draws a wide
    // bright "ghost" outline. Weighting the colour by each tap's alpha removes
    // the bleed and leaves the alpha ramp (and the blend) untouched. Textures
    // without an alpha channel (TCC=0) keep the plain bilinear result.
    let w00 = (1.0 - fx) * (1.0 - fy);
    let w10 = fx * (1.0 - fy);
    let w01 = (1.0 - fx) * fy;
    let w11 = fx * fy;
    let a00 = f32((c00 >> 24u) & 0xFFu);
    let a10 = f32((c10 >> 24u) & 0xFFu);
    let a01 = f32((c01 >> 24u) & 0xFFu);
    let a11 = f32((c11 >> 24u) & 0xFFu);
    let asum = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;
    // PS2_BLEND4=plain restores the GS behaviour (channels interpolated
    // independently, no alpha weighting).
    let plain = prm(17u) != 0u;
    // One reciprocal for the three colour channels instead of one divide per
    // channel (this is the per-texel path used by the whole scene).
    let inv_asum = 1.0 / asum;
    var out = 0u;
    for (var ch = 0u; ch < 32u; ch = ch + 8u) {
        let a = f32((c00 >> ch) & 0xFFu);
        let b = f32((c10 >> ch) & 0xFFu);
        let c = f32((c01 >> ch) & 0xFFu);
        let d = f32((c11 >> ch) & 0xFFu);
        let top = a + (b - a) * fx;
        let bottom = c + (d - c) * fx;
        var v = top + (bottom - top) * fy;
        if (ch < 24u && asum > 0.0 && !plain) {
            let pa = a * a00;
            let pb = b * a10;
            let pc = c * a01;
            let pd = d * a11;
            let ptop = pa + (pb - pa) * fx;
            let pbottom = pc + (pd - pc) * fx;
            v = (ptop + (pbottom - ptop) * fy) * inv_asum;
        }
        out = out | (u32(clamp(v + 0.5, 0.0, 255.0)) << ch);
    }
    return out;
}

fn read_frame(s: Setup, l: Loc, k: u32) -> u32 {
    let raw = load_at(l, k);
    switch s.fpsm {
        case 0x01u {
            return raw | 0x80000000u;
        }
        case 0x02u, 0x0Au {
            var a = 0u;
            if ((raw & 0x8000u) != 0u) {
                a = 0x80000000u;
            }
            return ((raw & 0x1Fu) << 3u) | (((raw >> 5u) & 0x1Fu) << 11u) | (((raw >> 10u) & 0x1Fu) << 19u) | a;
        }
        default {
            return raw;
        }
    }
}

fn pack16(v: u32) -> u32 {
    var a = 0u;
    if ((v & 0x80000000u) != 0u) {
        a = 0x8000u;
    }
    return ((v >> 3u) & 0x1Fu) | (((v >> 11u) & 0x1Fu) << 5u) | (((v >> 19u) & 0x1Fu) << 10u) | a;
}

fn write_frame(s: Setup, l: Loc, k: u32, c: u32, mask: u32) {
    switch s.fpsm {
        case 0x02u, 0x0Au {
            let old = load_at(l, k);
            var m16 = pack16(mask);
            if ((mask & 0x80000000u) != 0u) {
                m16 = m16 | 0x8000u;
            }
            store(l, k, (pack16(c) & ~m16) | (old & m16));
        }
        case 0x01u {
            let l32 = Loc(l.word, 0u, 0xFFFFFFFFu);
            let old = load_at(l32, k);
            let m = mask | 0xFF000000u;
            store(l32, k, (c & ~m) | (old & m));
        }
        default {
            var v = c;
            if (mask != 0u) {
                let old = load_at(l, k);
                v = (c & ~mask) | (old & mask);
            }
            store(l, k, v);
        }
    }
}

struct Attr {
    r: f32,
    g: f32,
    b: f32,
    a: f32,
    s: f32,
    t: f32,
    q: f32,
    f: f32,
    // Texture coordinate at the pixel centre (GS precision), used for the
    // coverage/alpha of sprites; < 0 means "use the sampled texel's alpha".
    cu: f32,
    cv: f32,
    // Native-resolve mode: texture step per native pixel and the sub-pixel's
    // fraction inside the pixel.
    du: f32,
    dv: f32,
    fx: f32,
    fy: f32,
    z: u32,
}

fn cover_at(x: i32, y: i32, fid: u32) -> u32 {
    let cx = clamp(x, 0, 511);
    let cy = clamp(y, 0, 511);
    return select(0u, 1u, atomicLoad(&cover[u32(cy) * 512u + u32(cx)]) == fid);
}

fn plot(s: Setup, x: i32, y: i32, k_in: u32, at: Attr) {
    if (has(s, F_NO_SHADOW)) {
        return;
    }
    if (x < s.scax0 || x > s.scax1 || y < s.scay0 || y > s.scay1) {
        return;
    }
    // PS2_HIDE_SHADOW_HOLES: the untextured self-shadow hull is skipped where
    // the body coverage is empty (3x3 dilation keeps the 1px outline).
    let cover_fid = prm(27u);
    if ((s.cover & 2u) != 0u) {
        var any_cover = 0u;
        for (var dy = -1; dy <= 1; dy = dy + 1) {
            for (var dx = -1; dx <= 1; dx = dx + 1) {
                if (cover_at(x + dx, y + dy, cover_fid) != 0u) {
                    any_cover = 1u;
                }
            }
        }
        if (any_cover == 0u) {
            return;
        }
    }
    // Native-scale target: all sub-texels hold the same sample.
    let k = select(k_in, 0u, has(s, F_NATIVE_TGT));
    // SCANMSK is ignored: the ultimate leaves it set and the Collection layer
    // would keep the previous 3D field on every other line. The game never
    // clears it, so drawing every line matches the intended final image.
    let ux = u32(x);
    let uy = u32(y);
    var z = min(at.z, s.zmax);
    if (has(s, F_ZSHIFT)) {
        z = z - ((z * prm(23u)) >> 8u);
    }
    if (has(s, F_ZBIAS)) {
        let b = prm(22u);
        z = z - min(b, z);
    }
    let fl = addr(s.ff, ux, uy);
    var zl = Loc(0u, 0u, 0u);

    var dst = 0u;
    var have_dst = false;
    if (has(s, F_DATE)) {
        dst = read_frame(s, fl, k);
        have_dst = true;
        if (((dst & 0x80000000u) != 0u) != has(s, F_DATM)) {
            return;
        }
    }

    let zte = has(s, F_ZTE);
    if (zte) {
        let ztst = mode(s, 8u, 2u);
        if (ztst == 0u) {
            return;
        }
        zl = addr(s.zf, ux, uy);
        if (ztst != 1u) {
            let old = load_at(zl, k) & s.zmax;
            // PS2_Z_STRICT: reject coplanar geometry on GEQUAL (see gpu.cpp).
            let strict = prm(20u) != 0u;
            if (has(s, F_ZLESS)) {
                if (z >= old) {
                    return;
                }
            } else if ((ztst == 2u && (select(z < old, z <= old, strict))) ||
                       (ztst == 3u && (select(z <= old, z < old, strict)))) {
                return;
            }
        }
    }

    var r = i32(at.r);
    var g = i32(at.g);
    var b = i32(at.b);
    var a = i32(at.a);
    if (has(s, F_TME)) {
        var u: f32;
        var v: f32;
        if (has(s, F_FST)) {
            u = at.s / 16.0;
            v = at.t / 16.0;
        } else {
            var q = at.q;
            if (q == 0.0) {
                q = 1.0;
            }
            u = at.s / q * f32(1u << s.tw);
            v = at.t / q * f32(1u << s.th);
        }
        var t: u32;
        if (at.du != 0.0 || at.dv != 0.0) {
            // Native scaling: sample the texture once per native pixel (the GS
            // precision) and interpolate between those samples for the
            // sub-pixels. Kills the perl-texel blending that turns 2D art into a
            // halo at 2x+ without making the sprite blocky.
            let c = vec2<f32>(at.cu, at.cv);
            let d = vec2<f32>(at.du, at.dv) * 0.5;
            t = blend4(sample(s, c.x - d.x, c.y - d.y, k), sample(s, c.x + d.x, c.y - d.y, k),
                       sample(s, c.x - d.x, c.y + d.y, k), sample(s, c.x + d.x, c.y + d.y, k),
                       at.fx, at.fy);
        } else {
            t = sample(s, u, v, k);
        }
        let tr = i32(t & 0xFFu);
        let tg = i32((t >> 8u) & 0xFFu);
        let tb = i32((t >> 16u) & 0xFFu);
        var ta = i32(t >> 24u);
        // Sprite coverage uses the nearest texel's alpha. PSMCT24 / PSMZ24 have
        // no alpha channel: the GS uses TEXA there, and the stored high byte is
        // leftover VRAM (for this game's shadow mask it holds the dither of an
        // unrelated upload, which turned the soft shadow into stipple dots).
        if (at.cu >= 0.0 && s.tpsm != 0x01u && s.tpsm != 0x31u) {
            ta = i32(sample_nearest(s, at.cu, at.cv, k) >> 24u);
        }
        let tcc = has(s, F_TCC);
        switch mode(s, 20u, 2u) {
            case 0u {
                r = clamp255((tr * r) >> 7u);
                g = clamp255((tg * g) >> 7u);
                b = clamp255((tb * b) >> 7u);
                if (tcc) {
                    a = clamp255((ta * a) >> 7u);
                }
            }
            case 1u {
                r = tr;
                g = tg;
                b = tb;
                if (tcc) {
                    a = ta;
                }
            }
            case 2u {
                r = clamp255(((tr * r) >> 7u) + a);
                g = clamp255(((tg * g) >> 7u) + a);
                b = clamp255(((tb * b) >> 7u) + a);
                if (tcc) {
                    a = clamp255(ta + a);
                }
            }
            default {
                r = clamp255(((tr * r) >> 7u) + a);
                g = clamp255(((tg * g) >> 7u) + a);
                b = clamp255(((tb * b) >> 7u) + a);
                if (tcc) {
                    a = ta;
                }
            }
        }
    }
    if (has(s, F_FGE)) {
        let f = i32(at.f);
        let fr = i32(s.fogcol & 0xFFu);
        let fg = i32((s.fogcol >> 8u) & 0xFFu);
        let fb = i32((s.fogcol >> 16u) & 0xFFu);
        r = (f * r + (255 - f) * fr) >> 8u;
        g = (f * g + (255 - f) * fg) >> 8u;
        b = (f * b + (255 - f) * fb) >> 8u;
    }

    if (has(s, F_A044CAP)) {
        let cap = prm(25u);
        if (cap != 0u) {
            a = min(a, i32(cap));
        }
    }
    var write_fb = true;
    var write_z = !has(s, F_ZMSK);
    var write_alpha = true;
    // ATST=NEVER + AFAIL=KEEP on a depth-tested draw: the GS never writes it.
    // 2D/HUD draws use ZTST=ALWAYS and keep the legacy behaviour.
    if ((prm(21u) == 3u || (prm(21u) == 4u && (a & 0xFF) < 0x40) ||
         (prm(21u) == 5u && !has(s, F_TME)) ||
         (prm(21u) == 6u && (a & 0xFF) >= 0x40) ||
         (prm(21u) == 7u)) &&
        (s.atst & 7u) == 0u && ((s.atst >> 11u) & 3u) == 0u &&
        ((s.atst >> 17u) & 3u) != 1u) {
        // GS alpha test ATST=NEVER with AFAIL=KEEP: the pixel is never written.
        // Other AFAIL modes still write the framebuffer on a failed test, so
        // only this combination is a real discard. The game uses it to disable
        // the self-shadow pass that otherwise paints black over NPCs.
        return;
    }
    if (has(s, F_ATE) || prm(21u) == 1u || prm(21u) == 2u) {
        let fixed = prm(21u) == 1u;
        let av = u32(a);
        let atst = select(mode(s, 0u, 3u), s.atst & 7u, fixed);
        let aref = select(s.aref, s.aref_gs, fixed);
        var ok = false;
        switch atst {
            case 0u {
                ok = false;
            }
            case 1u {
                ok = true;
            }
            case 2u {
                ok = av < aref;
            }
            case 3u {
                ok = av <= aref;
            }
            case 4u {
                ok = av == aref;
            }
            case 5u {
                ok = av >= aref;
            }
            case 6u {
                ok = av > aref;
            }
            default {
                ok = av != aref;
            }
        }
        if (!ok) {
            switch mode(s, 4u, 2u) {
                case 0u {
                    return;
                }
                case 1u {
                    write_z = false;
                }
                case 2u {
                    write_fb = false;
                }
                default {
                    write_z = false;
                    write_alpha = false;
                }
            }
        }
    }

    if ((s.cover & 1u) != 0u && write_fb) {
        atomicStore(&cover[u32(y) * 512u + u32(x)], cover_fid);
    }
    if (write_fb && prm(28u) != 0u && s.tbp == (prm(28u) & 0x3FFFu)) {
        // PS2_DEBUG_TBP: bit 30 = paint the source colour (no blend),
        // bit 31 = paint the destination colour. Diagnostic only.
        var dbg = u32(a & 0xFF);
        if ((prm(28u) & 0x40000000u) != 0u) {
            dbg = u32(r) | (u32(g) << 8u) | (u32(b) << 16u) | 0xFF000000u;
        } else if ((prm(28u) & 0x80000000u) != 0u) {
            var dv = dst;
            if (!have_dst) {
                dv = read_frame(s, fl, k);
            }
            dbg = (dv & 0x00FFFFFFu) | 0xFF000000u;
        } else {
            dbg = dbg | (dbg << 8u) | (dbg << 16u) | 0xFF000000u;
        }
        write_frame(s, fl, k, dbg, s.fbmsk);
        return;
    }
    if (write_fb) {
        let colclamp = has(s, F_COLCLAMP);
        if (has(s, F_ABE) && (!has(s, F_PABE) || (a & 0x80) != 0)) {
            if (!have_dst) {
                dst = read_frame(s, fl, k);
            }
            let cd = vec3<i32>(i32(dst & 0xFFu), i32((dst >> 8u) & 0xFFu), i32((dst >> 16u) & 0xFFu));
            let cs = vec3<i32>(r, g, b);
            let ad = i32(dst >> 24u);
            let ba = mode(s, 12u, 2u);
            let bb = mode(s, 14u, 2u);
            let bc = mode(s, 16u, 2u);
            let bd = mode(s, 18u, 2u);
            var cc = i32(s.fix);
            if (bc == 0u) {
                cc = a;
            } else if (bc == 1u) {
                cc = ad;
            }
            if (has(s, F_RT_DIM)) {
                cc = i32(f32(cc) * bitcast<f32>(prm(16u)));
            }
            var av = vec3<i32>(0);
            var bv = vec3<i32>(0);
            var dv = vec3<i32>(0);
            if (ba == 0u) {
                av = cs;
            } else if (ba == 1u) {
                av = cd;
            }
            if (bb == 0u) {
                bv = cs;
            } else if (bb == 1u) {
                bv = cd;
            }
            if (bd == 0u) {
                dv = cs;
            } else if (bd == 1u) {
                dv = cd;
            }
            var o = (((av - bv) * cc) >> vec3<u32>(7u)) + dv;
            if (colclamp) {
                o = clamp(o, vec3<i32>(0), vec3<i32>(255));
            } else {
                o = o & vec3<i32>(0xFF);
            }
            r = o.x;
            g = o.y;
            b = o.z;
        } else if (!colclamp) {
            r = r & 0xFF;
            g = g & 0xFF;
            b = b & 0xFF;
        }
        var out_a = u32(a & 0xFF);
        if (has(s, F_FBA)) {
            out_a = out_a | 0x80u;
        } else if (has(s, F_FBA_FIX) && s.fpsm == 0x00u) {
            // GS: a 32-bit framebuffer drawn without FBA stores a fixed 0x80 in
            // the alpha channel (PSMCT24 stores 0). The framebuffer alpha is
            // what the glow/composite layers read back, so writing 0xFF there
            // made those layers opaque and washed out the image.
            out_a = 0x80u;
        }
        var mask = s.fbmsk;
        if (!write_alpha) {
            mask = mask | 0xFF000000u;
        }
        let colour = u32(r) | (u32(g) << 8u) | (u32(b) << 16u) | (out_a << 24u);
        if (has(s, F_NATIVE_TGT)) {
            // Native-scale target: ONE sample per native texel, replicated to
            // all sub-texels. The replication is deferred to a small pass
            // (fn replicate) so the per-fragment cost stays at one write.
            write_frame(s, fl, 0u, colour, mask);
        } else {
            write_frame(s, fl, k, colour, mask);
        }
    }
    if (write_z && zte) {
        store(zl, k, z);
    }
}

const PRIM_WORDS: u32 = 28u;
const SETUP_WORDS: u32 = 31u;

fn fat(i: u32) -> f32 {
    return bitcast<f32>(data[i]);
}

fn vertex_attr(p: u32, n: u32) -> vec4<f32> {
    let c = data[p + 12u + n];
    return vec4<f32>(f32(c & 0xFFu), f32((c >> 8u) & 0xFFu), f32((c >> 16u) & 0xFFu), f32(c >> 24u));
}

fn vertex_tex(p: u32, n: u32) -> vec4<f32> {
    return vec4<f32>(fat(p + 15u + n * 3u), fat(p + 16u + n * 3u), fat(p + 17u + n * 3u), f32((data[p + 11u] >> (n * 8u)) & 0xFFu));
}

fn z_at(p: u32, d: f32) -> u32 {
    let z0 = data[p + 24u];
    // PS2_Z_ROUND: round to the nearest integer instead of flooring.
    let step = select(floor(d), round(d), prm(18u) != 0u);
    if (step >= 0.0) {
        return z0 + u32(min(step, f32(0xFFFFFFFFu - z0)));
    }
    return z0 - u32(min(-step, f32(z0)));
}

fn fast_len(x: f32, y: f32) -> f32 {
    let ax = abs(x);
    let ay = abs(y);
    return max(ax, ay) + 0.5 * min(ax, ay);
}

fn edge_in_bary(w: f32, scale: f32, inclusive: u32) -> bool {
    // Compare in barycentric units: eps_px * (|inv| * edge_length) is the
    // threshold that corresponds to `eps` pixels from the edge. This avoids
    // the three per-fragment divisions of the distance form.
    let e0 = bitcast<f32>(prm(24u));
    let eps = select(0.02, e0, e0 > 0.0);
    let e = eps * scale;
    return w > e || (w >= -e && w <= e && inclusive != 0u);
}

fn edge_in(d: f32, inclusive: u32) -> bool {
    // `d` is the signed distance from the sample point to the edge, in native
    // pixels (positive inside). The GS rasterizes on its 1/16 sub-pixel grid:
    // triangle edges are exact there, so a shared edge belongs to exactly one
    // of the two triangles (top-left rule). A float barycentric loses that
    // exactness and both triangles round to a different sign at the edge,
    // which either opens a sub-pixel crack (the background shows through) or
    // double-covers the edge (the blended passes get brighter).
    //
    // The distance form keeps the comparison meaningful: the two triangles of
    // a shared edge evaluate distances that are exact negatives of each other
    // (same edge vector, negated normal), so `eps` only has to absorb the
    // float rounding of the dot product (well under 1/1000 px). Keeping the
    // band this small means we close the cracks without overlapping the
    // alpha-blended passes.
    let e = bitcast<f32>(prm(24u));
    let eps = select(0.02, e, e > 0.0);
    return d > eps || (d >= -eps && d <= eps && inclusive != 0u);
}

fn tex_coord(s: Setup, tc: vec4<f32>) -> vec2<f32> {
    if (has(s, F_FST)) {
        return vec2<f32>(tc.x / 16.0, tc.y / 16.0);
    }
    var q = tc.z;
    if (q == 0.0) {
        q = 1.0;
    }
    return vec2<f32>(tc.x / q * f32(1u << s.tw), tc.y / q * f32(1u << s.th));
}

fn shade_at(p: u32, s: Setup, x: i32, y: i32, k: u32, px_in: f32, py_in: f32) {
    // PS2_HALF_PIXEL: PCSX2's halfPixelOffset hack shifts the geometry of the
    // draws that read a render target (post effects) by half a pixel.
    let hpo = select(bitcast<f32>(prm(16u)), 0.0, !has(s, F_HPO));
    // Native pixel coverage: the GS has no sub-pixel precision, so a primitive
    // whose screen footprint is one native pixel must cover the whole pixel.
    // F_NCOV evaluates coverage at the pixel centre and still writes every
    // sub-texel (the point-cloud shadow of this game would otherwise leave gaps
    // between its 1-px dots at scale > 1).
    let native = has(s, F_NATIVE_TGT) || has(s, F_NCOV);
    let px = select(px_in + hpo, f32(x) + 0.5, native);
    let py = select(py_in + hpo, f32(y) + 0.5, native);
    let kind = data[p + 1u];
    var at: Attr;
    switch kind {
        case 0u {
            let x0 = fat(p + 4u);
            let y0 = fat(p + 5u);
            let x1 = fat(p + 6u);
            let y1 = fat(p + 7u);
            let x2 = fat(p + 8u);
            let y2 = fat(p + 9u);
            let inv = fat(p + 10u);
            // Triangles sample at the pixel centre (this is what the reference
            // (PCSX2) does; the "index" variant below was tried in Etapa B and
            // moved the render away from it). PS2_TRI_UV=index re-enables that
            // experiment for A/B; the default is the pixel centre.
            let tri_index = prm(9u) != 0u;
            var sx = select(px, px - 0.5, tri_index);
            var sy = select(py, py - 0.5, tri_index);
            if (TEXPIX != 0u && prm(12u) == 4u) {
                sx = (floor(sx * 2.0) + 0.5) * 0.5;
                sy = (floor(sy * 2.0) + 0.5) * 0.5;
            }
            let w0 = ((x1 - sx) * (y2 - sy) - (x2 - sx) * (y1 - sy)) * inv;
            let w1 = ((x2 - sx) * (y0 - sy) - (x0 - sx) * (y2 - sy)) * inv;
            let c2 = ((x0 - sx) * (y1 - sy) - (x1 - sx) * (y0 - sy)) * inv;
            let inclusive = data[p + 27u];
            // Convert the barycentric coverage to signed pixel distances. The
            // barycentric is twice the triangle area normalised by the total
            // area; dividing by |inv|*edge_length yields the distance from the
            // sample point to that edge, in native pixels.
            // Edge length without a sqrt: the octagonal approximation
            // max + min/2 is within ~6% of the Euclidean length, which is far
            // below the 1/50 px tolerance of the top-left band and avoids
            // three square roots per fragment.
            let s0 = abs(inv) * max(fast_len(x2 - x1, y2 - y1), 1e-6);
            let s1 = abs(inv) * max(fast_len(x0 - x2, y0 - y2), 1e-6);
            let s2 = abs(inv) * max(fast_len(x1 - x0, y1 - y0), 1e-6);
            if (!edge_in_bary(w0, s0, inclusive & 1u) || !edge_in_bary(w1, s1, inclusive & 2u) || !edge_in_bary(c2, s2, inclusive & 4u)) {
                return;
            }
            let w2 = 1.0 - w0 - w1;
            let c = vertex_attr(p, 0u) * w0 + vertex_attr(p, 1u) * w1 + vertex_attr(p, 2u) * w2;
            var t = vertex_tex(p, 0u) * w0 + vertex_tex(p, 1u) * w1 + vertex_tex(p, 2u) * w2;
            var centre = vec2<f32>(-1.0, -1.0);
            if (TEXPIX != 0u && (prm(12u) == 1u || prm(12u) == 3u || prm(12u) == 6u)) {
                let gx = f32(x) + 0.5;
                let gy = f32(y) + 0.5;
                let g0 = ((x1 - gx) * (y2 - gy) - (x2 - gx) * (y1 - gy)) * inv;
                let g1 = ((x2 - gx) * (y0 - gy) - (x0 - gx) * (y2 - gy)) * inv;
                let g2 = 1.0 - g0 - g1;
                let tc = vertex_tex(p, 0u) * g0 + vertex_tex(p, 1u) * g1 + vertex_tex(p, 2u) * g2;
                if (prm(12u) == 1u || prm(12u) == 6u) {
                    // GS precision: the texture coordinate is evaluated once per
                    // native pixel; the colour keeps the sub-pixel smoothness.
                    t = tc;
                } else {
                    // Hybrid: smooth colour, GS-precision coverage.
                    centre = tex_coord(s, tc);
                }
            }
            at = Attr(c.x, c.y, c.z, c.w, t.x, t.y, t.z, t.w, centre.x, centre.y, 0.0, 0.0, 0.0, 0.0, z_at(p, fat(p + 25u) * w1 + fat(p + 26u) * w2));
        }
        case 1u {
            let x0 = fat(p + 4u);
            let y0 = fat(p + 5u);
            let dx = fat(p + 6u);
            let dy = fat(p + 7u);
            let a = vertex_tex(p, 0u);
            let b = vertex_tex(p, 1u);
            var du = b.x - a.x;
            var dv = b.y - a.y;
            if (has(s, F_FST)) {
                du = du / 16.0;
                dv = dv / 16.0;
            } else {
                var q = b.z;
                if (q == 0.0) {
                    q = 1.0;
                }
                du = du / q * f32(1u << s.tw);
                dv = dv / q * f32(1u << s.th);
            }
            // Sprite texture coordinates: the GS samples sprites at the pixel
            // index, not at the pixel centre. With the centre convention a 1:1
            // sprite (u = 0.5 .. w+0.5) lands exactly on the texel boundary at
            // its last column, so the bilinear filter pulls in the REPEAT-wrapped
            // texel 0 and every tile edge shows a seam (FMV strips, 64 px apart).
            // prm(8) == 0 (default) uses the GS convention; 1 restores the old
            // centre behaviour.
            // The GS interpolates sprite texcoords from the pixel's top/left
            // edge, not from its centre: at the sub-pixel centre the position
            // is px - 0.5. At SCALE == 1 that is exactly the pixel index (the
            // CPU rasterizer convention), so 1:1 sprites no longer land on the
            // texel boundary; above 1x the sub-pixels still span +/-0.5 texel,
            // so the supersampled detail is preserved.
            // prm(8) == 1 restores the legacy pixel-centre interpolation.
            let leg = prm(8u) != 0u || has(s, F_RT_CENTRE);
            let uoff = bitcast<f32>(prm(13u));
            var ux: f32;
            var uy: f32;
            var covu = -1.0;
            var covv = -1.0;
            if (TEXPIX != 0u && prm(12u) == 6u) {
                // GS texture precision: one texture coordinate per *native*
                // pixel (its centre), which is what the PS2 rasterizer does.
                // The colour stays sub-pixel smooth; only the texel lookup is
                // quantized, so edges keep the supersampling and the texture
                // matches the console (and PCSX2) instead of gaining detail.
                ux = f32(x) + 0.5 + uoff;
                uy = f32(y) + 0.5 + uoff;
                covu = px - 0.5 + uoff;
                covv = py - 0.5 + uoff;
            } else if (TEXPIX != 0u && prm(12u) == 4u) {
                // Middle ground: the texture is sampled twice per pixel instead
                // of once (crisp, blocky) or four times (smooth, wide halo).
                ux = (floor(select(px - 0.5, px, leg) * 2.0) + 0.5) * 0.5;
                uy = (floor(select(py - 0.5, py, leg) * 2.0) + 0.5) * 0.5;
            } else if (TEXPIX != 0u && (prm(12u) == 1u || prm(12u) == 2u)) {
                ux = select(f32(x), f32(x) + 0.5, leg) + uoff;
                uy = select(f32(y), f32(y) + 0.5, leg) + uoff;
            } else {
                ux = select(px - 0.5, px, leg) + uoff;
                uy = select(py - 0.5, py, leg) + uoff;
            }
            // Same filtering decision the GS makes: TEX1.LCM. Snapping 1:1
            // sprites (HUD, icons) or framebuffer-format textures to point
            // sampling made everything look pixelated once the image is
            // enlarged, while the reference (PCSX2) keeps the bilinear filter.
            // Coverage test at the pixel centre, like the GS. Testing the pixel's
            // top-left corner shifts every half-pixel sprite by half a pixel:
            // the first column/row is dropped and the edge pixel becomes half
            // transparent, which is the "drop shadow"/ghost rim seen around 2D
            // elements at 2x+. (PCSX2 exposes the same thing as Half Pixel
            // Offset; with it off the game renders clean.)
            let cx = f32(x) + 0.5;
            let cy = f32(y) + 0.5;
            if (SCALE > 1u && (cx < min(x0, x0 + dx) || cx >= max(x0, x0 + dx) || cy < min(y0, y0 + dy) || cy >= max(y0, y0 + dy))) {
                return;
            }
            var tx = 0.0;
            var ty = 0.0;
            if (dx != 0.0) {
                tx = (ux - x0) / dx;
            }
            if (dy != 0.0) {
                ty = (uy - y0) / dy;
            }
            let c = vertex_attr(p, 1u);
            var centre = vec2<f32>(-1.0, -1.0);
            var step = vec2<f32>(0.0, 0.0);
            var frac = vec2<f32>(0.0, 0.0);
            if (TEXPIX != 0u && prm(12u) == 6u) {
                // Coverage (alpha) still comes from the sub-pixel position, so
                // the sprite silhouette keeps the 5x/6x smoothness.
                var ctx = 0.0;
                var cty = 0.0;
                if (dx != 0.0) { ctx = (covu - x0) / dx; }
                if (dy != 0.0) { cty = (covv - y0) / dy; }
                centre = tex_coord(s, vec4<f32>(a.x + (b.x - a.x) * ctx, a.y + (b.y - a.y) * cty, b.z, b.w));
            }
            if (TEXPIX != 0u && prm(12u) == 5u) {
                let ax = select(f32(x), f32(x) + 0.5, leg);
                let ay = select(f32(y), f32(y) + 0.5, leg);
                var ctx = 0.0;
                var cty = 0.0;
                if (dx != 0.0) { ctx = (ax - x0) / dx; }
                if (dy != 0.0) { cty = (ay - y0) / dy; }
                centre = tex_coord(s, vec4<f32>(a.x + (b.x - a.x) * ctx, a.y + (b.y - a.y) * cty, b.z, b.w));
                // STQ -> texel units before taking the per-pixel step.
                let ta = tex_coord(s, a);
                let tb = tex_coord(s, b);
                if (dx != 0.0) { step.x = (tb.x - ta.x) / abs(dx); }
                if (dy != 0.0) { step.y = (tb.y - ta.y) / abs(dy); }
                frac = vec2<f32>((f32(k % SCALE) + 0.5) / f32(SCALE), (f32(k / SCALE) + 0.5) / f32(SCALE));
            }
            if (TEXPIX != 0u && prm(12u) == 3u) {
                let ax = select(f32(x), f32(x) + 0.5, leg);
                let ay = select(f32(y), f32(y) + 0.5, leg);
                var ctx = 0.0;
                var cty = 0.0;
                if (dx != 0.0) {
                    ctx = (ax - x0) / dx;
                }
                if (dy != 0.0) {
                    cty = (ay - y0) / dy;
                }
                centre = tex_coord(s, vec4<f32>(a.x + (b.x - a.x) * ctx, a.y + (b.y - a.y) * cty, b.z, b.w));
            }
            var su = a.x + (b.x - a.x) * tx;
            var sv = a.y + (b.y - a.y) * ty;
            if (has(s, F_RT_SHIFT)) {
                // ST units are 1/16 texel when FST is set.
                let sh = bitcast<f32>(prm(15u)) * select(16.0, 1.0, !has(s, F_FST));
                su = su + sh;
                sv = sv + sh;
            }
            at = Attr(c.x, c.y, c.z, c.w, su, sv, b.z, b.w,
                      centre.x, centre.y, step.x, step.y, frac.x, frac.y, data[p + 24u]);
        }
        case 2u {
            let x0 = fat(p + 4u);
            let y0 = fat(p + 5u);
            let x1 = fat(p + 6u);
            let y1 = fat(p + 7u);
            let steps = i32(data[p + 8u]);
            let count = max(steps, 1);
            var guess = 0;
            if (abs(x1 - x0) >= abs(y1 - y0)) {
                if (x1 != x0) {
                    guess = i32(round((px - x0) / (x1 - x0) * f32(steps)));
                }
            } else {
                guess = i32(round((py - y0) / (y1 - y0) * f32(steps)));
            }
            var hit = -1;
            for (var k = guess - 1; k <= guess + 1; k = k + 1) {
                if (k < 0 || k >= count || hit >= 0) {
                    continue;
                }
                var t = 0.0;
                if (steps != 0) {
                    t = f32(k) / f32(steps);
                }
                if (i32(round(x0 + (x1 - x0) * t)) == x && i32(round(y0 + (y1 - y0) * t)) == y) {
                    hit = k;
                }
            }
            if (hit < 0) {
                return;
            }
            var t = 0.0;
            if (steps != 0) {
                t = f32(hit) / f32(steps);
            }
            let c = vertex_attr(p, 0u) * (1.0 - t) + vertex_attr(p, 1u) * t;
            let tex = vertex_tex(p, 0u) * (1.0 - t) + vertex_tex(p, 1u) * t;
            at = Attr(c.x, c.y, c.z, c.w, tex.x, tex.y, tex.z, tex.w, -1.0, -1.0, 0.0, 0.0, 0.0, 0.0, z_at(p, fat(p + 25u) * t));
        }
        default {
            if (x != i32(data[p + 4u]) || y != i32(data[p + 5u])) {
                return;
            }
            let c = vertex_attr(p, 0u);
            let t = vertex_tex(p, 0u);
            at = Attr(c.x, c.y, c.z, c.w, t.x, t.y, t.z, t.w, -1.0, -1.0, 0.0, 0.0, 0.0, 0.0, data[p + 24u]);
        }
    }
    plot(s, x, y, k, at);
}

@compute @workgroup_size(64)
fn decode(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) {
        return;
    }
    let s = load_setup(prm(0u));
    let x = i & ((1u << s.tw) - 1u);
    let y = i >> s.tw;
    decoded[prm(1u) + i] = convert(s, load_at(addr(s.tf, x, y), 0u));
}

// PS2_TEX_BLEED: replace 1-2 texel "gutter" lines of a texture copy (already
// decoded into decoded[]) by the bright neighbour on their side. The GS VRAM and
// the CLUT are never modified: only this derived RGBA copy changes.
fn bl_is_dark(c: u32) -> bool {
    return (c & 0xFFu) <= 8u && ((c >> 8u) & 0xFFu) <= 8u && ((c >> 16u) & 0xFFu) <= 8u;
}
fn bl_is_bright(c: u32) -> bool {
    return (c & 0xFFu) > 40u && ((c >> 8u) & 0xFFu) > 40u && ((c >> 16u) & 0xFFu) > 40u;
}
fn bl_at(off: u32, w: i32, h: i32, x: i32, y: i32) -> u32 {
    let cx = clamp(x, 0, w - 1);
    let cy = clamp(y, 0, h - 1);
    return decoded[off + u32(cy * w + cx)];
}
// Length of the dark run through (x,y) along (dx,dy), counting both sides.
fn bl_run(off: u32, w: i32, h: i32, x: i32, y: i32, dx: i32, dy: i32) -> i32 {
    var n = 1;
    var k = 1;
    loop {
        if (k > 24) { break; }
        if (!bl_is_dark(bl_at(off, w, h, x + dx * k, y + dy * k))) { break; }
        n = n + 1; k = k + 1;
    }
    k = 1;
    loop {
        if (k > 24) { break; }
        if (!bl_is_dark(bl_at(off, w, h, x - dx * k, y - dy * k))) { break; }
        n = n + 1; k = k + 1;
    }
    return n;
}

@compute @workgroup_size(64)
fn bleed(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) { return; }
    let s = load_setup(prm(0u));
    let off = prm(1u);
    let dst = prm(3u);
    let w = i32(1u << s.tw);
    let h = i32(1u << s.th);
    let x = i32(i) % w;
    let y = i32(i) / w;
    let c = decoded[off + i];
    decoded[dst + i] = c;
    if (!bl_is_dark(c)) { return; }
    // Fully transparent texels are invisible: replacing them with an opaque
    // neighbour would only grow the silhouette. Leave them alone.
    if ((c >> 24u) == 0u) { return; }
    let up = bl_at(off, w, h, x, y - 1);
    let dn = bl_at(off, w, h, x, y + 1);
    let lf = bl_at(off, w, h, x - 1, y);
    let rt = bl_at(off, w, h, x + 1, y);
    var repl = 0u;
    var thickness = 0;
    // Horizontal gutter (dark line along x): bright above and/or below.
    if (bl_is_bright(up) && bl_is_bright(dn)) { repl = up; thickness = 1; }
    else if (bl_is_bright(up) && bl_is_bright(bl_at(off, w, h, x, y + 2))) { repl = up; thickness = 2; }
    else if (bl_is_bright(dn) && bl_is_bright(bl_at(off, w, h, x, y - 2))) { repl = dn; thickness = 2; }
    // Vertical gutter (dark line along y): bright left and/or right.
    else if (bl_is_bright(lf) && bl_is_bright(rt)) { repl = lf; thickness = 1; }
    else if (bl_is_bright(lf) && bl_is_bright(bl_at(off, w, h, x + 2, y))) { repl = lf; thickness = 2; }
    else if (bl_is_bright(rt) && bl_is_bright(bl_at(off, w, h, x - 2, y))) { repl = rt; thickness = 2; }
    if (thickness == 0) {
        // Isolated 1x1 dark texel fully surrounded by bright: a grid dot, not
        // hair (hair is a larger dark region). Replace by the upper neighbour.
        if (bl_is_bright(up) && bl_is_bright(dn) && bl_is_bright(lf) && bl_is_bright(rt)) {
            decoded[dst + i] = up;
            return;
        }
        // Short dark dash (1-2 texels long) between bright neighbours: the
        // same grid defect, seen as dots on a dither/checkerboard.
        if (bl_is_bright(lf) && bl_is_bright(rt) && bl_run(off, w, h, x, y, 0, 1) <= 2) {
            decoded[dst + i] = lf;
        } else if (bl_is_bright(up) && bl_is_bright(dn) && bl_run(off, w, h, x, y, 1, 0) <= 2) {
            decoded[dst + i] = up;
        }
        return;
    }
    // The gutter must be long enough (hair/outlines are short and thicker).
    let horizontal = bl_is_bright(up) || bl_is_bright(dn);
    let len = select(bl_run(off, w, h, x, y, 0, 1), bl_run(off, w, h, x, y, 1, 0), horizontal);
    if (len < 8) { return; }
    decoded[dst + i] = repl;
}

// PS2_SOFT_TEX: one-shot softening of a decoded 2D text/UI atlas. The glyph
// edges live in a 512x448 atlas (one texel wide), so at 3x+ the bilinear ramp
// is one texel and the text reads as hard/jagged. A separable tent [1 2 1]/4
// over the *decoded native copy* widens that ramp by ~1 texel. Doing it here
// (once per texture) instead of per pixel keeps the raster entry point free of
// the extra registers (that is what made the per-pixel version cost ms/frame).
@compute @workgroup_size(64)
fn soften(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) {
        return;
    }
    let s = load_setup(prm(0u));
    let w = i32(1u << s.tw);
    let h = i32(1u << s.th);
    let x = i32(i) % w;
    let y = i32(i) / w;
    let src = prm(1u);
    let dst = prm(3u);
    var ar = 0.0;
    var ag = 0.0;
    var ab = 0.0;
    var aa = 0.0;
    for (var dy = -1; dy <= 1; dy = dy + 1) {
        let wy = select(0.25, 0.5, dy == 0);
        for (var dx = -1; dx <= 1; dx = dx + 1) {
            let wx = select(0.25, 0.5, dx == 0);
            let px = clamp(x + dx, 0, w - 1);
            let py = clamp(y + dy, 0, h - 1);
            let c = decoded[src + u32(py * w + px)];
            let ca = f32(c >> 24u) / 255.0;
            let wt = wx * wy;
            ar = ar + f32(c & 0xFFu) * ca * wt;
            ag = ag + f32((c >> 8u) & 0xFFu) * ca * wt;
            ab = ab + f32((c >> 16u) & 0xFFu) * ca * wt;
            aa = aa + ca * wt;
        }
    }
    var out = 0u;
    if (aa > 0.0001) {
        let inv = 1.0 / aa;
        out = u32(clamp(ar * inv + 0.5, 0.0, 255.0))
            | (u32(clamp(ag * inv + 0.5, 0.0, 255.0)) << 8u)
            | (u32(clamp(ab * inv + 0.5, 0.0, 255.0)) << 16u)
            | (u32(clamp(aa * 255.0 + 0.5, 0.0, 255.0)) << 24u);
    }
    decoded[dst + i] = out;
}

// PS2_SHADOW_MASK_FBP: the cast-shadow mask of this game is a *dithered* alpha
// (a 1-texel stipple in the 256x256 render target) that the composite applies
// per pixel. At 1x it reads as a soft shadow; at 3x+ each stipple texel becomes
// a big dot. This pass makes a 3x3 box average of the mask (colour and alpha)
// into the decoded buffer, and the composite samples that instead: same shape,
// dithered coverage averaged into a gradient.
@compute @workgroup_size(64)
fn shadow_blur(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) {
        return;
    }
    let s = load_setup(prm(0u));
    let w = i32(1u << s.tw);
    let h = i32(1u << s.th);
    let x = i32(i) % w;
    let y = i32(i) / w;
    // The composite samples sub-texel 0 of the native-grid bilinear
    // (F_NATIVE_STEP); the coverage is judged on that same sample.
    let kk = 0u;
    // The mask is a shadow-volume stencil. Our emulated volume keeps only the
    // outline (the fill is missing, R74u/R74y): the sparse dots change every
    // frame (flicker), so only the dense contact band is real. Integrate that
    // band along its length (9x3 window) so it is a clean thin streak instead of
    // stipple, and keep it thin (1 texel of vertical support).
    var n = 0;
    for (var dy = -1; dy <= 1; dy = dy + 1) {
        for (var dx = -7; dx <= 7; dx = dx + 1) {
            let xx = clamp(x + dx, 0, w - 1);
            let yy = clamp(y + dy, 0, h - 1);
            let v = load_at(addr(s.tf, u32(xx), u32(yy)), kk);
            if ((v & 0x00FFFFFFu) != 0u) {
                n = n + 1;
            }
        }
    }
    let t = smoothstep(0.25, 0.45, f32(n) / 45.0);
    let a = f32(clamp(t * f32(s.ta0) + 0.5, 0.0, f32(s.ta0)));
    // Temporal low-pass against the previous frames (prm(5): old/new weights
    // out of 256, prm(4): history base): the volume's stipple changes every
    // frame, so without this the thin shadow shimmers/oscillates.
    let oldw = f32(prm(5u) & 0xFFFFu);
    let neww = f32(prm(5u) >> 16u);
    let prev = f32(decoded[prm(4u) + i] >> 24u);
    let mixed = u32(clamp((prev * oldw + a * neww) / 256.0 + 0.5, 0.0, 255.0));
    decoded[prm(4u) + i] = mixed << 24u;
    decoded[prm(3u) + i] = mixed << 24u;
}

// Copies sub-texel 0 of each native word to the other SCALE*SCALE-1 sub-texels.
// Used for native-scale render targets (F_NATIVE_TGT): the draws write one
// sample per native texel, and this pass makes the whole supersampled buffer
// consistent so every reader (including VRAM copies) sees a deterministic
// image. Cheap: one item per native word.
@compute @workgroup_size(64)
fn replicate(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = prm(0u) + gid.x + gid.y * 64u * 1024u;
    if (i >= prm(1u)) {
        return;
    }
    let base = i * SCALE * SCALE;
    let v = atomicLoad(&vram[base]);
    for (var k = 1u; k < SCALE * SCALE; k = k + 1u) {
        atomicStore(&vram[base + k], v);
    }
}

@compute @workgroup_size(64)
fn snapshot(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(1u)) {
        return;
    }
    scratch[i] = atomicLoad(&vram[prm(0u) * SCALE * SCALE + i]);
}

@compute @workgroup_size(64)
fn resolve(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = prm(0u) + gid.x + gid.y * 64u * 1024u;
    if (i >= 1048576u) {
        return;
    }
    scratch[i] = atomicLoad(&vram[i * SCALE * SCALE]);
}

@compute @workgroup_size(16, 16)
fn raster(@builtin(workgroup_id) wid: vec3<u32>, @builtin(local_invocation_id) lid: vec3<u32>) {
    let index = wid.x + wid.y * 1024u;
    if (index >= prm(3u)) {
        return;
    }
    let tile = prm(0u) + index * 2u;
    let origin = data[tile];
    let sx = (origin & 0xFFFFu) * 16u + lid.x;
    let sy = (origin >> 16u) * 16u + lid.y;
    let x = i32(sx / SCALE);
    let y = i32(sy / SCALE);
    let k = (sy % SCALE) * SCALE + sx % SCALE;
    let px = f32(x) + (f32(sx % SCALE) + 0.5) / f32(SCALE);
    let py = f32(y) + (f32(sy % SCALE) + 0.5) / f32(SCALE);
    let first = data[tile + 1u];
    let count = data[tile + 3u] - first;
    let lists = prm(4u);
    let prims = prm(1u);
    let setups = prm(2u);
    snapshot_lo = prm(5u);
    snapshot_hi = prm(6u);
    var last_setup = 0xFFFFFFFFu;
    var s: Setup;
    for (var i = 0u; i < count; i = i + 1u) {
        let h = first + i;
        let p = prims + ((data[lists + (h >> 1u)] >> ((h & 1u) * 16u)) & 0xFFFFu) * PRIM_WORDS;
        let si = data[p];
        if (si != last_setup) {
            s = load_setup(setups + si * SETUP_WORDS);
            last_setup = si;
        }
        let lo = data[p + 2u];
        let hi = data[p + 3u];
        if (x < i32(lo & 0xFFFFu) || y < i32(lo >> 16u) || x > i32(hi & 0xFFFFu) || y > i32(hi >> 16u)) {
            continue;
        }
        shade_at(p, s, x, y, k, px, py);
    }
}
