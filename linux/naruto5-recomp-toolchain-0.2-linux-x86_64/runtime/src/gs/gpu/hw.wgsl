// Hardware-render probe: a fullscreen triangle that samples a decoded RGBA
// texture from the storage buffer the compute GS already produces. This is the
// first step of the hybrid backend: validate the wgpu render pipeline and the
// decoded-texture sampling before feeding real game triangles.
//
// params[0] = decoded offset (words), params[1] = texture width,
// params[2] = texture height.

struct Params {
    v: array<vec4<u32>, 16>,
}

@group(0) @binding(2) var<uniform> params: Params;
@group(0) @binding(7) var<storage, read> decoded: array<u32>;

fn prm(i: u32) -> u32 {
    return params.v[i / 4u][i % 4u];
}

struct VOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
}

@vertex
fn hw_vs(@builtin(vertex_index) i: u32) -> VOut {
    var p = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
    var o: VOut;
    o.pos = vec4<f32>(p[i], 0.0, 1.0);
    o.uv = vec2<f32>((p[i].x + 1.0) * 0.5, 1.0 - (p[i].y + 1.0) * 0.5);
    return o;
}

@fragment
fn hw_fs(in: VOut) -> @location(0) vec4<f32> {
    let tw = max(prm(1u), 1u);
    let th = max(prm(2u), 1u);
    let x = min(u32(in.uv.x * f32(tw)), tw - 1u);
    let y = min(u32(in.uv.y * f32(th)), th - 1u);
    let c = decoded[prm(0u) + y * tw + x];
    return vec4<f32>(f32(c & 0xFFu) / 255.0, f32((c >> 8u) & 0xFFu) / 255.0,
                     f32((c >> 16u) & 0xFFu) / 255.0, f32((c >> 24u) & 0xFFu) / 255.0);
}

// --- game triangle probe -------------------------------------------------
// Vertex: position (framebuffer coords), normalized UV, RGBA. The host
// normalizes FST texel coords and s/t/q before filling the buffer.
// params[3..5] = centre x, centre y, half extent (float bits) for the probe
// viewport (the triangle fills the 512x512 target).

struct TOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
    @location(1) color: vec4<f32>,
}

@vertex
fn hw_tri_vs(@location(0) pos: vec2<f32>, @location(1) uv: vec2<f32>,
             @location(2) color: vec4<f32>) -> TOut {
    let cx = bitcast<f32>(prm(3u));
    let cy = bitcast<f32>(prm(4u));
    let half = max(bitcast<f32>(prm(5u)), 1.0);
    var o: TOut;
    o.pos = vec4<f32>((pos.x - cx) / half, -(pos.y - cy) / half, 0.0, 1.0);
    o.uv = uv;
    o.color = color;
    return o;
}

@fragment
fn hw_tri_fs(in: TOut) -> @location(0) vec4<f32> {
    let tw = max(prm(1u), 1u);
    let th = max(prm(2u), 1u);
    let x = min(u32(clamp(in.uv.x, 0.0, 0.99999) * f32(tw)), tw - 1u);
    let y = min(u32(clamp(in.uv.y, 0.0, 0.99999) * f32(th)), th - 1u);
    let c = decoded[prm(0u) + y * tw + x];
    let tex = vec4<f32>(f32(c & 0xFFu) / 255.0, f32((c >> 8u) & 0xFFu) / 255.0,
                        f32((c >> 16u) & 0xFFu) / 255.0, f32((c >> 24u) & 0xFFu) / 255.0);
    return vec4<f32>(tex.rgb * in.color.rgb, tex.a * in.color.a);
}
