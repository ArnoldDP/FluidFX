// FluidFX simulation: clear, emit, and a position-based fluid solve (Macklin & Mueller 2013)
// with rope links, skin-mesh / bone / depth collision and sticking.

#include "FluidCommon.hlsli"

RWStructuredBuffer<Particle> Particles : register(u0);
RWStructuredBuffer<float4>   Pred      : register(u1);  // predicted position, w = solve role
RWStructuredBuffer<float>    Lambda    : register(u2);
RWStructuredBuffer<float4>   Scratch   : register(u3);
RWStructuredBuffer<int>      CellHead  : register(u4);
RWStructuredBuffer<int>      CellNext  : register(u5);
// D3D11 guarantees 8 compute UAV slots: the shape pass (CSAniso, compiled with ANISO_PASS) binds
// its drawn shapes there; every other pass binds the web/drip links in u6 instead.
#ifdef ANISO_PASS
RWStructuredBuffer<Splat>    Splats    : register(u6);  // drawn shapes for the renderer
RWStructuredBuffer<float4>   ShapeHist : register(u7);  // 3 per slot: last frame's drawn offset + shape
#else
RWStructuredBuffer<uint4>    Bonds     : register(u6);  // web/drip links, BONDS_PER_PARTICLE per slot
#endif

StructuredBuffer<Spawn>      Spawns    : register(t0);
StructuredBuffer<Profile>    Profiles  : register(t1);
Texture2D<float>             SceneDepth : register(t2);
StructuredBuffer<Bone>       Bones     : register(t3);

cbuffer PbfCB : register(b5)
{
	float KernelH;         // neighbour radius (game units)
	float KernelH2;
	float Poly6Coef;
	float SpikyCoef;       // negative: gradient points toward the neighbour
	float RestDensity;
	float InvRestDensity;
	float Relaxation;      // epsilon in the lambda denominator
	float MaxCorrection;   // per-iteration position change cap
	float ScorrK;
	float WDeltaQ;         // Poly6 at 0.2 h, for the artificial pressure term
	float CohesionRate;
	float ViscosityRate;
	uint  CellHashMask;
	uint  PbfEnabled;
	uint2 PbfPad;
	float AnisoAmount;     // 0 = round, 1 = fully shaped by neighbours
	float MaxStretch;      // longest : shortest axis cap
	float MotionStretch;   // airborne drops stretched along their path
	float FilmSpread;      // stuck fluid drawn as flat discs this much wider
	float ShapeBlend;      // weight of this frame's shape vs last frame's (anti-flicker)
	float RenderScale;     // drawn size relative to the simulated radius
	float FlattenWorld;    // 1 = fluid on the world is drawn as flat discs too
	float FlattenActors;   // 1 = fluid on characters is drawn as flat discs (0 = 3D like the world)
};

// Pin a just-stuck particle to the two nearest actor bones (if any are within reach).
void TryAttach(inout Particle p)
{
	uint  b0 = 0xFFFFu, b1 = 0xFFFFu;
	float s0 = 1e9f, s1 = 1e9f, d0 = 0, d1 = 0;
	for (uint i = 0; i < MAX_BONES; ++i) {
		Bone b = Bones[i];
		if (b.generation == 0)
			continue;
		float d = distance(p.pos, float3(b.row0.w, b.row1.w, b.row2.w));
		float reach = b.radius * AttachReach;
		if (d > reach)
			continue;
		float score = d / max(reach, 0.01f);
		if (score < s0) {
			s1 = s0; b1 = b0; d1 = d0;
			s0 = score; b0 = i; d0 = d;
		} else if (score < s1) {
			s1 = score; b1 = i; d1 = d;
		}
	}
	if (b0 == 0xFFFFu)
		return;
	if (b1 == 0xFFFFu) {
		b1 = b0;
		d1 = d0;
	}
	Bone B0 = Bones[b0];
	Bone B1 = Bones[b1];
	float w0 = 1.0f / (d0 + 0.5f);
	float w1 = 1.0f / (d1 + 0.5f);
	p.attachBones = b0 | (b1 << 16);
	p.attachGen = (B0.generation & 0xFFFFu) | ((B1.generation & 0xFFFFu) << 16);
	p.attachWeight = b0 == b1 ? 1.0f : w0 / (w0 + w1);
	p.local0 = WorldToBone(B0, p.pos);
	p.local1 = WorldToBone(B1, p.pos);
	p.flags |= FLAG_ATTACHED;
}


// ---- skin meshes ------------------------------------------------------------------------

StructuredBuffer<float4> Skinned  : register(t4);
StructuredBuffer<uint4>  MeshTris : register(t5);
StructuredBuffer<uint>   AdjStart : register(t6);
StructuredBuffer<uint>   AdjList  : register(t7);
StructuredBuffer<int>    TriHead  : register(t8);
StructuredBuffer<int>    TriNext  : register(t9);

// Closest point on triangle (Ericson, Real-Time Collision Detection 5.1.5); returns barycentrics.
float3 ClosestBary(float3 p, float3 a, float3 b, float3 c)
{
	float3 ab = b - a, ac = c - a, ap = p - a;
	float d1 = dot(ab, ap), d2 = dot(ac, ap);
	if (d1 <= 0 && d2 <= 0) return float3(1, 0, 0);
	float3 bp = p - b;
	float d3 = dot(ab, bp), d4 = dot(ac, bp);
	if (d3 >= 0 && d4 <= d3) return float3(0, 1, 0);
	float vc = d1 * d4 - d3 * d2;
	if (vc <= 0 && d1 >= 0 && d3 <= 0) { float v = d1 / (d1 - d3); return float3(1 - v, v, 0); }
	float3 cp = p - c;
	float d5 = dot(ab, cp), d6 = dot(ac, cp);
	if (d6 >= 0 && d5 <= d6) return float3(0, 0, 1);
	float vb = d5 * d2 - d1 * d6;
	if (vb <= 0 && d2 >= 0 && d6 <= 0) { float w = d2 / (d2 - d6); return float3(1 - w, 0, w); }
	float va = d3 * d6 - d5 * d4;
	if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) { float w = (d4 - d3) / ((d4 - d3) + (d5 - d6)); return float3(0, 1 - w, w); }
	float denom = 1.0f / (va + vb + vc);
	float v2 = vb * denom, w2 = vc * denom;
	return float3(1 - v2 - w2, v2, w2);
}

void TriVerts(uint t, out float3 a, out float3 b, out float3 c)
{
	uint4 tri = MeshTris[t];
	a = Skinned[tri.x].xyz;
	b = Skinned[tri.y].xyz;
	c = Skinned[tri.z].xyz;
}

float3 TriNormal(float3 a, float3 b, float3 c)
{
	float3 n = cross(b - a, c - a);
	return dot(n, n) > 1e-12f ? normalize(n) : float3(0, 0, 1);
}

// Nearest skin triangle to p within `reach` (3x3x3 hash cells). False if none.
bool MeshNearest(float3 p, float reach, out uint triOut, out float3 baryOut, out float3 cpOut)
{
	triOut = 0;
	baryOut = float3(1, 0, 0);
	cpOut = p;
	if (!MeshEnabled || MeshTriCount == 0)
		return false;
	float best = reach * reach;
	bool found = false;
	int3 cell = int3(floor(p / MeshCell));
	[loop] for (int dz = -1; dz <= 1; ++dz)
	[loop] for (int dy = -1; dy <= 1; ++dy)
	[loop] for (int dx = -1; dx <= 1; ++dx) {
		int t = TriHead[TriHash(cell + int3(dx, dy, dz))];
		uint guard = 0;
		[loop] while (t >= 0 && guard++ < 96) {
			float3 a, b, c;
			TriVerts(uint(t), a, b, c);
			float3 bc = ClosestBary(p, a, b, c);
			float3 cp = a * bc.x + b * bc.y + c * bc.z;
			float3 d = p - cp;
			float d2 = dot(d, d);
			if (d2 < best) {
				best = d2;
				found = true;
				triOut = uint(t);
				baryOut = bc;
				cpOut = cp;
			}
			t = TriNext[t];
		}
	}
	return found;
}

// Best triangle around triangle t's three vertices for point p: walks film across the surface.
uint NearestAround(uint t, float3 p, out float3 bary)
{
	uint4 tri = MeshTris[t];
	uint best = t;
	float bestD = 1e9f;
	bary = float3(1, 0, 0);
	uint verts[3] = { tri.x, tri.y, tri.z };
	[unroll] for (int k = 0; k < 3; ++k) {
		uint start = AdjStart[verts[k]];
		uint end = min(AdjStart[verts[k] + 1], start + 16);
		[loop] for (uint i = start; i < end; ++i) {
			uint cand = AdjList[i];
			float3 a, b, c;
			TriVerts(cand, a, b, c);
			float3 bc = ClosestBary(p, a, b, c);
			float d = length(p - (a * bc.x + b * bc.y + c * bc.z));
			if (d < bestD) {
				bestD = d;
				best = cand;
				bary = bc;
			}
		}
	}
	return best;
}

// Where a mesh-pinned particle sits now: barycentric point + offset along the triangle normal.
void MeshFrame(Particle p, out float3 pos, out float3 n)
{
	float3 a, b, c;
	TriVerts(p.attachBones, a, b, c);
	float3 ng = TriNormal(a, b, c);
	float3 bc = float3(1.0f - p.local0.x - p.local0.y, p.local0.x, p.local0.y);
	pos = a * bc.x + b * bc.y + c * bc.z + ng * p.local0.z;
	n = p.local0.z >= 0 ? ng : -ng;
}

// Pin p to triangle t at barycentrics bc, resting `offset` off the surface on the side it came from.
void PinToMesh(inout Particle p, uint t, float3 bc, float3 fromPos, float offset)
{
	float3 a, b, c;
	TriVerts(t, a, b, c);
	float3 ng = TriNormal(a, b, c);
	float3 cp = a * bc.x + b * bc.y + c * bc.z;
	float side = dot(fromPos - cp, ng);
	float o = side >= 0 ? offset : -offset;
	p.attachBones = t;
	p.local0 = float3(bc.y, bc.z, o);
	p.attachGen = MeshGeneration & 0xFFFFu;
	p.flags = (p.flags | FLAG_STUCK | FLAG_MESH) & ~FLAG_ATTACHED;
	p.normal = o >= 0 ? ng : -ng;
	p.pos = cp + p.normal * offset;
	p.vel = 0;
}

// Sweep a moving particle against the skinned mesh. Testing only the predicted endpoint lets a
// fast particle tunnel through a thin body between frames. Walk the segment in radius-sized steps
// and keep the earliest contact so the particle is placed on the side it approached from.
bool MeshSweep(float3 fromPos, inout float3 toPos, float reach, float radius,
	out uint triOut, out float3 baryOut, out float3 cpOut, out float3 normalOut)
{
	triOut = 0;
	baryOut = float3(1, 0, 0);
	cpOut = toPos;
	normalOut = float3(0, 0, 1);
	float3 travel = toPos - fromPos;
	float travelLen = length(travel);
	uint steps = (uint)clamp(ceil(travelLen / max(radius * 0.75f, 0.25f)), 1.0f, 48.0f);
	[loop] for (uint step = 1; step <= steps; ++step) {
		float3 samplePos = lerp(fromPos, toPos, (float)step / steps);
		uint tri;
		float3 bary, cp;
		if (!MeshNearest(samplePos, reach, tri, bary, cp))
			continue;

		float3 a, b, c;
		TriVerts(tri, a, b, c);
		float3 ng = TriNormal(a, b, c);
		float side = dot(fromPos - cp, ng);
		if (abs(side) < 1e-4f)
			side = dot(samplePos - cp, ng);
		normalOut = side >= 0.0f ? ng : -ng;
		triOut = tri;
		baryOut = bary;
		cpOut = cp;

		// Slide the rest of the step along the surface instead of allowing it through the body.
		float3 remainder = toPos - samplePos;
		float inward = dot(remainder, normalOut);
		if (inward < 0.0f)
			remainder -= normalOut * inward;
		toPos = cp + normalOut * radius + remainder;
		return true;
	}
	return false;
}

// Position of an attached particle from its bones; false if either bone's actor is gone.
bool AttachedPosition(Particle p, out float3 pos)
{
	uint b0 = p.attachBones & 0xFFFFu;
	uint b1 = p.attachBones >> 16;
	Bone B0 = Bones[b0];
	Bone B1 = Bones[b1];
	pos = p.pos;
	if ((B0.generation & 0xFFFFu) != (p.attachGen & 0xFFFFu) || (B1.generation & 0xFFFFu) != (p.attachGen >> 16))
		return false;
	pos = BoneToWorld(B0, p.local0) * p.attachWeight + BoneToWorld(B1, p.local1) * (1.0f - p.attachWeight);
	return true;
}

[numthreads(256, 1, 1)]
void CSClear(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Capacity)
		return;
	Particle p = (Particle)0;
	Particles[id.x] = p;
#ifndef ANISO_PASS
	[unroll] for (uint k = 0; k < BONDS_PER_PARTICLE; ++k)
		Bonds[id.x * BONDS_PER_PARTICLE + k] = 0;
#endif
}

[numthreads(64, 1, 1)]
void CSEmit(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= SpawnCount)
		return;
	Spawn s = Spawns[id.x];
	Particle p = (Particle)0;
	p.pos = s.pos;
	p.vel = s.vel;
	p.age = 0;
	p.life = 0;
	p.normal = float3(0, 0, 1);
	p.wet = 1.0f;
	p.profile = s.profile;
	p.parent = s.parent;
	p.serial = s.serial;
	p.parentSerial = s.parentSerial;
	p.radius = s.radius;
	p.rest = s.rest;
	p.flags = FLAG_ALIVE;
	p.attachBones = s.sideSlot;
	p.attachGen = s.sideSerial;
	p.attachWeight = 1.0f;
	p.local0 = s.side;
	p.local1 = float3(s.sideRest, s.sideMax, s.fanOffset);
	Particles[s.slot] = p;
#ifndef ANISO_PASS
	[unroll] for (uint k = 0; k < BONDS_PER_PARTICLE; ++k)
		Bonds[s.slot * BONDS_PER_PARTICLE + k] = 0;  // a reused slot starts with no links
#endif
}

float LoadDepth(float2 uv)
{
	int2 px = int2(uv * Screen.xy);
	px = clamp(px, int2(0, 0), int2(Screen.xy) - 1);
	return SceneDepth.Load(int3(px, 0));
}

// Surface sample at a screen position: camera-relative point and normal from depth neighbours.
bool SampleSurface(float2 uv, out float3 surf, out float3 n)
{
	surf = 0;
	n = float3(0, 0, 1);
	float d = LoadDepth(uv);
	if (IsSky(d))
		return false;
	surf = Reconstruct(uv, d);
	float2 dx = float2(Screen.z * 2.0f, 0);
	float2 dy = float2(0, Screen.w * 2.0f);
	float dR = LoadDepth(uv + dx);
	float dD = LoadDepth(uv + dy);
	if (IsSky(dR) || IsSky(dD))
		return true;
	float3 pR = Reconstruct(uv + dx, dR);
	float3 pD = Reconstruct(uv + dy, dD);
	float3 c = cross(pD - surf, pR - surf);
	float len = length(c);
	if (len > 1e-6f) {
		n = c / len;
		if (dot(n, -surf) < 0)  // face the camera
			n = -n;
	}
	return true;
}

// ---- position-based fluids --------------------------------------------------------------
// Per frame: CSPredict -> CSHashClear -> CSHashBuild -> (CSLambda -> CSDelta -> CSApply) x N
//            -> CSVelocity -> CSFinalize
// Pred.w: 0 = dead/not in the solve, 1 = free fluid, 2 = fixed (stuck: a boundary the free
// fluid beads up and merges on, without being moved by it).

#define PRED_FREE 1.0f
#define PRED_FIXED 2.0f
#define PRED_FILM 3.0f   // landed on skin or the world: stays on its surface, but spreads, piles up and levels

int3 CellOf(float3 p) { return int3(floor(p / KernelH)); }

uint HashCell(int3 c)
{
	return ((uint)(c.x * 73856093) ^ (uint)(c.y * 19349663) ^ (uint)(c.z * 83492791)) & CellHashMask;
}

float Poly6(float r2)
{
	float d = KernelH2 - r2;
	return d > 0 ? Poly6Coef * d * d * d : 0;
}

float3 SpikyGrad(float3 r, float len)
{
	float d = KernelH - len;
	return (len > 1e-5f && d > 0) ? SpikyCoef * d * d * (r / len) : 0;
}

#define FOR_NEIGHBOURS(POS, BODY)                                         \
	{                                                                     \
		int3 _c = CellOf(POS);                                            \
		[loop] for (int _dz = -1; _dz <= 1; ++_dz)                        \
		[loop] for (int _dy = -1; _dy <= 1; ++_dy)                        \
		[loop] for (int _dx = -1; _dx <= 1; ++_dx) {                      \
			int j = CellHead[HashCell(_c + int3(_dx, _dy, _dz))];         \
			uint _guard = 0;                                              \
			[loop] while (j >= 0 && _guard++ < 64) {                      \
				BODY                                                      \
				j = CellNext[j];                                          \
			}                                                             \
		}                                                                 \
	}

uint SlotOf(uint id) { return (RangeStart + id) % Capacity; }

[numthreads(256, 1, 1)]
void CSPredict(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0) {
		Pred[slot] = float4(p.pos, 0);
		return;
	}

	Profile pr = Profiles[p.profile];
	float dt = DeltaTime;
	p.age += dt;

	if (p.flags & FLAG_MESH) {
		p.wet -= pr.absorbRate * dt;
		// triangle numbering changed (a body loaded, unloaded or changed shape): re-place on
		// whatever skin is under the particle now, or let it fall
		if ((p.attachGen & 0xFFFFu) != (MeshGeneration & 0xFFFFu) || p.attachBones >= MeshTriCount) {
			uint t;
			float3 bc, cp;
			if (MeshNearest(p.pos, p.radius * MeshReach * 3.0f, t, bc, cp)) {
				PinToMesh(p, t, bc, p.pos + p.normal, p.radius * 0.25f);
			} else {
				p.flags &= ~(FLAG_STUCK | FLAG_MESH);
				p.vel = 0;
			}
		} else {
			float3 pos, n;
			MeshFrame(p, pos, n);
			// drip: slide downhill along the surface, walking onto neighbouring triangles
			float3 g = float3(0, 0, -Gravity * pr.gravity);
			float3 slide = (g - n * dot(g, n)) * (1.0f - saturate(pr.viscosity)) * 0.004f * dt;
			if (dot(slide, slide) > 1e-10f) {
				float3 bc;
				uint t = NearestAround(p.attachBones, pos + slide, bc);
				p.attachBones = t;
				p.local0.xy = bc.yz;
				MeshFrame(p, pos, n);
			}
			p.vel = (pos - p.pos) / max(dt, 1e-4f);
			p.pos = pos;
			p.normal = n;
		}
	} else if (p.flags & FLAG_ATTACHED) {
		// riding an actor's bones, dripping a little downhill
		p.wet -= pr.absorbRate * dt;
		float3 pos;
		if (!AttachedPosition(p, pos)) {
			p.flags &= ~(FLAG_STUCK | FLAG_ATTACHED);  // actor gone: let it fall
			p.vel = 0;
		} else {
			float drip = Gravity * pr.gravity * (1.0f - saturate(pr.viscosity)) * 0.004f;
			pos.z -= drip * dt;
			p.vel = (pos - p.pos) / max(dt, 1e-4f);
			p.pos = pos;
			if (drip > 0.0f) {
				uint b0 = p.attachBones & 0xFFFFu;
				uint b1 = p.attachBones >> 16;
				p.local0 = WorldToBone(Bones[b0], pos);
				p.local1 = WorldToBone(Bones[b1], pos);
			}
		}
	} else if (p.flags & FLAG_STUCK) {
		// on the world: absorbed over time, sliding slowly downhill the thinner it is. Its spot on
		// the surface (local0) and its height above it (local1.x) are tracked separately so it can
		// pile up and level out.
		p.wet -= pr.absorbRate * dt;
		float3 fn = dot(p.normal, p.normal) > 0.5f ? normalize(p.normal) : float3(0, 0, 1);
		float3 g = float3(0, 0, -Gravity * pr.gravity);
		float3 tangent = g - fn * dot(g, fn);
		p.vel = tangent * (1.0f - saturate(pr.viscosity)) * 0.015f;
		p.local0 += p.vel * dt;
		p.pos = p.local0 + fn * max(p.local1.x, p.radius * 0.3f);
		// if the surface moved away (actor shifted), let it fall again
		if (DepthCollision) {
			float3 rel = p.pos - EyePos;
			float2 uv;
			float z;
			if (ProjectToScreen(rel, uv, z)) {
				float3 surf, n;
				bool hasSurf = SampleSurface(uv, surf, n);
				float pDist = dot(rel, ViewForward);
				float sDist = hasSurf ? dot(surf, ViewForward) : 1e9f;
				if (!hasSurf || pDist < sDist - CollisionThickness * 2.0f) {
					p.flags &= ~FLAG_STUCK;
					p.vel = 0;
				}
			}
		}
	}

	if ((p.flags & FLAG_STUCK) && p.wet <= 0.0f)
		p.flags = 0;

	if ((p.flags & FLAG_ALIVE) == 0) {
		Pred[slot] = float4(p.pos, 0);
	} else if (p.flags & FLAG_ATTACHED) {
		Pred[slot] = float4(p.pos, PRED_FIXED);  // bone-pinned (clothing, creatures): a fixed boundary
	} else if (p.flags & FLAG_STUCK) {
		Pred[slot] = float4(p.pos, PbfEnabled ? PRED_FILM : PRED_FIXED);
	} else {
		// free fluid: forces, then predict (a drip's bead is heavier, so it pulls its strand down)
		p.vel.z -= Gravity * pr.gravity * dt * ((p.flags & FLAG_BEAD) ? 1.0f + pr.beadWeight : 1.0f);
		p.vel *= 1.0f / (1.0f + pr.drag * 10.0f * dt);
		Pred[slot] = float4(p.pos + p.vel * dt, PRED_FREE);
	}
	Particles[slot] = p;
}

[numthreads(256, 1, 1)]
void CSHashClear(uint3 id : SV_DispatchThreadID)
{
	if (id.x <= CellHashMask)
		CellHead[id.x] = -1;
}

[numthreads(256, 1, 1)]
void CSHashBuild(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	float4 x = Pred[slot];
	if (x.w <= 0.0f) {
		CellNext[slot] = -1;
		return;
	}
	int prev;
	InterlockedExchange(CellHead[HashCell(CellOf(x.xyz))], int(slot), prev);
	CellNext[slot] = prev;
}

#ifndef ANISO_PASS
// Webs and drips (viscoelastic links, after Clavet et al. 2005 / the old cum-shader webbing).
// Each particle keeps up to BONDS_PER_PARTICLE links to fluid it touched. A held link lengthens
// past a yield point (so strands thin and sag instead of snapping at once) and snaps past the
// profile's max length. Links form where webbing reads well: landed fluid on two surfaces facing
// each other (skin on skin), a free drop meeting landed fluid, or two slow loose drops - never
// within fast-flying streams, which would turn a shot into jelly. Landed fluid that has collected
// on an underside occasionally lets go as a bead that stays linked to where it came from: a drip.
[numthreads(256, 1, 1)]
void CSBondUpdate(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	float4 xi = Pred[slot];
	if (xi.w <= 0.0f)
		return;
	Particle p = Particles[slot];
	Profile pr = Profiles[p.profile];
	if (pr.webStrength <= 0.0f && pr.dripRate <= 0.0f)
		return;

	uint base = slot * BONDS_PER_PARTICLE;
	uint4 b[BONDS_PER_PARTICLE];
	uint freeCount = 0;
	[unroll] for (uint k = 0; k < BONDS_PER_PARTICLE; ++k) {
		b[k] = Bonds[base + k];
		if (b[k].y == 0) {
			++freeCount;
			continue;
		}
		Particle q = Particles[b[k].x];
		if ((q.flags & FLAG_ALIVE) == 0 || q.serial != b[k].y) {
			b[k] = 0;
			++freeCount;
			continue;
		}
		float L = distance(xi.xyz, Pred[b[k].x].xyz);
		float rest = asfloat(b[k].z);
		float birthSigned = asfloat(b[k].w);
		bool drip = birthSigned < 0.0f;
		float birth = max(abs(birthSigned), 0.05f);
		// Volume is conserved (OStrands): radius = r0 * sqrt(birth / L). It snaps once thinned to 30%,
		// i.e. stretched to ~11x its starting length, or past the profile's max length, or (a drip)
		// when it has hung too long.
		bool snap = L > max(pr.webMaxLength, 0.5f) || L > birth * 11.0f;
		if (drip)
			snap = snap || p.age > max(pr.dripLife, 0.5f);
		if (snap) {
			b[k] = 0;
			++freeCount;
			if (drip)
				p.flags &= ~FLAG_BEAD;  // let go of the bead: it falls
			continue;
		}
		if (drip) {
			// a drip keeps lengthening on its own timer
			rest *= exp(DeltaTime / max(pr.dripStretch, 0.05f));
		} else {
			// plastic yield: held stretched past 15%, the strand's rest length creeps toward it
			float yieldL = rest * 1.15f;
			if (L > yieldL)
				rest += (L - yieldL) * saturate(pr.webPlasticity * 4.0f * DeltaTime);
		}
		b[k].z = asuint(rest);
	}

	bool stuck = (p.flags & FLAG_STUCK) != 0;
	bool linkedStream = p.parentSerial != 0 || p.attachGen != 0;
	float r = p.radius;
	float3 ni = dot(p.normal, p.normal) > 0.5f ? normalize(p.normal) : float3(0, 0, 1);

	// drips: landed fluid on a clearly downward-facing surface (under the chin, breasts, belly)
	// lets go on a random timer as a bead linked to the fluid it hangs from. A thin coating
	// drips too; more fluid around it drips more often.
	if (stuck && pr.dripRate > 0.0f && (p.flags & FLAG_ATTACHED) == 0) {
		float hang = saturate((-ni.z - 0.25f) / 0.5f);  // 0 facing sideways or up, 1 facing down
		if (hang > 0.0f) {
			uint filmCount = 0;
			int anchor = -1;
			float best = 1e9f;
			FOR_NEIGHBOURS(xi.xyz,
				if (j != int(slot) && Pred[j].w == PRED_FILM) {
					float d = distance(xi.xyz, Pred[j].xyz);
					if (d < KernelH) {
						++filmCount;
						if (d < best) {
							best = d;
							anchor = j;
						}
					}
				})
			float load = saturate(float(filmCount) / 4.0f);
			float rate = pr.dripRate * hang * (0.25f + 0.75f * load);  // drips per second
			float rnd = Hash(p.serial * 2654435761u + uint(Time * 97.0f));
			if (anchor >= 0 && rnd < 1.0f - exp(-rate * DeltaTime)) {
				// let go: a free bead, bigger than before, linked to the fluid it came from
				Particle a = Particles[anchor];
				p.flags = FLAG_ALIVE | FLAG_BEAD;
				p.attachGen = 0;          // its attachment fields no longer mean anything
				p.local1 = 0;
				p.parentSerial = 0;
				p.radius = r * (1.0f + pr.beadSize);
				p.vel = float3(0, 0, -5.0f);
				p.age = 0.08f;            // past the spawn grace, so it can land again
				Particles[slot] = p;
				Pred[slot] = float4(xi.xyz, PRED_FREE);  // free from this frame's solve on
				[unroll] for (uint k2 = 0; k2 < BONDS_PER_PARTICLE; ++k2)
					b[k2] = 0;
				b[0] = uint4(uint(anchor), a.serial, asuint(max(best, r)), asuint(-max(best, r)));  // negative: a drip link
				[unroll] for (uint k3 = 0; k3 < BONDS_PER_PARTICLE; ++k3)
					Bonds[base + k3] = b[k3];
				return;
			}
		}
	}

	// form new web links with touching fluid
	if (pr.webStrength > 0.0f && freeCount > 0 && !(linkedStream && !stuck)) {
		float reach = r * 2.4f;
		FOR_NEIGHBOURS(xi.xyz,
			if (freeCount > 0 && j != int(slot)) {
				float4 xj = Pred[j];
				float d = distance(xi.xyz, xj.xyz);
				if (xj.w > 0.0f && d < reach) {
					Particle q = Particles[j];
					bool qStuck = (q.flags & FLAG_STUCK) != 0;
					bool ok = Profiles[q.profile].webStrength > 0.0f;
					if (stuck && qStuck) {
						// landed on both ends: only across surfaces facing each other (skin on skin)
						float3 nj = dot(q.normal, q.normal) > 0.5f ? normalize(q.normal) : float3(0, 0, 1);
						ok = ok && dot(ni, nj) < -0.2f;
					} else if (!stuck && !qStuck) {
						// both loose: only slow drops, never strands of a flying stream
						ok = ok && q.parentSerial == 0 && q.attachGen == 0 && length(p.vel - q.vel) < 40.0f;
					}
					[unroll] for (uint k4 = 0; k4 < BONDS_PER_PARTICLE; ++k4)
						ok = ok && !(b[k4].y != 0 && b[k4].x == uint(j));
					if (ok) {
						[unroll] for (uint k5 = 0; k5 < BONDS_PER_PARTICLE; ++k5) {
							if (ok && b[k5].y == 0) {
								float rl = max(d, r);
								b[k5] = uint4(uint(j), q.serial, asuint(rl), asuint(rl));
								ok = false;
								--freeCount;
							}
						}
					}
				}
			})
	}

	[unroll] for (uint k6 = 0; k6 < BONDS_PER_PARTICLE; ++k6)
		Bonds[base + k6] = b[k6];
	Particles[slot].flags = p.flags;  // a snapped drip drops its bead flag
}
#endif

// Density constraint (compression only, so spray doesn't clump from tensile instability):
// lambda_i = -C_i / (sum |grad C|^2 + eps)
[numthreads(256, 1, 1)]
void CSLambda(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	float4 xi = Pred[slot];
	if (xi.w != PRED_FREE && xi.w != PRED_FILM) {
		Lambda[slot] = 0;
		return;
	}
	float rho = 0;
	float3 gradI = 0;
	float sumGrad2 = 0;
	FOR_NEIGHBOURS(xi.xyz,
		float3 r = xi.xyz - Pred[j].xyz;
		float r2 = dot(r, r);
		if (r2 < KernelH2) {
			rho += Poly6(r2);
			if (j != int(slot)) {
				float3 g = SpikyGrad(r, sqrt(r2)) * InvRestDensity;
				gradI += g;
				sumGrad2 += dot(g, g);
			}
		})
	sumGrad2 += dot(gradI, gradI);
	float C = max(rho * InvRestDensity - 1.0f, 0.0f);
	Lambda[slot] = -C / (sumGrad2 + Relaxation);
}

[numthreads(256, 1, 1)]
void CSDelta(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	float4 xi = Pred[slot];
	if (xi.w != PRED_FREE && xi.w != PRED_FILM) {
		Scratch[slot] = xi;
		return;
	}
	float li = Lambda[slot];
	float3 dp = 0;
	Particle self = Particles[slot];
	float linkedEase = 1.0f;
	if (self.parentSerial != 0 || self.attachGen != 0)
		linkedEase = 1.0f - 0.9f * saturate(Profiles[self.profile].stringiness);
	FOR_NEIGHBOURS(xi.xyz,
		if (j != int(slot)) {
			float3 r = xi.xyz - Pred[j].xyz;
			float r2 = dot(r, r);
			if (r2 < KernelH2) {
				float w = Poly6(r2) / WDeltaQ;
				float scorr = -ScorrK * w * w * w * w;  // artificial pressure: keeps spacing even
				// a fixed (stuck) neighbour can't move, so this particle takes the whole correction
				float lj = (Pred[j].w == PRED_FREE || Pred[j].w == PRED_FILM) ? Lambda[j] : li;
				dp += (li + lj + scorr) * SpikyGrad(r, sqrt(r2));
			}
		})
	dp *= InvRestDensity * linkedEase;
	if (xi.w == PRED_FILM) {
		// Landed fluid: spreads along its surface (as freely as the profile allows, less when thick)
		// and can only be pushed away from the surface, never into it, so it piles up.
		Profile spr = Profiles[self.profile];
		float3 fn = dot(self.normal, self.normal) > 0.5f ? normalize(self.normal) : float3(0, 0, 1);
		float dn = dot(dp, fn);
		float mobility = saturate(spr.spreadiness) * (1.0f - 0.8f * saturate(spr.viscosity));
		dp = (dp - fn * dn) * mobility + fn * max(dn, 0.0f);
	}
	float dl = length(dp);
	if (dl > MaxCorrection)
		dp *= MaxCorrection / dl;  // a dense burst can't fling particles out
	Scratch[slot] = float4(xi.xyz + dp, xi.w);
}

[numthreads(256, 1, 1)]
void CSApply(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	if (Pred[slot].w == PRED_FREE || Pred[slot].w == PRED_FILM)
		Pred[slot] = Scratch[slot];
}

// Solved velocities, so the finalize pass can read neighbours' without racing their writes.
[numthreads(256, 1, 1)]
void CSVelocity(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	float4 x = Pred[slot];
	Particle p = Particles[slot];
	float3 v = x.w == PRED_FREE ? (x.xyz - p.pos) / max(DeltaTime, 1e-4f) : p.vel;
	Scratch[slot] = float4(v, x.w);
}

[numthreads(256, 1, 1)]
void CSFinalize(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	float4 xi = Pred[slot];
	if (xi.w == PRED_FILM) {
		// Landed fluid moved by the solve: keep its sideways motion along the surface, take its
		// height above the surface from the solve, and let the pile slump back down over time.
		Particle p = Particles[slot];
		Profile pr = Profiles[p.profile];
		float3 moved = xi.xyz - p.pos;
		float r = p.radius;
		float hmin = r * ((p.flags & FLAG_MESH) ? 0.2f : 0.3f);
		float hmax = r * max(pr.buildup, 0.3f);
		float slump = pr.leveling * r * 2.0f * DeltaTime;
		if (p.flags & FLAG_MESH) {
			float3 pos, n;
			MeshFrame(p, pos, n);  // n points to the side the fluid sits on
			float side = p.local0.z >= 0 ? 1.0f : -1.0f;
			float h = clamp(abs(p.local0.z) + dot(moved, n) - slump, hmin, hmax);
			float3 target = pos + (moved - n * dot(moved, n));
			float3 bc;
			uint t = NearestAround(p.attachBones, target, bc);
			p.attachBones = t;
			p.local0 = float3(bc.y, bc.z, side * h);
			MeshFrame(p, pos, n);
			p.pos = pos;
			p.normal = n;
		} else {
			float3 n = dot(p.normal, p.normal) > 0.5f ? normalize(p.normal) : float3(0, 0, 1);
			p.local0 += moved - n * dot(moved, n);
			p.local1.x = clamp(max(p.local1.x, hmin) + dot(moved, n) - slump, hmin, hmax);
			p.pos = p.local0 + n * p.local1.x;
		}
		Particles[slot] = p;
		return;
	}
	if (xi.w != PRED_FREE)
		return;  // bone-pinned fluid was finished in CSPredict
	Particle p = Particles[slot];
	Profile pr = Profiles[p.profile];
	float dt = DeltaTime;
	float rnd = Hash(p.serial * 7919u + uint(Time * 60.0f));

	float3 v = Scratch[slot].xyz;
	float3 newPos = xi.xyz;

	if (PbfEnabled) {
		// XSPH viscosity: thick fluid moves as one mass; stuck fluid drags free fluid along.
		// Cohesion: neighbours a little further apart than rest pull together (beads, merging).
		float3 dv = 0;
		float3 pull = 0;
		float wsum = 0;
		float npull = 0;
		float rest = p.radius * 2.0f;
		FOR_NEIGHBOURS(xi.xyz,
			if (j != int(slot)) {
				float3 r = xi.xyz - Pred[j].xyz;
				float r2 = dot(r, r);
				if (r2 < KernelH2) {
					float w = Poly6(r2);
					dv += (Scratch[j].xyz - v) * w;
					wsum += w;
					float len = sqrt(r2);
					if (len > rest) {
						pull -= (r / max(len, 1e-5f)) * (len - rest) * (1.0f - len / KernelH);
						npull += 1.0f;
					}
				}
			})
		if (wsum > 0)
			v += dv * (saturate(pr.viscosity) * ViscosityRate / wsum);
		// ropes and ribbons: their links decide the shape, so cohesion mustn't crumple them
		float linkedEase = (p.parentSerial != 0 || p.attachGen != 0) ? 1.0f - 0.9f * saturate(pr.stringiness) : 1.0f;
		if (npull > 0)
			v += pull * (pr.cohesion * CohesionRate / npull) * linkedEase;
	}

	// Rope: an inextensible-ish link to the particle emitted just before this one. Tension only
	// (a rope never pushes), solved on positions so stiff ropes stay stable at any frame rate.
	if (p.parentSerial != 0 && pr.stringiness > 0.001f) {
		Particle q = Particles[p.parent];
		if ((q.flags & FLAG_ALIVE) && q.serial == p.parentSerial) {
			float3 qpos = Pred[p.parent].xyz;
			float rest = max(p.rest, 0.05f) * lerp(1.0f, 1.0f + pr.stringLength * 0.25f, 1.0f - pr.stringiness);
			float3 d = qpos - newPos;
			float L = length(d);
			float maxStretch = lerp(2.0f, 16.0f, pr.stringiness);
			if (L > rest * maxStretch) {
				p.parentSerial = 0;  // snapped
			} else if (L > rest) {
				float stiff = lerp(0.15f, 0.92f, pr.stringiness);
				float3 corr = (d / L) * (L - rest) * stiff;
				newPos += corr;
				v += corr / max(dt, 1e-4f) * 0.85f;
				v = lerp(v, Scratch[p.parent].xyz, saturate(pr.viscosity * pr.stringiness * 4.0f * dt));
			}
		} else {
			p.parentSerial = 0;
		}
	}
	// Ribbon: the same tension-only link sideways to the neighbouring strand, so the bundle stays
	// a sheet that can fold and twist. Pulled too far, it tears into separate strands.
	// Fan-out: the ribbon leaves the source as one line; after fanDelay each strand is pushed toward
	// its slot across the ribbon for fanTime (uniform acceleration covering its offset), so the line
	// opens symmetrically about its centre. The side links' rest grows over the same window.
	float fanT = saturate((p.age - pr.fanDelay) / max(pr.fanTime, 0.05f));
	if ((p.flags & FLAG_STUCK) == 0 && abs(p.local1.z) > 1e-4f && p.age >= pr.fanDelay && p.age < pr.fanDelay + pr.fanTime) {
		float accel = 2.0f * p.local1.z / (pr.fanTime * pr.fanTime);
		float3 sd = dot(p.local0, p.local0) > 0.5f ? normalize(p.local0) : float3(0, 0, 1);
		v += sd * accel * dt;
		newPos += sd * accel * dt * dt;
	}
	if ((p.flags & FLAG_STUCK) == 0 && p.attachGen != 0 && pr.membrane > 0.001f) {
		Particle q = Particles[p.attachBones];
		if ((q.flags & FLAG_ALIVE) && q.serial == p.attachGen) {
			float3 qpos = (q.flags & FLAG_STUCK) ? q.pos : Pred[p.attachBones].xyz;
			float rest = max(lerp(p.local1.x, max(p.local1.y, p.local1.x), smoothstep(0.0f, 1.0f, fanT)), 0.02f);
			float3 d = qpos - newPos;
			float L = length(d);
			if (L > rest * lerp(2.0f, 10.0f, pr.stringiness)) {
				p.attachGen = 0;  // torn
			} else if (L > rest) {
				float stiff = lerp(0.1f, 0.8f, pr.stringiness) * pr.membrane;
				float3 corr = (d / L) * (L - rest) * stiff;
				newPos += corr;
				v += corr / max(dt, 1e-4f) * 0.85f;
			}
			if (L > rest * 0.5f)
				p.local0 = -(d / L);  // neighbour sits at the smaller offset, so this points toward +offset
		} else {
			p.attachGen = 0;
		}
	}
#ifndef ANISO_PASS
	// Web / drip links pull free fluid back toward what it's linked to (tension only)
	if (pr.webStrength > 0.0f || pr.dripRate > 0.0f) {
		float stiff = saturate(max(pr.webStrength, 0.4f)) * 0.6f;
		[unroll] for (uint k = 0; k < BONDS_PER_PARTICLE; ++k) {
			uint4 bd = Bonds[slot * BONDS_PER_PARTICLE + k];
			if (bd.y == 0)
				continue;
			Particle q = Particles[bd.x];
			if ((q.flags & FLAG_ALIVE) == 0 || q.serial != bd.y)
				continue;
			float3 qpos = (q.flags & FLAG_STUCK) ? q.pos : Pred[bd.x].xyz;
			float3 d = qpos - newPos;
			float L = length(d);
			float rest = asfloat(bd.z);
			if (L > rest && L > 1e-4f) {
				float3 corr = (d / L) * (L - rest) * (asfloat(bd.w) < 0.0f ? 0.85f : stiff);
				newPos += corr;
				v += corr / max(dt, 1e-4f) * 0.8f;
			}
		}
	}
#endif
	p.vel = v;

	bool landed = false;

	// brief grace period: fluid spawns right against the emitter's own thighs and belly
	if (MeshEnabled && p.age > 0.08f) {
		uint t;
		float3 bc, cp;
		float3 hitNormal;
		if (MeshSweep(p.pos, newPos, p.radius * MeshReach, p.radius, t, bc, cp, hitNormal)) {
			if (rnd < pr.adhesion || length(p.vel) < 40.0f) {
				PinToMesh(p, t, bc, p.pos, p.radius * 0.25f);
				newPos = p.pos;
			} else {
				float inward = dot(p.vel, hitNormal);
				if (inward < 0.0f)
					p.vel = (p.vel - hitNormal * inward) * 0.9f - hitNormal * inward * 0.25f;
			}
			landed = true;
		}
	}

	// same grace for depth hits: right after spawning, the visible surface is the emitter itself
	if (DepthCollision && !landed && p.age > 0.08f) {
		float3 rel = newPos - EyePos;
		float2 uv;
		float z;
		if (ProjectToScreen(rel, uv, z)) {
			float3 surf, n;
			if (SampleSurface(uv, surf, n)) {
				float pDist = dot(rel, ViewForward);
				float sDist = dot(surf, ViewForward);
				if (pDist > sDist - p.radius && pDist < sDist + CollisionThickness) {
					if (rnd < pr.adhesion || length(p.vel) < 40.0f) {
						p.flags |= FLAG_STUCK;
						p.normal = n;
						p.vel = 0;
						newPos = surf + EyePos + n * p.radius * 0.6f;
						p.local0 = surf + EyePos;              // its spot on the surface
						p.local1 = float3(p.radius * 0.6f, 0, 0);  // its height above it
						uint mt;
						float3 mbc, mcp;
						if (MeshNearest(newPos, max(p.radius * MeshReach * 3.0f, 3.0f), mt, mbc, mcp)) {
							PinToMesh(p, mt, mbc, newPos + n * 2.0f, p.radius * 0.25f);
							newPos = p.pos;
						} else if (BodyAttach) {
							p.pos = newPos;
							TryAttach(p);
						}
					} else {
						p.vel = reflect(p.vel, n) * 0.25f;
						newPos = surf + EyePos + n * p.radius;
					}
				}
			}
		}
	}

	p.pos = newPos;
	if (p.age > pr.airLifetime && (p.flags & FLAG_STUCK) == 0)
		p.flags = 0;
	Particles[slot] = p;
}

#ifdef ANISO_PASS
// Symmetric 3x3 eigen-decomposition (cyclic Jacobi). Columns of v are eigenvectors.
void Eigen3(inout float3x3 a, out float3 val, out float3x3 v)
{
	v = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
	[unroll] for (int sweep = 0; sweep < 6; ++sweep) {
		[unroll] for (int pq = 0; pq < 3; ++pq) {
			int p = pq == 2 ? 1 : 0;
			int q = pq == 0 ? 1 : 2;
			if (abs(a[p][q]) < 1e-9f)
				continue;
			float theta = (a[q][q] - a[p][p]) / (2.0f * a[p][q]);
			float t = (theta >= 0 ? 1.0f : -1.0f) / (abs(theta) + sqrt(theta * theta + 1.0f));
			float c = rsqrt(t * t + 1.0f), s = t * c;
			[unroll] for (int k = 0; k < 3; ++k) {
				float akp = a[k][p], akq = a[k][q];
				a[k][p] = c * akp - s * akq;
				a[k][q] = s * akp + c * akq;
			}
			[unroll] for (int k2 = 0; k2 < 3; ++k2) {
				float apk = a[p][k2], aqk = a[q][k2];
				a[p][k2] = c * apk - s * aqk;
				a[q][k2] = s * apk + c * aqk;
			}
			[unroll] for (int k3 = 0; k3 < 3; ++k3) {
				float vkp = v[k3][p], vkq = v[k3][q];
				v[k3][p] = c * vkp - s * vkq;
				v[k3][q] = s * vkp + c * vkq;
			}
		}
	}
	val = float3(a[0][0], a[1][1], a[2][2]);
}

// Anisotropic splat for the renderer (Yu & Turk 2013), ported from the old cum-shader CSAniso.
// Runs after CSFinalize, so neighbours' final positions are stable to read.
[numthreads(256, 1, 1)]
void CSAniso(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RangeCount)
		return;
	uint slot = SlotOf(id.x);
	Particle p = Particles[slot];
	Splat s = (Splat)0;
	uint hb = slot * 3u;
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f) {
		Splats[slot] = s;
		ShapeHist[hb] = 0;
		return;
	}

	float h = KernelH;
	float r = p.radius * RenderScale;
	float3 mean = 0;
	float wsum = 0;
	float n = 0;
	if (PbfEnabled) {
		FOR_NEIGHBOURS(p.pos,
			Particle pj = Particles[j];
			float3 d = pj.pos - p.pos;
			float len = length(d);
			if (len < h && (pj.flags & FLAG_ALIVE)) {
				float q = len / h;
				float w = 1.0f - q * q * q;
				mean += pj.pos * w;
				wsum += w;
				n += 1.0f;
			})
	}
	mean = wsum > 0 ? mean / wsum : p.pos;
	// How well-surrounded this particle is (n counts itself). Shape and smoothing fade in with it
	// instead of switching at a neighbour-count threshold, so sparse fluid doesn't flip between
	// round and stretched every few frames.
	float support = saturate((n - 2.0f) / 8.0f);
	float3 offset = (mean - p.pos) * 0.9f * saturate((n - 1.0f) / 4.0f);  // Laplacian smoothing of the drawn centre

	float3x3 C = 0;
	if (n >= 3.0f) {
		FOR_NEIGHBOURS(p.pos,
			Particle pj = Particles[j];
			float3 d = pj.pos - p.pos;
			float len = length(d);
			if (len < h && (pj.flags & FLAG_ALIVE)) {
				float q = len / h;
				float w = 1.0f - q * q * q;
				float3 e = pj.pos - mean;
				C += w * float3x3(e.x * e, e.y * e, e.z * e);
			})
		C /= wsum;
	}

	// Temporal smoothing of the drawn offset and shape. A slot reused by a new particle (serial
	// changed) starts fresh. Fast airborne fluid blends less, so it doesn't lag.
	float4 h0 = ShapeHist[hb];
	if (asuint(h0.w) == p.serial && p.serial != 0) {
		float a = ShapeBlend;
		if ((p.flags & FLAG_STUCK) == 0)
			a = lerp(a, 1.0f, saturate(length(p.vel) / 80.0f));
		float4 h1 = ShapeHist[hb + 1], h2 = ShapeHist[hb + 2];
		float3x3 prevC = float3x3(h1.x, h1.y, h1.z, h1.y, h2.x, h2.y, h1.z, h2.y, h2.z);
		offset = lerp(h0.xyz, offset, a);
		C = lerp(prevC, C, a);
	}
	ShapeHist[hb] = float4(offset, asfloat(p.serial));
	ShapeHist[hb + 1] = float4(C[0][0], C[0][1], C[0][2], 0);
	ShapeHist[hb + 2] = float4(C[1][1], C[1][2], C[2][2], 0);
	float3 centre = p.pos + offset;

	float3x3 axes = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);  // rows: principal axes (world)
	float3 scale = float3(r, r, r);
	float trace = C[0][0] + C[1][1] + C[2][2];
	// Well-surrounded: shaped by neighbours. Isolated and airborne: stretched along its path.
	// Both weights reach zero (round) at the hand-over point, so there is no jump between them.
	float shapeWeight = saturate(AnisoAmount) * saturate(support * 2.0f - 1.0f);
	float motionWeight = saturate(1.0f - support * 2.0f);
	if (shapeWeight > 0.0f && trace > 1e-8f) {
		float3 val;
		float3x3 vec;
		Eigen3(C, val, vec);
		float3 len3 = sqrt(max(val, 0));
		float top = max(len3.x, max(len3.y, len3.z));
		if (top > 1e-5f) {
			// volume-preserving stretch, capped at the max ratio and blended by stretch amount
			float ratio = max(MaxStretch, 1.0f);
			len3 = max(len3, top / ratio);
			float g = pow(len3.x * len3.y * len3.z, 1.0f / 3.0f);
			float3 shaped = clamp(r * len3 / g, r * pow(ratio, -1.0f / 3.0f) * 0.9f, r * pow(ratio, 2.0f / 3.0f) * 1.1f);
			scale = lerp(float3(r, r, r), shaped, shapeWeight);
			axes = transpose(vec);
		}
	} else if ((p.flags & FLAG_STUCK) == 0 && motionWeight > 0.0f) {
		float speed = length(p.vel);
		if (speed > 1.0f) {
			float k = 1.0f + (min(1.0f + speed * 0.003f * MotionStretch, 1.0f + 1.5f * MotionStretch) - 1.0f) * motionWeight;
			float3 a0 = p.vel / speed;
			float3 a1 = normalize(cross(a0, abs(a0.z) < 0.9f ? float3(0, 0, 1) : float3(1, 0, 0)));
			axes = float3x3(a0, a1, cross(a0, a1));
			scale = float3(r * k, r / sqrt(k), r / sqrt(k));
		}
	}

	// Streams: an airborne particle reaches back to the one emitted before it as a capsule, so a
	// spurt draws as one chain bending along its arc instead of separate velocity-stretched dashes.
	// The link only draws while the two are close; as the stream thins out it breaks up into drops.
	if ((p.flags & FLAG_STUCK) == 0 && p.parentSerial != 0 && Profiles[p.profile].stringiness > 0.05f) {
		Particle q = Particles[p.parent];
		if ((q.flags & FLAG_ALIVE) && q.serial == p.parentSerial) {
			float3 d = q.pos - p.pos;
			float  len = length(d);
			float  s01 = saturate(Profiles[p.profile].stringiness);
			float  reach = max(r * lerp(3.0f, 10.0f, s01), lerp(0.5f, 3.0f, s01));  // tiny particles still link
			if (len > r * 0.25f && len < reach) {
				float  k = saturate(len / reach);
				float3 a0 = d / len;
				float3 a1 = normalize(cross(a0, abs(a0.z) < 0.9f ? float3(0, 0, 1) : float3(1, 0, 0)));
				float  thin = r * lerp(0.75f, 0.45f, k);  // stretched links thin out
				axes = float3x3(a0, a1, cross(a0, a1));
				scale = float3(len * 0.5f + thin, thin, thin);
				centre = p.pos + d * 0.5f;
			}
		}
	}

	// Fluid on an actor: a flat disc lying along the skin, sitting on top of it rather than half
	// inside it. Sparse film gets wider discs so they overlap into one continuous layer instead of
	// reading as separate beads; dense pools keep them modest. Fluid on the world stays 3D
	// (neighbour-shaped above), so puddles have volume, unless FlattenWorld asks for discs there too.
	bool onActor = (p.flags & FLAG_ON_ACTOR) != 0;
	if ((p.flags & FLAG_STUCK) && (onActor ? FlattenActors > 0.5f : FlattenWorld > 0.5f) && FilmSpread > 0.0f) {
		float3 fn = dot(p.normal, p.normal) > 0.5f ? normalize(p.normal) : float3(0, 0, 1);
		float spread = max(lerp(FilmSpread, 1.25f, support), 1.0f);
		float disc = max(Profiles[p.profile].discSize, 0.05f);  // per-profile disc size
		float3 t1 = normalize(cross(fn, abs(fn.z) < 0.9f ? float3(0, 0, 1) : float3(1, 0, 0)));
		float3 t2 = cross(fn, t1);
		float thick = max(r / (spread * spread), r * 0.3f);
		axes = float3x3(fn, t1, t2);
		scale = float3(thick, r * spread * disc, r * spread * disc);
		centre += fn * (thick * 0.6f);
	}

	s.c = centre;
	s.bound = max(scale.x, max(scale.y, scale.z));
	s.i0 = axes[0] / scale.x;
	s.i1 = axes[1] / scale.y;
	s.i2 = axes[2] / scale.z;
	s.flags = SPLAT_VALID | ((p.flags & FLAG_STUCK) ? SPLAT_FILM : 0u);
	Splats[slot] = s;
}

#endif  // ANISO_PASS
