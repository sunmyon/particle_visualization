struct Node { sphere: vec4f, start: u32, count: u32, childStart: u32, childCount: u32 }
struct View { cameraFocal: vec4f, focusThreshold: vec4f, planes: array<vec4f,4>, limits: vec4u }
struct Queue { count: atomic<u32>, ids: array<u32> }
struct Counters { culled: atomic<u32>, expanded: atomic<u32>, proxies: atomic<u32>,
                  leaves: atomic<u32>, leafParticles: atomic<u32> }
@group(0) @binding(0) var<storage,read> nodes: array<Node>;
@group(0) @binding(1) var<storage,read> frontier: array<u32>; // length, then node IDs
@group(0) @binding(2) var<storage,read_write> next: Queue;
@group(0) @binding(3) var<storage,read_write> accepted: Queue;
@group(0) @binding(4) var<uniform> view: View;
@group(0) @binding(5) var<storage,read_write> stats: Counters;
@group(0) @binding(6) var<storage,read_write> dispatch: array<u32>;

@compute @workgroup_size(1)
fn schedule() {
  let groups = (frontier[0] + 63u) / 64u;
  let x = max(1u,min(groups,view.limits.x));
  dispatch[0] = x;
  dispatch[1] = (groups + x - 1u) / x;
  dispatch[2] = 1u;
}

const PROXY_BIT = 0x80000000u;
@compute @workgroup_size(64)
fn classify(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) groups: vec3u) {
  let i = id.x + id.y * groups.x * 64u;
  if (i >= frontier[0]) { return; }
  let index = frontier[1u+i];
  let node = nodes[index];
  for (var side = 0u; side < 4u; side++) {
    if (dot(view.planes[side],vec4f(node.sphere.xyz,1)) < -2.0 * node.sphere.w) {
      atomicAdd(&stats.culled,1u);
      return;
    }
  }
  let distanceToCamera = max(distance(node.sphere.xyz,view.cameraFocal.xyz),1e-6);
  let radiusPx = node.sphere.w * view.cameraFocal.w / distanceToCamera;
  let threshold = view.focusThreshold.w;
  let small = radiusPx < 0.75 * threshold && distance(node.sphere.xyz,view.focusThreshold.xyz) > 0.0;
  if (small || (node.childCount != 0u && radiusPx <= 1.75 * threshold)) {
    let slot = atomicAdd(&accepted.count,1u);
    accepted.ids[slot] = index | PROXY_BIT;
    atomicAdd(&stats.proxies,1u);
  } else if (node.childCount == 0u) {
    let slot = atomicAdd(&accepted.count,1u);
    accepted.ids[slot] = index;
    atomicAdd(&stats.leaves,1u);
    atomicAdd(&stats.leafParticles,node.count);
  } else {
    let slot = atomicAdd(&next.count,node.childCount);
    for (var j = 0u; j < node.childCount; j++) { next.ids[slot+j] = node.childStart+j; }
    atomicAdd(&stats.expanded,1u);
  }
}

// Each instance draws a contiguous run. Grouping runs by power-of-two size
// bounds vertex padding without expanding a leaf into individual particle IDs.
struct Chunk { firstEnd: vec4u, offsets: array<vec4u,3> }
struct Draw { vertices: u32, instances: atomic<u32>, firstVertex: u32, firstInstance: u32 }
@group(0) @binding(7) var<uniform> chunk: Chunk;
@group(0) @binding(8) var<storage,read_write> ranges: array<vec2u>;
@group(0) @binding(9) var<storage,read_write> draws: array<Draw>;
fn reserve(bucket: u32, count: u32) -> u32 {
  return chunk.offsets[bucket/4u][bucket%4u] + atomicAdd(&draws[bucket].instances,count);
}

@compute @workgroup_size(64)
fn buildRanges(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) groups: vec3u) {
  let i = id.x + id.y * groups.x * 64u;
  if (i >= frontier[0]) { return; }
  let tag = frontier[i+1u];
  let index = tag & ~PROXY_BIT;
  let node = nodes[index];
  if ((tag & PROXY_BIT) != 0u) {
    if (node.start >= chunk.firstEnd.x && node.start < chunk.firstEnd.y) {
      ranges[reserve(0u,1u)] = vec2u(index,0u);
    }
    return;
  }
  let first = max(node.start,chunk.firstEnd.x);
  let end = min(node.start+node.count,chunk.firstEnd.y);
  if (end <= first) { return; }
  let count = end-first;
  let full = count / 256u;
  if (full != 0u) {
    let slot = reserve(8u,full);
    for (var j = 0u; j < full; j++) {
      ranges[slot+j] = vec2u(first-chunk.firstEnd.x + j*256u,256u);
    }
  }
  let tail = count % 256u;
  if (tail != 0u) {
    let bucket = 32u - countLeadingZeros(tail-1u);
    ranges[reserve(bucket,1u)] = vec2u(end-chunk.firstEnd.x-tail,tail);
  }
}
