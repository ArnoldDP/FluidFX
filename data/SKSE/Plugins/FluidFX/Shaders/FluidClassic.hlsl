// FluidFX "classic" solver: the GPU simulation from the old cum-shader (position-based fluids,
// Macklin & Mueller 2013, with viscoelastic webbing springs after Clavet et al. 2005, surface film
// that rides bones / skin meshes / the world, fling, transfer and drip-off), ported into FluidFX.
//
// It runs on its own particle buffer in the old layout; CSExport converts it into FluidFX's
// particles each frame, so FluidFX's shape pass, renderer, motion vectors and composite draw it.
// Settings that describe the fluid are read per profile; solver settings come from the Sim cbuffer.
//
// Per substep:  CSPredict -> CSGridClear -> CSGridBuild -> CSSpringUpdate
//               -> (CSLambda -> CSDelta -> CSApply -> CSSpringSolve -> CSApply) x iterations
//               -> CSVelocity -> CSMeshResolve -> CSViscosity -> CSApplyVelocity
// Per frame:    CSSpawn first, CSExport last.

#include "FluidCommon.hlsli"

struct CParticle
{
	float3 x;      float age;     // age < 0: dead slot
	float3 v;      uint  profile; // bits 0-7 profile, 8-15 fallback collider + 1 (mesh film); v: world velocity
	                              // when free, velocity along the surface when film
	float3 xp;     int   attach;  // -1 free, -2 film on static world, >= 0 film on collider (bone) slot,
	                              // -3 film waiting to be placed on a body mesh, <= -10 film on mesh triangle
	float3 local;  float lambda;  // film position: collider frame / world (-2, -3) / barycentric b1, b2 + normal offset (mesh)
	float3 nLocal; float pad;     // film surface normal in the attach frame (world for -2, -3); pad = age at last transfer
	uint   serial;                // FluidFX: identifies the particle in its slot (shape history)
	uint   parent; uint parentSerial; float pad2;  // the particle emitted before this one in its stream (drawing only)
};

struct Collider
{
	float3 a;  float radius;
	float3 b;  float valid;
	float4 r0; float4 r1; float4 r2;  // rows of the bone's world rotation; w = bone velocity x, y, z
	float4 ts;                        // translate xyz, scale w
	float4 acc;                       // bone acceleration xyz, w = actor index (for transfer)
};

cbuffer Sim : register(b6)
{
	float4 gStep;     // dt, gravity (z, negative), unused (per-profile drag), random seed
	float4 gKernel;   // h, h^2, poly6 coefficient, spiky gradient coefficient
	float4 gPbf;      // rest density, 1 / rest density, relaxation epsilon (scaled per profile by stiffness), unused
	float4 gPbf2;     // W(delta q), particle radius, floor z, unused
	uint4  gCounts;   // capacity, hash mask, collider count, spawn count
	float4 gLife;     // unused (residue / airborne lifetime are per profile)
	float4 gCamPos;   // = FluidFX eye (origin of camera-relative space)
	float4 gCamRight;
	float4 gCamUp;
	float4 gCamFwd;
	float4 gLimits;   // max speed, max position correction per iteration, unused, emitter clearance (s)
	float4 gDepth;    // unused (depth goes through FluidFX's camera)
	float4 gDepth2;   // unused, unused, depth collision on, surface thickness
	float4 gFilm;     // capsule scale, unused, unused, film offset
	float4 gAniso;    // unused
	float4 gSpring;   // unused, unused, yield ratio, unused
	float4 gMotion;   // unused (fling / transfer are per profile)
	float4 gStable;   // unused, unused, unused, surface tracking
	float4 gMesh;     // body count, mesh attachment on, max attach distance, mesh data changed this frame
	float4 gMesh2;    // unused (cell size: MeshCB), unused, depth collision world-only, actor margin
	uint4  gMesh3;    // unused
	float4 gJitter;   // unused
};

RWStructuredBuffer<CParticle> uParticles : register(u0);
RWStructuredBuffer<int>       uCellHead  : register(u1);
RWStructuredBuffer<int>       uNext      : register(u2);
RWStructuredBuffer<float4>    uScratch   : register(u3);
RWStructuredBuffer<int2>      uSprings   : register(u4);  // per particle x8: neighbour index (-1 none), rest length bits
RWStructuredBuffer<Particle>  uOut       : register(u5);  // FluidFX particles (CSExport)
RWStructuredBuffer<float4>    uPredOut   : register(u6);  // FluidFX neighbour-hash positions (CSExport)

StructuredBuffer<Collider> tColliders  : register(t0);
StructuredBuffer<Profile>  tProfiles   : register(t1);
StructuredBuffer<Spawn>    tSpawns     : register(t2);
Texture2D<float>           tSceneDepth : register(t3);

// Skinned body meshes (see BodyMesh.cpp): all bodies concatenated.
struct BodyInfo { uint vOff; uint vCount; uint tOff; uint tCount; int actor; uint3 pad; };
StructuredBuffer<float4>   tSkinned    : register(t4);  // world position per vertex
StructuredBuffer<uint4>    tTris       : register(t5);  // global vertex indices
StructuredBuffer<uint>     tAdjStart   : register(t6);  // CSR: triangles around each vertex
StructuredBuffer<uint>     tAdjList    : register(t7);
StructuredBuffer<BodyInfo> tBodies     : register(t8);
StructuredBuffer<int>      tTriHead    : register(t9);   // triangle grid (FluidMesh.hlsl)
StructuredBuffer<int>      tTriNext    : register(t10);

// Per-profile versions of what used to be global settings.
float ResidueLife(Profile pr)    { return pr.absorbRate > 0.0f ? min(1.0f / pr.absorbRate, 120.0f) : 120.0f; }
float FlingThreshold(Profile pr) { return pr.flingSensitivity > 0.01f ? 3.0f * 686.0f / pr.flingSensitivity : 1e9f; }
float FilmDamp(Profile pr)       { return 1.0f - 0.85f * saturate(pr.filmStability); }
float Relax(Profile pr)          { return gPbf.z * lerp(20.0f, 0.05f, saturate(pr.stiffness)); }
float FilmMobility(Profile pr)   { return max(pr.spreadiness * 2.0f, 0.05f); }

static const uint kMaxChain = 128;  // guards against runaway hash chains

float Rand(uint seed)
{
	seed = seed * 747796405u + 2891336453u;
	uint w = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
	return ((w >> 22u) ^ w) / 4294967295.0;
}

int3 CellOf(float3 p) { return (int3)floor(p / gKernel.x); }

uint HashCell(int3 c)
{
	return ((uint)(c.x * 73856093) ^ (uint)(c.y * 19349663) ^ (uint)(c.z * 83492791)) & gCounts.y;
}

float Poly6(float r2)
{
	float d = gKernel.y - r2;
	return d > 0 ? gKernel.z * d * d * d : 0;
}

float3 SpikyGrad(float3 r, float len)
{
	float d = gKernel.x - len;
	return (len > 1e-5 && d > 0) ? gKernel.w * d * d * (r / len) : 0;
}

float3 Rotate(Collider c, float3 l)    { return float3(dot(c.r0.xyz, l), dot(c.r1.xyz, l), dot(c.r2.xyz, l)); }
float3 Unrotate(Collider c, float3 w)  { return c.r0.xyz * w.x + c.r1.xyz * w.y + c.r2.xyz * w.z; }
float3 ToWorld(Collider c, float3 l)   { return Rotate(c, l) * c.ts.w + c.ts.xyz; }
float3 ToLocal(Collider c, float3 w)   { return Unrotate(c, (w - c.ts.xyz) / max(c.ts.w, 1e-4)); }
float3 BoneVelocity(Collider c)        { return float3(c.r0.w, c.r1.w, c.r2.w); }

static const uint kSprings = 8;

bool Alive(CParticle p) { return p.age >= 0; }

bool IsMesh(int a)    { return a <= -10; }
uint MeshTri(int a)   { return (uint)(-10 - a); }
int  MeshAttach(uint t) { return -10 - (int)t; }
int  Fallback(CParticle p) { return (int)((p.profile >> 8) & 0xFF) - 1; }  // collider for fling/transfer

// Closest point on triangle (Ericson, Real-Time Collision Detection 5.1.5); returns barycentrics.
float3 ClosestBary(float3 p, float3 a, float3 b, float3 c)
{
	float3 ab = b - a, ac = c - a, ap = p - a;
	float  d1 = dot(ab, ap), d2 = dot(ac, ap);
	if (d1 <= 0 && d2 <= 0) return float3(1, 0, 0);
	float3 bp = p - b;
	float  d3 = dot(ab, bp), d4 = dot(ac, bp);
	if (d3 >= 0 && d4 <= d3) return float3(0, 1, 0);
	float vc = d1 * d4 - d3 * d2;
	if (vc <= 0 && d1 >= 0 && d3 <= 0) { float v = d1 / (d1 - d3); return float3(1 - v, v, 0); }
	float3 cp = p - c;
	float  d5 = dot(ab, cp), d6 = dot(ac, cp);
	if (d6 >= 0 && d5 <= d6) return float3(0, 0, 1);
	float vb = d5 * d2 - d1 * d6;
	if (vb <= 0 && d2 >= 0 && d6 <= 0) { float w = d2 / (d2 - d6); return float3(1 - w, 0, w); }
	float va = d3 * d6 - d5 * d4;
	if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) { float w = (d4 - d3) / ((d4 - d3) + (d5 - d6)); return float3(0, 1 - w, w); }
	float denom = 1.0 / (va + vb + vc);
	float v2 = vb * denom, w2 = vc * denom;
	return float3(1 - v2 - w2, v2, w2);
}

void TriVerts(uint t, out float3 a, out float3 b, out float3 c)
{
	uint4 tri = tTris[t];
	a = tSkinned[tri.x].xyz;
	b = tSkinned[tri.y].xyz;
	c = tSkinned[tri.z].xyz;
}

// Best triangle around the given triangle's three vertices for point p (walks the film across
// the surface as it slides). Returns the triangle, its barycentrics and the distance.
uint NearestAround(uint t, float3 p, out float3 bary, out float dist)
{
	uint4 tri = tTris[t];
	uint  best = t;
	dist = 1e9;
	bary = float3(1, 0, 0);
	uint verts[3] = { tri.x, tri.y, tri.z };
	[unroll] for (int k = 0; k < 3; ++k) {
		uint start = tAdjStart[verts[k]], end = min(tAdjStart[verts[k] + 1], start + 16);
		[loop] for (uint i = start; i < end; ++i) {
			uint   cand = tAdjList[i];
			float3 a, b, c;
			TriVerts(cand, a, b, c);
			float3 bc = ClosestBary(p, a, b, c);
			float  d = length(p - (a * bc.x + b * bc.y + c * bc.z));
			if (d < dist) {
				dist = d;
				best = cand;
				bary = bc;
			}
		}
	}
	return best;
}

// Mesh film placement: barycentric point plus an offset along the triangle's normal.
void MeshFrame(uint t, float3 local, out float3 pos, out float3 n)
{
	float3 a, b, c;
	TriVerts(t, a, b, c);
	float3 ng = cross(b - a, c - a);
	ng = dot(ng, ng) > 1e-12 ? normalize(ng) : float3(0, 0, 1);
	float3 bc = float3(1.0 - local.x - local.y, local.x, local.y);
	// The stored offset was measured for a round particle whose centre sits about one radius
	// above the skin. Actor film is rendered as a thin disc, so keeping that centre height makes
	// the visible coating hover. Retain a small clearance, while preserving any extra separation.
	float side = local.z < 0.0 ? -1.0 : 1.0;
	float offset = side * max(abs(local.z) - gPbf2.y * 0.75, gPbf2.y * 0.1) + gFilm.w;
	pos = a * bc.x + b * bc.y + c * bc.z + ng * offset;
	n = local.z >= 0 ? ng : -ng;
}

// Where a film particle's surface frame currently is in the world.
void FilmFrame(CParticle p, out float3 pos, out float3 n)
{
	if (IsMesh(p.attach)) {
		MeshFrame(MeshTri(p.attach), p.local, pos, n);
	} else if (p.attach >= 0) {
		Collider c = tColliders[p.attach];
		pos = ToWorld(c, p.local);
		n = normalize(Rotate(c, p.nLocal));
	} else {
		pos = p.local;
		n = p.nLocal;
	}
}

#define FOR_NEIGHBOURS(POS, BODY)                                       \
	{                                                                   \
		int3 _c = CellOf(POS);                                          \
		[loop] for (int _dz = -1; _dz <= 1; ++_dz)                      \
		[loop] for (int _dy = -1; _dy <= 1; ++_dy)                      \
		[loop] for (int _dx = -1; _dx <= 1; ++_dx) {                    \
			int  j = uCellHead[HashCell(_c + int3(_dx, _dy, _dz))];     \
			uint _guard = 0;                                            \
			[loop] while (j >= 0 && _guard++ < kMaxChain) {             \
				BODY                                                    \
				j = uNext[j];                                           \
			}                                                           \
		}                                                               \
	}

// ---- Scene depth (the rendered world) -------------------------------------------------------

float3 ToView(float3 w)
{
	float3 r = w - gCamPos.xyz;
	return float3(dot(r, gCamRight.xyz), dot(r, gCamUp.xyz), dot(r, gCamFwd.xyz));
}

float3 FromView(float3 v) { return gCamPos.xyz + gCamRight.xyz * v.x + gCamUp.xyz * v.y + gCamFwd.xyz * v.z; }

// View-space ray (x/z, y/z, 1) through a screen uv, from the game's own camera (same matrices the
// depth buffer was rendered with, so it matches with reverse-Z, jitter and any projection).
float3 ViewRayDir(float2 uv)
{
	float3 rel = Reconstruct(uv, ReverseZ ? 0.1f : 0.9f);
	float3 v = float3(dot(rel, gCamRight.xyz), dot(rel, gCamUp.xyz), dot(rel, gCamFwd.xyz));
	return v / max(v.z, 1e-4f);
}

bool ViewToUV(float3 v, out float2 uv)
{
	float z;
	bool on = ProjectToScreen(FromView(v) - EyePos, uv, z);
	return v.z > 1.0 && on && all(uv > 0.002) && all(uv < 0.998);
}

// Linear view depth of the scene at a texel (distance along the camera's forward axis).
float SceneDepthTexel(int2 p)
{
	p = clamp(p, int2(0, 0), int2(Screen.xy) - 1);
	float d = tSceneDepth.Load(int3(p, 0));
	if (IsSky(d))
		return 1e6;
	return dot(Reconstruct((float2(p) + 0.5f) * Screen.zw, d), gCamFwd.xyz);
}

// Bilinear in view depth, so contact moves smoothly instead of jumping pixel to pixel as film
// creeps. Across a depth edge (skin over background) blending would invent a surface, so there
// it falls back to the nearest texel. (FluidFX simulates with the jittered camera the scene was
// rendered with, so no jitter offset is needed here.)
float SceneDepthAt(float2 uv)
{
	float2 px = uv * Screen.xy - 0.5;
	int2   i = (int2)floor(px);
	float2 f = px - i;
	float  d00 = SceneDepthTexel(i), d10 = SceneDepthTexel(i + int2(1, 0));
	float  d01 = SceneDepthTexel(i + int2(0, 1)), d11 = SceneDepthTexel(i + int2(1, 1));
	float  lo = min(min(d00, d10), min(d01, d11));
	float  hi = max(max(d00, d10), max(d01, d11));
	if (hi - lo > 1.5) {
		float2 n = round(f);
		return lerp(lerp(d00, d10, n.x), lerp(d01, d11, n.x), n.y);
	}
	return lerp(lerp(d00, d10, f.x), lerp(d01, d11, f.x), f.y);
}

float3 SceneViewPos(float2 uv)
{
	return ViewRayDir(uv) * SceneDepthAt(uv);
}

// World-space surface normal of the rendered scene at uv, facing the camera.
float3 SceneNormal(float2 uv, float3 p)
{
	float2 tx = float2(Screen.z, 0) * 3.0;  // wide enough to average out pixel steps
	float2 ty = float2(0, Screen.w) * 3.0;
	float3 dx1 = SceneViewPos(uv + tx) - p, dx0 = p - SceneViewPos(uv - tx);
	float3 dy1 = SceneViewPos(uv + ty) - p, dy0 = p - SceneViewPos(uv - ty);
	float3 dx = abs(dx1.z) < abs(dx0.z) ? dx1 : dx0;
	float3 dy = abs(dy1.z) < abs(dy0.z) ? dy1 : dy0;
	float3 n = cross(dy, dx);
	n = dot(n, n) > 1e-10 ? normalize(n) : float3(0, 0, -1);
	if (n.z > 0) n = -n;
	return normalize(gCamRight.xyz * n.x + gCamUp.xyz * n.y + gCamFwd.xyz * n.z);
}

// Swept test against the visible surface: the particle was in front of it and has now crossed it.
// Particles that were already hidden behind something are left to the capsule backstop.
bool DepthContact(float3 prevW, inout float3 np, out float3 nW)
{
	nW = float3(0, 0, 1);
	if (gDepth2.z < 0.5) return false;
	float3 vNew = ToView(np);
	float2 uv;
	if (!ViewToUV(vNew, uv)) return false;
	float scene = SceneDepthAt(uv);
	float pr = gPbf2.y;
	float vPrev = ToView(prevW).z;
	if (vNew.z < scene - gFilm.w || vNew.z > scene + gDepth2.w) return false;  // not touching
	if (vPrev > scene + gDepth2.w * 0.5) return false;                          // came from behind it
	float3 sp = SceneViewPos(uv);
	float3 spW = FromView(sp);
	// World only: a visible surface next to an actor is that actor (skin, clothing, hair).
	// Characters are handled by their meshes; the depth buffer is unreliable on them anyway
	// (dithering near the camera, and it can't see their far side).
	if (gMesh2.z > 0.5) {
		[loop] for (uint ci = 0; ci < gCounts.z; ++ci) {
			Collider c = tColliders[ci];
			if (c.valid < 0.5) continue;
			float3 ab = c.b - c.a;
			float  t = saturate(dot(spW - c.a, ab) / max(dot(ab, ab), 1e-6));
			if (length(spW - (c.a + ab * t)) - c.radius < gMesh2.w) return false;
		}
	}
	nW = SceneNormal(uv, sp);
	np = spW + nW * gFilm.w;  // rest just on the surface
	return true;
}

// Collision with the skinned actor meshes (body, hands, feet, face) through the triangle grid.
// Pushes the particle out to the side it came from; returns the triangle and barycentrics.

bool MeshContact(float3 prevW, inout float3 np, out float3 nW, out uint triOut, out float3 baryOut)
{
	nW = float3(0, 0, 1);
	triOut = 0;
	baryOut = float3(1, 0, 0);
	if (gMesh.y < 0.5 || MeshEnabled == 0 || MeshTriCount == 0) return false;
	float pr = gPbf2.y;
	float reach = pr * 1.5;
	float3 travel = np - prevW;
	float  travelLen = length(travel);
	// Search along the whole movement segment, not just at its endpoint. Sampling no farther
	// apart than 0.75 radii ensures a fast particle cannot step through a thin skin triangle.
	uint steps = (uint)clamp(ceil(travelLen / max(pr * 0.75, 0.25)), 1.0, 24.0);
	[loop] for (uint step = 1; step <= steps; ++step) {
		float3 samplePos = lerp(prevW, np, (float)step / steps);
		float bestD = reach * reach;
		bool  found = false;
		float3 bestCp = 0;
		float3 bestBary = float3(1, 0, 0);
		uint   bestTri = 0;
		int3   cell = (int3)floor(samplePos / MeshCell);
		[loop] for (int dz = -1; dz <= 1; ++dz)
		[loop] for (int dy = -1; dy <= 1; ++dy)
		[loop] for (int dx = -1; dx <= 1; ++dx) {
			int  t = tTriHead[TriHash(cell + int3(dx, dy, dz))];
			uint guard = 0;
			[loop] while (t >= 0 && guard++ < 96) {
				float3 a, b, c;
				TriVerts((uint)t, a, b, c);
				float3 bc = ClosestBary(samplePos, a, b, c);
				float3 cp = a * bc.x + b * bc.y + c * bc.z;
				float3 d = samplePos - cp;
				float  d2 = dot(d, d);
				if (d2 < bestD) {
					bestD = d2;
					found = true;
					bestTri = (uint)t;
					bestBary = bc;
					bestCp = cp;
				}
				t = tTriNext[t];
			}
		}
		if (!found) continue;

		triOut = bestTri;
		baryOut = bestBary;
		float3 a, b, c;
		TriVerts(triOut, a, b, c);
		float3 ng = cross(b - a, c - a);
		ng = dot(ng, ng) > 1e-12 ? normalize(ng) : float3(0, 0, 1);
		float side = dot(prevW - bestCp, ng);
		if (abs(side) < 1e-4) side = dot(samplePos - bestCp, ng);
		nW = side >= 0 ? ng : -ng;

		// Keep the remaining tangential motion so impacts slide along the body. Remove only the
		// part of the remaining step that would carry the particle through the skin.
		float3 remainder = np - samplePos;
		float inward = dot(remainder, nW);
		if (inward < 0.0) remainder -= nW * inward;
		np = bestCp + nW * pr + remainder;
		return true;
	}
	return false;
}

// ---- Kernels ----------------------------------------------------------------------------------

[numthreads(256, 1, 1)]
void CSClear(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = (CParticle)0;
	p.age = -1;
	p.attach = -1;
	uParticles[id.x] = p;
	[unroll] for (uint k = 0; k < kSprings; ++k) uSprings[id.x * kSprings + k] = int2(-1, 0);
}

[numthreads(64, 1, 1)]
void CSSpawn(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.w) return;
	Spawn    s = tSpawns[id.x];
	CParticle p = (CParticle)0;
	p.x = s.pos;
	p.xp = s.pos;
	p.v = s.vel;
	p.serial = s.serial;
	p.parent = s.parent;
	p.parentSerial = s.parentSerial;
	p.age = 0;
	p.profile = s.profile;
	p.attach = -1;
	uParticles[s.slot] = p;
	[unroll] for (uint k = 0; k < kSprings; ++k) uSprings[s.slot * kSprings + k] = int2(-1, 0);
}

[numthreads(256, 1, 1)]
void CSPredict(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) return;

	float dt = gStep.x;
	p.age += dt;
	Profile lifeProf = tProfiles[p.profile & 0xFF];
	if (p.age > (p.attach != -1 ? ResidueLife(lifeProf) : lifeProf.airLifetime)) {
		p.age = -1;
		uParticles[id.x] = p;
		return;
	}
	if (p.attach >= 0 && tColliders[p.attach].valid < 0.5) {
		p.attach = -1;  // that body left or unloaded: let it fall
		p.v = 0;
	}
	if (IsMesh(p.attach) && gMesh.w > 0.5) {
		// The mesh set changed (body loaded, unloaded or re-morphed): triangle indices are stale,
		// so re-place this film on whatever mesh is now under it.
		float3 pos, n;
		MeshFrame(MeshTri(p.attach), p.local, pos, n);
		p.attach = -3;
		p.local = p.x;
		p.nLocal = float3(0, 0, 1);
	}

	if (p.attach != -1) {
		// Film: ride the surface frame, slide along it under gravity, held back by viscosity
		// and adhesion. Velocity is relative to the surface and kept tangential.
		Profile prof = tProfiles[p.profile & 0xFF];
		float3  base, n;
		FilmFrame(p, base, n);
		float3 g = float3(0, 0, gStep.y * prof.gravity);

		int frameCollider = p.attach >= 0 ? p.attach : Fallback(p);
		if (frameCollider >= 0 && tColliders[frameCollider].valid > 0.5) {
			Collider c = tColliders[frameCollider];
			// Inertia: in the bone's frame the film feels the opposite of the bone's acceleration.
			float3 inertial = -c.acc.xyz;
			float  away = dot(inertial, n);
			if (away > FlingThreshold(prof) * (0.3 + prof.adhesion)) {
				p.attach = -1;  // flung off: leaves with the body's momentum
				p.v = BoneVelocity(c) + p.v;
				p.x = base;
				p.xp = base + p.v * dt;
				uParticles[id.x] = p;
				return;
			}
			g += (inertial - n * away) * 0.3;  // shoved along the surface by sudden moves

			// Transfer: touching another actor's body moves the film over to it. A cooldown stops
			// film in a contact zone hopping back and forth between two bodies every frame.
			if (prof.transferRate > 0 && p.age - p.pad > 0.5) {
				[loop] for (uint ci = 0; ci < gCounts.z; ++ci) {
					Collider o = tColliders[ci];
					if (o.valid < 0.5 || abs(o.acc.w - c.acc.w) < 0.5) continue;
					float3 ab = o.b - o.a;
					float  t = saturate(dot(base - o.a, ab) / max(dot(ab, ab), 1e-6));
					float3 d = base - (o.a + ab * t);
					float  dist = length(d);
					if (dist - o.radius < gPbf2.y * 3.0 && Rand(id.x * 6151u + ci + asuint(gStep.w)) < prof.transferRate * dt * 20.0) {
						float3 outward = dist > 1e-5 ? d / dist : n;
						p.pad = p.age;
						if (gMesh.y > 0.5) {
							p.attach = -3;  // place on the other body's mesh
							p.local = base;
							p.nLocal = outward;
							p.profile = (p.profile & 0xFF) | ((ci + 1) << 8);
						} else {
							p.attach = (int)ci;
							p.local = ToLocal(o, base);
							p.nLocal = Unrotate(o, outward);
						}
						p.v = 0;
						break;
					}
				}
			}
		}
		float3 gt = g - n * dot(g, n);
		float  drag = lerp(25.0, 420.0, prof.viscosity) / FilmMobility(prof);
		p.v += gt * (1.0 - 0.6 * prof.adhesion) * dt;
		p.v -= n * dot(p.v, n);
		p.v *= exp(-drag * dt);
		p.x = base;
		p.xp = base + p.v * dt;
		uParticles[id.x] = p;
		return;
	}

	p.v.z += gStep.y * lifeProf.gravity * dt;
	p.v *= saturate(1.0 - lifeProf.drag * dt * 10.0);
	p.xp = p.x + p.v * dt;
	uParticles[id.x] = p;
}

[numthreads(256, 1, 1)]
void CSGridClear(uint3 id : SV_DispatchThreadID)
{
	if (id.x <= gCounts.y) uCellHead[id.x] = -1;
}

[numthreads(256, 1, 1)]
void CSGridBuild(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) {
		uNext[id.x] = -1;
		return;
	}
	int prev;
	InterlockedExchange(uCellHead[HashCell(CellOf(p.xp))], (int)id.x, prev);
	uNext[id.x] = prev;
}

// Density constraint: lambda_i = -C_i / (sum |grad C|^2 + eps), C clamped to compression only.
// Film takes part too, so it spreads and pools. Film that has collected into a heavy bead on a
// steep or downward-facing surface pinches off and drips.
[numthreads(256, 1, 1)]
void CSLambda(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) return;
	float  rho = 0;
	float3 gradI = 0;
	float  sumGrad2 = 0;
	FOR_NEIGHBOURS(p.xp,
		float3 r = p.xp - uParticles[j].xp;
		float  r2 = dot(r, r);
		if (r2 < gKernel.y) {
			rho += Poly6(r2);
			if (j != (int)id.x) {
				float3 g = SpikyGrad(r, sqrt(r2)) * gPbf.y;
				gradI += g;
				sumGrad2 += dot(g, g);
			}
		})
	sumGrad2 += dot(gradI, gradI);
	float C = max(rho * gPbf.y - 1.0, 0.0);
	uParticles[id.x].lambda = -C / (sumGrad2 + Relax(tProfiles[p.profile & 0xFF]));

	if (p.attach != -1) {
		Profile prof = tProfiles[p.profile & 0xFF];
		float3  base, n;
		FilmFrame(p, base, n);
		// 0 on top of things, 0.5 on vertical sides, 1 underneath
		float hang = saturate(0.5 - n.z * 0.5 - max(n.z, 0.0) * 0.5);
		// how much has collected here vs how much the profile needs before it lets go; a small
		// floor so even a thin coating on a side or underside slowly runs off instead of clinging
		float need = 0.6 + prof.dripLoad * 0.8 + prof.adhesion * 0.2;
		float load = saturate((rho * gPbf.y - need) * 2.0 + 0.15);
		if (Rand(id.x * 7919u + asuint(gStep.w)) < prof.dripRate * hang * load * gStep.x * 40.0) {
			float3 carry = p.attach >= 0 ? BoneVelocity(tColliders[p.attach]) : 0;
			uParticles[id.x].attach = -1;
			uParticles[id.x].v = carry + float3(0, 0, -5.0);
		}
	}
}

// Position correction + artificial pressure, then collisions with the rendered scene and the
// capsule backstop. Free particles that touch a surface may become film (adhesion).
[numthreads(256, 1, 1)]
void CSDelta(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) {
		uScratch[id.x] = float4(p.xp, 0);
		return;
	}
	Profile prof = tProfiles[p.profile & 0xFF];
	float   k = prof.surfaceTension * (0.25 + prof.cohesion * 1.5);
	float3  dp = 0;
	FOR_NEIGHBOURS(p.xp,
		if (j != (int)id.x) {
			float3 r = p.xp - uParticles[j].xp;
			float  r2 = dot(r, r);
			if (r2 < gKernel.y) {
				float w = Poly6(r2) / gPbf2.x;
				float scorr = -k * w * w * w * w;
				dp += (p.lambda + uParticles[j].lambda + scorr) * SpikyGrad(r, sqrt(r2));
			}
		})
	dp *= gPbf.y;
	if (p.attach != -1) dp *= FilmDamp(prof);  // resting film: damp the per-frame jostle
	float dlen = length(dp);
	if (dlen > gLimits.y) dp *= gLimits.y / dlen;  // a dense burst can't fling particles out
	float3 np = p.xp + dp;

	bool   contact = false;
	float3 contactN = float3(0, 0, 1);
	// Freshly emitted fluid ignores surfaces briefly, so it clears the emitter's own body
	// (it spawns right at the tip, which is itself a visible surface) instead of sticking there.
	bool   clearing = p.attach == -1 && p.age < gLimits.w;

	// Where the contact came from decides what the fluid sticks to.
	int    contactKind = 0;  // 1 = actor mesh, 2 = world (depth), 3 = capsule / floor
	uint   contactTri = 0;
	float3 contactBary = float3(1, 0, 0);

	// 0. Actor meshes: exact skin collision, including surfaces the camera can't see.
	float3 mn;
	if (!clearing && !IsMesh(p.attach) && MeshContact(p.x, np, mn, contactTri, contactBary)) {
		contact = true;
		contactN = mn;
		contactKind = 1;
	}

	// 1. The rendered world (ground, furniture). Actor surfaces are excluded when world-only.
	float3 dn;
	if (!clearing && !contact && DepthContact(p.x, np, dn)) {
		contact = true;
		contactN = dn;
		contactKind = 2;
	}

	// 1b. Surface tracking. Film rides a single bone, but skin is blended across several bones
	//     and shifts as animations bend and twist, so film drifts off it. Where the camera can
	//     see the surface and the film floats just in front of it, pull it back on along the
	//     line of sight (sinking is already handled by the contact above). Film further away
	//     (the far side of a body, or fluid that has properly left) is left alone.
	if (p.attach >= 0 && !contact && gDepth2.z > 0.5 && gStable.w > 0.0 && gMesh2.z < 0.5) {
		float3 v = ToView(np);
		float2 uv;
		if (ViewToUV(v, uv)) {
			float scene = SceneDepthAt(uv);
			float gap = scene - v.z;  // > 0: floating in front of the surface
			if (gap > gFilm.w && gap < gDepth2.w) {
				float target = scene - gFilm.w;
				np = lerp(np, FromView(v * (target / v.z)), gStable.w);
				contact = true;
				contactN = SceneNormal(uv, SceneViewPos(uv));
			}
		}
	}

	// 2. Capsule backstop, shrunk to sit inside the body, for surfaces the camera can't see.
	//    Also find the nearest bone to carry film that lands here.
	float pr = gPbf2.y;
	int   nearest = -1;
	float nearestGap = 4.0;
	[loop] for (uint ci = 0; ci < gCounts.z && !clearing; ++ci) {
		Collider c = tColliders[ci];
		if (c.valid < 0.5) continue;
		float3 ab = c.b - c.a;
		float  t = saturate(dot(np - c.a, ab) / max(dot(ab, ab), 1e-6));
		float3 cp = c.a + ab * t;
		float3 d = np - cp;
		float  dist = length(d);
		float  gap = dist - c.radius;
		if (gap < nearestGap) {
			nearestGap = gap;
			nearest = (int)ci;
		}
		float inner = c.radius * gFilm.x + pr;
		if (dist < inner) {
			float3 n = dist > 1e-5 ? d / dist : float3(0, 0, 1);
			np = cp + n * inner;
			if (!contact) {
				contact = true;
				contactN = n;
				contactKind = 3;
			}
		}
	}
	if (np.z < gPbf2.z + pr) {
		np.z = gPbf2.z + pr;
		if (!contact) {
			contact = true;
			contactN = float3(0, 0, 1);
			contactKind = 2;  // floor plane: world
		}
	}

	if (contact && p.attach == -1) {
		float speed = length(np - p.x) / max(gStep.x, 1e-5);
		float chance = prof.adhesion * clamp(1.3 - speed / 500.0, 0.25, 1.0) + (contactN.z > 0.7 ? 0.5 : 0.0);
		if (Rand(id.x * 9781u + asuint(gStep.w)) < chance) {
			if (contactKind == 1) {
				// Hit an actor mesh: attach straight to that triangle.
				float3 a, b, c;
				TriVerts(contactTri, a, b, c);
				float3 ng = cross(b - a, c - a);
				ng = dot(ng, ng) > 1e-12 ? normalize(ng) : float3(0, 0, 1);
				float side = dot(contactN, ng) >= 0 ? 1.0 : -1.0;
				float off = dot(np - (a * contactBary.x + b * contactBary.y + c * contactBary.z), ng);
				uParticles[id.x].attach = MeshAttach(contactTri);
				uParticles[id.x].local = float3(contactBary.y, contactBary.z, side * clamp(off * side, 0.01, pr * 3.0));
				uParticles[id.x].profile = (p.profile & 0xFF) | ((uint)(nearest + 1) << 8);
			} else if (contactKind == 2) {
				uParticles[id.x].attach = -2;  // world: ground, furniture
				uParticles[id.x].local = np;
				uParticles[id.x].nLocal = contactN;
			} else if (nearest >= 0 && gMesh.y > 0.5) {
				// Landed on a body: placed on its mesh by CSMeshResolve (falls back to the bone).
				uParticles[id.x].attach = -3;
				uParticles[id.x].local = np;
				uParticles[id.x].nLocal = contactN;
				uParticles[id.x].profile = (p.profile & 0xFF) | ((uint)(nearest + 1) << 8);
			} else if (nearest >= 0) {
				Collider c = tColliders[nearest];
				uParticles[id.x].attach = nearest;
				uParticles[id.x].local = ToLocal(c, np);
				uParticles[id.x].nLocal = Unrotate(c, contactN);
			} else {
				uParticles[id.x].attach = -2;
				uParticles[id.x].local = np;
				uParticles[id.x].nLocal = contactN;
			}
			uParticles[id.x].v = 0;
		}
	} else if (contact && p.attach != -1) {
		// Film re-contacting: refresh its surface normal so sliding follows the real shape.
		if (p.attach >= 0) {
			uParticles[id.x].nLocal = Unrotate(tColliders[p.attach], contactN);
		} else if (!IsMesh(p.attach)) {
			uParticles[id.x].nLocal = contactN;
		}
	}
	uScratch[id.x] = float4(np, 0);
}

[numthreads(256, 1, 1)]
void CSApply(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	if (uParticles[id.x].age >= 0) uParticles[id.x].xp = uScratch[id.x].xyz;
}

// Maintain each particle's springs: drop dead or overstretched ones, let sustained stretch
// lengthen the rest length (plasticity), and bond to touching neighbours in free slots.
[numthreads(256, 1, 1)]
void CSSpringUpdate(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	uint     base = id.x * kSprings;
	if (!Alive(p)) return;
	Profile prof = tProfiles[p.profile & 0xFF];
	if (prof.webStrength <= 0) {
		[unroll] for (uint k = 0; k < kSprings; ++k) uSprings[base + k] = int2(-1, 0);
		return;
	}

	int  linked[kSprings];
	uint freeSlots = 0;
	[unroll] for (uint k = 0; k < kSprings; ++k) {
		int2 sp = uSprings[base + k];
		linked[k] = -1;
		if (sp.x < 0) {
			++freeSlots;
			continue;
		}
		CParticle q = uParticles[sp.x];
		float    r = length(q.xp - p.xp);
		if (!Alive(q) || r > max(prof.webMaxLength, gPbf2.y * 2.0) || tProfiles[q.profile & 0xFF].webStrength <= 0) {
			uSprings[base + k] = int2(-1, 0);
			++freeSlots;
			continue;
		}
		float L = asfloat(sp.y);
		float yield = gSpring.z * L;
		float alpha = prof.webPlasticity * 4.0;
		if (r > L + yield) L += gStep.x * alpha * (r - L - yield);
		else if (r < L - yield) L -= gStep.x * alpha * (L - yield - r);
		uSprings[base + k] = int2(sp.x, asint(max(L, gPbf2.y)));
		linked[k] = sp.x;
	}
	if (freeSlots == 0) return;

	// Bond to touching neighbours (within two particle radii) that aren't linked yet.
	float bondDist = gPbf2.y * 2.4;
	FOR_NEIGHBOURS(p.xp,
		if (freeSlots > 0 && j != (int)id.x) {
			CParticle q = uParticles[j];
			float    r = length(q.xp - p.xp);
			bool     known = false;
			[unroll] for (uint k2 = 0; k2 < kSprings; ++k2) known = known || linked[k2] == j;
			if (!known && r < bondDist && Alive(q) && tProfiles[q.profile & 0xFF].webStrength > 0) {
				[unroll] for (uint k3 = 0; k3 < kSprings; ++k3) {
					if (linked[k3] < 0 && freeSlots > 0) {
						linked[k3] = j;
						uSprings[base + k3] = int2(j, asint(max(r, gPbf2.y)));
						--freeSlots;
						break;
					}
				}
			}
		})
}

// Pull each particle toward its springs' rest lengths (position-based, half the correction per side).
[numthreads(256, 1, 1)]
void CSSpringSolve(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) {
		uScratch[id.x] = float4(p.xp, 0);
		return;
	}
	Profile prof = tProfiles[p.profile & 0xFF];
	float   k = saturate(prof.webStrength * prof.stringStiffness);
	float3  dp = 0;
	uint    base = id.x * kSprings;
	if (k > 0) {
		[unroll] for (uint s = 0; s < kSprings; ++s) {
			int2 sp = uSprings[base + s];
			if (sp.x < 0) continue;
			float3 d = uParticles[sp.x].xp - p.xp;
			float  len = length(d);
			if (len < 1e-5) continue;
			dp += d / len * (len - asfloat(sp.y)) * 0.5 * k;
		}
	}
	if (p.attach != -1) dp *= FilmDamp(prof);  // webbing mustn't keep tugging settled film around
	float dlen = length(dp);
	if (dlen > gLimits.y) dp *= gLimits.y / dlen;
	uScratch[id.x] = float4(p.xp + dp, 0);
}

[numthreads(256, 1, 1)]
void CSVelocity(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) return;
	p.v = (p.xp - p.x) / max(gStep.x, 1e-5);
	float speed = length(p.v);
	float limit = p.attach == -1 ? gLimits.x : 40.0;
	if (speed > limit) p.v *= limit / speed;
	p.x = p.xp;
	if (p.attach >= 0) {
		p.local = ToLocal(tColliders[p.attach], p.xp);
	} else if (p.attach == -2 || p.attach == -3) {
		p.local = p.xp;
	}
	uParticles[id.x] = p;
}

// Mesh attachment. Pending film (-3) is placed on the nearest triangle of the body it landed on;
// mesh film is re-projected each substep so sliding walks it across neighbouring triangles,
// and it lets go if it has been pulled well away from the surface.
[numthreads(64, 1, 1)]
void CSMeshResolve(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) return;

	if (IsMesh(p.attach)) {
		float3 bc;
		float  dist;
		uint   t = NearestAround(MeshTri(p.attach), p.x, bc, dist);
		if (dist > gDepth2.w) {
			p.attach = -1;
			p.v = 0;
		} else {
			float3 a, b, c;
			TriVerts(t, a, b, c);
			float3 ng = cross(b - a, c - a);
			ng = dot(ng, ng) > 1e-12 ? normalize(ng) : float3(0, 0, 1);
			float  off = dot(p.x - (a * bc.x + b * bc.y + c * bc.z), ng);
			float  side = p.local.z >= 0 ? 1.0 : -1.0;  // keep the side it landed on
			p.attach = MeshAttach(t);
			p.local = float3(bc.y, bc.z, side * clamp(off * side, 0.01, gPbf2.y * 3.0));
		}
		uParticles[id.x] = p;
		return;
	}
	if (p.attach != -3) return;

	// Pending: search every mesh (body, hands, feet, face) of the actor it landed on, found via
	// the collider it hit. Coarse nearest vertex (every 4th), then refine by hill-climbing.
	int   fb = Fallback(p);
	bool  haveMesh = false;
	uint  bestV = 0;
	float bestD = 1e18;
	if (fb >= 0) {
		int actor = (int)tColliders[fb].acc.w;
		[loop] for (uint k = 0; k < (uint)gMesh.x; ++k) {
			BodyInfo info = tBodies[k];
			if (info.actor != actor || info.vCount == 0) continue;
			haveMesh = true;
			[loop] for (uint v = info.vOff; v < info.vOff + info.vCount; v += 4) {
				float3 d = tSkinned[v].xyz - p.x;
				float  d2 = dot(d, d);
				if (d2 < bestD) { bestD = d2; bestV = v; }
			}
		}
	}
	bool placed = false;
	if (haveMesh) {
		[loop] for (int step = 0; step < 4; ++step) {
			uint start = tAdjStart[bestV], end = min(tAdjStart[bestV + 1], start + 16);
			uint improved = bestV;
			[loop] for (uint i = start; i < end; ++i) {
				uint4 tri = tTris[tAdjList[i]];
				uint  cv[3] = { tri.x, tri.y, tri.z };
				[unroll] for (int k2 = 0; k2 < 3; ++k2) {
					float3 d = tSkinned[cv[k2]].xyz - p.x;
					float  d2 = dot(d, d);
					if (d2 < bestD) { bestD = d2; improved = cv[k2]; }
				}
			}
			if (improved == bestV) break;
			bestV = improved;
		}
		uint start = tAdjStart[bestV];
		if (tAdjStart[bestV + 1] > start) {
			float3 bc;
			float  dist;
			uint   t = NearestAround(tAdjList[start], p.x, bc, dist);
			if (dist < gMesh.z) {
				float3 a, b, c;
				TriVerts(t, a, b, c);
				float3 ng = cross(b - a, c - a);
				ng = dot(ng, ng) > 1e-12 ? normalize(ng) : float3(0, 0, 1);
				float side = dot(p.nLocal, ng) >= 0 ? 1.0 : -1.0;  // outward = the side it hit from
				float off = dot(p.x - (a * bc.x + b * bc.y + c * bc.z), ng);
				p.attach = MeshAttach(t);
				p.local = float3(bc.y, bc.z, side * clamp(off * side, 0.01, gPbf2.y * 3.0));
				placed = true;
			}
		}
	}
	if (!placed) {
		// No mesh for that actor (or too far from it): fall back to the bone, as before.
		if (fb >= 0 && tColliders[fb].valid > 0.5) {
			Collider c = tColliders[fb];
			p.attach = fb;
			p.local = ToLocal(c, p.x);
			p.nLocal = Unrotate(c, p.nLocal);
		} else {
			p.attach = -2;
			p.local = p.x;
		}
	}
	uParticles[id.x] = p;
}

// XSPH viscosity (smooths velocity toward neighbours; film drags fluid along with it) plus a
// cohesion pull that keeps strands and sheets together.
[numthreads(256, 1, 1)]
void CSViscosity(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle p = uParticles[id.x];
	if (!Alive(p)) {
		uScratch[id.x] = float4(p.v, 0);
		return;
	}
	Profile prof = tProfiles[p.profile & 0xFF];
	float3  dv = 0;
	float3  pull = 0;
	float   wsum = 0;
	float   rest = gPbf2.y * 2.0;
	FOR_NEIGHBOURS(p.x,
		if (j != (int)id.x) {
			CParticle q = uParticles[j];
			float3   r = p.x - q.x;
			float    r2 = dot(r, r);
			if (r2 < gKernel.y) {
				float  w = Poly6(r2);
				float3 qv = q.attach != -1 && p.attach == -1 ? 0 : q.v;  // film is ~still relative to free fluid
				dv += (qv - p.v) * w;
				wsum += w;
				float len = sqrt(r2);
				if (len > rest) pull -= (r / max(len, 1e-5)) * (len - rest) * (1.0 - len / gKernel.x);
			}
		})
	float3 v = p.v;
	if (wsum > 0) v += dv * (prof.viscosity * 0.6 / wsum);
	v += pull * (prof.cohesion * prof.surfaceTension * 2.0 / max(gStep.x, 1e-5)) / max(wsum * gKernel.y * gKernel.y * gKernel.y * gKernel.z, 1.0);
	uScratch[id.x] = float4(v, 0);
}

[numthreads(256, 1, 1)]
void CSApplyVelocity(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	if (uParticles[id.x].age >= 0) uParticles[id.x].v = uScratch[id.x].xyz;
}


// Classic particles -> FluidFX particles (render, shape pass, motion vectors) and hash positions.
[numthreads(256, 1, 1)]
void CSExport(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= gCounts.x) return;
	CParticle c = uParticles[id.x];
	Particle  o = (Particle)0;
	if (!Alive(c)) {
		uOut[id.x] = o;
		uPredOut[id.x] = float4(c.x, 0);
		return;
	}
	Profile pr = tProfiles[c.profile & 0xFF];
	o.pos = c.x;
	o.vel = c.v;
	o.age = c.age;
	o.profile = c.profile & 0xFF;
	o.radius = gPbf2.y;
	o.serial = c.serial;
	o.parent = c.parent;
	o.parentSerial = c.parentSerial;
	o.flags = FLAG_ALIVE;
	o.wet = 1.0f;
	o.normal = float3(0, 0, 1);
	if (c.attach != -1) {
		float3 base, n;
		FilmFrame(c, base, n);
		o.normal = n;
		o.flags |= FLAG_STUCK;
		if (IsMesh(c.attach)) {
			// on a skin triangle, in FluidFX's convention: the coating pass splats it into that
			// body's texture space (FLAG_MESH: attachBones = triangle, local0 = b1, b2, offset)
			o.flags |= FLAG_MESH;
			o.attachBones = MeshTri(c.attach);
			o.local0 = c.local;
			o.attachGen = MeshGeneration;
		} else if (c.attach >= 0 || c.attach == -3) {
			o.flags |= FLAG_ATTACHED;  // on a character, riding a bone (or about to be placed)
		}
		o.wet = saturate((ResidueLife(pr) - c.age) / 3.0);  // residue fades out at the end of its life
	}
	uOut[id.x] = o;
	uPredOut[id.x] = float4(c.x, 1);
}
