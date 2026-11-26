// Gather all splats overlapping this pixel's 8x8 tile. One invocation
// owns both floating-point sums, including on devices without float atomics.
struct Particle { posVal: vec4f, densityMassHsmlColor: vec4f }
struct Uniforms {
  width: u32, height: u32, densityWeight: u32, count: u32,
  dx: f32, dy: f32, xmin: f32, ymin: f32,
}
@group(0) @binding(0) var<storage, read> particles: array<Particle>;
@group(0) @binding(1) var<uniform> u: Uniforms;
@group(0) @binding(2) var<storage, read_write> values: array<f32>;
@group(0) @binding(3) var<storage, read_write> weights: array<f32>;
@group(0) @binding(4) var<storage, read> offsets: array<u32>;
@group(0) @binding(5) var<storage, read> indices: array<u32>;

fn finite(v: f32) -> bool { return (bitcast<u32>(v) & 0x7f800000u) != 0x7f800000u; }

@compute @workgroup_size(256)
fn main(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) groups: vec3u) {
  let pixel = id.x + id.y * groups.x * 256u;
  if (pixel >= u.width * u.height) { return; }
  let x = pixel % u.width;
  let y = pixel / u.width;
  let tile = (y / 8u) * ((u.width+7u)/8u) + x/8u;
  let step = vec2f(u.dx, u.dy);
  let center = vec2f(u.xmin, u.ymin) + (vec2f(f32(x),f32(y)) + 0.5) * step;
  var sum = 0.0;
  var weight = 0.0;
  for (var i = offsets[tile]; i < offsets[tile+1u]; i++) {
    let p = particles[indices[i]];
    let density = p.densityMassHsmlColor.x;
    let radius = max(p.densityMassHsmlColor.z, 0.5001 * length(step));
    let r = length(center - p.posVal.xy) / radius;
    if (r >= 1.0) { continue; }
    var norm = p.densityMassHsmlColor.y / max(radius*radius*radius * max(density, 1e-30), 1e-30);
    if (u.densityWeight != 0u) { norm *= density; }
    let a = 1.0 - r;
    let kernel = select(2.0*a*a*a, 1.0 - 6.0*r*r + 6.0*r*r*r, r < 0.5);
    let w = norm * kernel;
    if (w > 0.0 && finite(w)) {
      sum += p.posVal.w * w;
      weight += w;
    }
  }
  weights[pixel] = weight;
  values[pixel] = sum;
}
