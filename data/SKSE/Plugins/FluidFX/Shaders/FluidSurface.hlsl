// FluidFX surface mode (screen-space fluid, after the old cum-shader renderer).
//   Pass 0 (CSMinDepthH/V): stabilised scene depth (fills dithered actors)
//   Pass 1 (VSSurface/PSSurface): neighbour-shaped ellipsoids (flat discs for stuck fluid,
//     stretched drops in the air) and rope segments as tapered tubes, ray-traced exactly, into
//     RT0 depth (MIN), RT1 thickness, RT2-RT5 weighted material (ADD).
//   Pass 2 (CSAtrous x5 x iterations): edge-aware a-trous smoothing of depth + thickness
//   Pass 3 (CSTemporal): reprojected history blend (anti-flicker)
//   Pass 4 (VSFullscreen/PSComposite): normals from smoothed depth, medium scattering,
//     refraction, fresnel environment reflection, two-lobe specular; optional cartoon path.

#include "FluidCommon.hlsli"

StructuredBuffer<Particle> Particles  : register(t0);
StructuredBuffer<Profile>  Profiles   : register(t1);
Texture2D<float>           SceneDepth : register(t2);  // stabilised when enabled
Texture2D<float4>          SceneColor : register(t3);
StructuredBuffer<Splat>    Splats     : register(t12);
SamplerState               LinearClamp : register(s0);

cbuffer DrawCB : register(b1)
{
	float3 ViewRight;
	float  ProjScaleY;
	float3 ViewUp;
	float  MinPixelRadius;
	float  DepthBias;   // slack when testing fluid against scene depth (units)
	float  FilmSlack;   // extra slack for fluid lying on a surface (it sits at the surface's depth)
	float  SpecularAA;  // 1 = widen highlights where the normal changes within a pixel
	float  RopeTubes;   // classic solver: suppress linked airborne beads for the curved-tube pass
	float2 DrawUnused;
	float  ActorBondMeshes;
	float  DrawPad;
	float  TrailEnabled;
	float  TrailLength;
	float  TrailWidth;
	float  TrailMinSpeed;
};

#define NO_DEPTH 1e9f

// ---------------------------------------------------------------- pass 1

struct VSOut
{
	float4 pos : SV_Position;
	float3 rel : TEXCOORD0;
	nointerpolation float3 a : TEXCOORD1;      // cone end A, or ellipsoid centre (camera-relative)
	nointerpolation float3 b : TEXCOORD2;      // cone end B
	nointerpolation float2 radii : TEXCOORD3;  // cone end radii
	nointerpolation float3 e0 : TEXCOORD4;     // ellipsoid rows (axes / radii)
	nointerpolation float3 e1 : TEXCOORD5;
	nointerpolation float3 e2 : TEXCOORD6;
	nointerpolation uint   profile : TEXCOORD7;
	nointerpolation float  alpha : TEXCOORD8;   // coverage (decides whether it may define depth)
	nointerpolation float  amount : TEXCOORD9;  // thickness scale (sub-pixel drops keep their volume)
	nointerpolation uint   kind : TEXCOORD10;   // 0 tube/sphere, 1 ellipsoid, 2 ribbon sheet
	nointerpolation uint   film : TEXCOORD11;
	nointerpolation float3 vel : TEXCOORD12;    // world velocity, for motion vectors
};

VSOut VSSurface(uint vid : SV_VertexID)
{
	VSOut o = (VSOut)0;
	uint instance = vid / 12u;
	uint corner = vid % 12u;
	if (instance >= RangeCount)
		return o;
	uint slot = (RangeStart + instance) % Capacity;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f)
		return o;
	if (DrawPad > 0.5f && (p.flags & FLAG_MESH))
		return o;  // on a skin triangle: drawn by the coating pass (FluidCoat.hlsl) instead

	Profile pr = Profiles[p.profile];

	if (corner >= 6u) {
		// Ribbon sheet: a flat quad from this particle along its strand to its parent, across to the
		// parent's neighbouring strand and back to this particle's neighbour. Real geometry, so the
		// sheet folds and twists with the strands; it thins as it stretches.
		if (pr.membrane <= 0.001f || (p.flags & FLAG_STUCK) || p.parentSerial == 0)
			return o;
		Particle q = Particles[p.parent];
		if (!((q.flags & FLAG_ALIVE) && q.serial == p.parentSerial))
			return o;
		Particle ps, qs;
		if (!RibbonSide(p, Particles, ps) || !RibbonSide(q, Particles, qs))
			return o;
		float3 c0 = p.pos - EyePos, c1 = q.pos - EyePos, c2 = qs.pos - EyePos, c3 = ps.pos - EyePos;
		float along = max(length(c1 - c0), 1e-3f), across = max(length(c3 - c0), 1e-3f);
		float stretch = saturate((max(p.rest, 0.05f) * max(max(p.local1.x, p.local1.y), 0.05f)) / (along * across));
		float acrossRest = max(max(p.local1.x, p.local1.y), 0.05f);
		if (along > max(p.rest, 0.05f) * 12.0f || across > acrossRest * 6.0f)
			return o;  // torn apart: don't bridge the gap
		static const uint quadIdx[6] = { 0, 1, 2, 0, 2, 3 };
		uint qi = quadIdx[corner - 6u];
		float3 wr = qi == 0 ? c0 : (qi == 1 ? c1 : (qi == 2 ? c2 : c3));
		o.kind = 2u;
		o.film = 0u;
		o.profile = p.profile;
		o.vel = p.vel;
		o.alpha = pr.membrane;
		o.amount = pr.membrane * lerp(0.35f, 1.0f, stretch);  // stretched sheets thin out
		o.radii = float2(pr.ribbonThickness, 0);
		o.pos = mul(DrawViewProj, float4(wr, 1.0f));
		o.rel = wr;
		return o;
	}
	// With curved tubes enabled, remove the linked airborne bead bodies; the
	// tube spans themselves provide their continuous surface and keep unlinked
	// drops / stream roots as ordinary particles.
	if (RopeTubes > 0.5f && !(p.flags & FLAG_STUCK) && p.parentSerial != 0 && pr.stringiness > 0.05f) {
		Particle parent = Particles[p.parent];
		if ((parent.flags & FLAG_ALIVE) && !(parent.flags & FLAG_STUCK) && parent.serial == p.parentSerial)
			return o;
	}
	float alpha = (p.flags & FLAG_STUCK) ? saturate(p.wet * 1.5f) : 1.0f;
	o.film = (p.flags & FLAG_STUCK) ? ((p.flags & FLAG_ON_ACTOR) ? 2u : 1u) : 0u;
	o.profile = p.profile;
	o.vel = p.vel;

	// Particle bodies stay as ellipsoids. Optional continuous parent-link tubes
	// are rendered separately by VSCurveTube, so each link can be curved and
	// subdivided without changing this per-particle draw.
	float3 A = p.pos - EyePos;
	float3 B = A;
	Splat sp = Splats[slot];
	bool ellipsoid = (sp.flags & SPLAT_VALID) && sp.bound > 0.0f;

	float3 centre = ellipsoid ? sp.c - EyePos : (A + B) * 0.5f;
	float bound = ellipsoid ? sp.bound : p.radius;
	float w = max(mul(ViewProj, float4(centre, 1.0f)).w, 0.01f);
	float pixR = bound * ProjScaleY * Screen.y * 0.5f / w;
	float grow = 1.0f;
	if (pixR < MinPixelRadius)
		grow = MinPixelRadius / max(pixR, 1e-3f);  // sub-pixel: draw at a stable size...
	o.alpha = alpha / grow;
	o.amount = alpha / (grow * grow * grow);       // ...with the same total amount of fluid
	bound *= grow;

	float3 v = normalize(centre);
	float3 worldRel;
	static const float2 corners[6] = { float2(0, -1), float2(0, 1), float2(1, 1), float2(0, -1), float2(1, 1), float2(1, -1) };
	float2 cc = corners[corner];
	if (ellipsoid) {
		o.kind = 1u;
		o.a = centre;
		o.e0 = sp.i0 / grow;
		o.e1 = sp.i1 / grow;
		o.e2 = sp.i2 / grow;
		float pad = bound * 1.2f;
		worldRel = centre + (ViewRight * (cc.x * 2.0f - 1.0f) + ViewUp * cc.y) * pad - v * bound;
	} else {
		o.kind = 0u;
		float ra = p.radius * grow;
		float rb = ra;
		float rMax = ra;
		if (all(B == A))
			B = A - p.vel * (1.0f / 60.0f) * 0.75f;
		float3 axis = B - A;
		float axisLen = length(axis);
		float3 ax = axisLen > 1e-4f ? axis / axisLen : ViewUp;
		float3 side = cross(ax, v);
		if (length(side) < 1e-4f) {
			ax = ViewUp;
			side = ViewRight;
		} else {
			side = normalize(side);
		}
		float pad = rMax * 1.15f;
		worldRel = lerp(A - ax * pad, B + ax * pad, cc.x) + side * pad * cc.y - v * rMax;
		o.a = A;
		o.b = B;
		o.radii = float2(ra, rb);
	}

	o.pos = mul(DrawViewProj, float4(worldRel, 1.0f));
	o.rel = worldRel;
	return o;
}

// Continuous strand between a particle and its validated parent (either solver).
// Four ray-traced round-cone spans approximate a Hermite curve; velocity-based
// endpoint tangents follow the particle stream instead of making straight links.
// Projecting fixed camera axes onto the tangent plane keeps the raster bounds
// frame stable as the strand bends through view-aligned directions.
VSOut VSCurveTube(uint vid : SV_VertexID)
{
	VSOut o = (VSOut)0;
	const uint kPieces = 4u;
	const uint kVertsPerParticle = kPieces * 6u;
	uint instance = vid / kVertsPerParticle;
	uint piece = (vid / 6u) % kPieces;
	uint corner = vid % 6u;
	if (instance >= RangeCount)
		return o;
	uint slot = (RangeStart + instance) % Capacity;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f || (p.flags & FLAG_STUCK) || p.parentSerial == 0)
		return o;
	Profile pr = Profiles[p.profile];
	if (pr.stringiness <= 0.05f)
		return o;
	Particle q = Particles[p.parent];
	if ((q.flags & FLAG_ALIVE) == 0 || q.serial != p.parentSerial || (q.flags & FLAG_STUCK))
		return o;

	float3 A = q.pos;
	float3 B = p.pos;
	float3 chord = B - A;
	float chordLen = length(chord);
	if (chordLen < 1e-3f)
		return o;
	float3 chordDir = chord / chordLen;
	float3 v0 = dot(q.vel, q.vel) > 1e-5f ? normalize(q.vel) : chordDir;
	float3 v1 = dot(p.vel, p.vel) > 1e-5f ? normalize(p.vel) : chordDir;
	// Blend motion direction with the link direction to limit overshoot.
	float3 m0 = normalize(lerp(chordDir, v0, 0.55f)) * chordLen;
	float3 m1 = normalize(lerp(chordDir, v1, 0.55f)) * chordLen;
	float t0 = float(piece) / float(kPieces);
	float t1 = float(piece + 1u) / float(kPieces);
	float t03 = t0 * t0 * t0, t02 = t0 * t0;
	float t13 = t1 * t1 * t1, t12 = t1 * t1;
	float3 a0 = (2*t03-3*t02+1)*A + (t03-2*t02+t0)*m0 + (-2*t03+3*t02)*B + (t03-t02)*m1;
	float3 a1 = (2*t13-3*t12+1)*A + (t13-2*t12+t1)*m0 + (-2*t13+3*t12)*B + (t13-t12)*m1;
	a0 -= EyePos;
	a1 -= EyePos;
	float ra = lerp(q.radius, p.radius, t0);
	float rb = lerp(q.radius, p.radius, t1);
	float rMax = max(ra, rb);
	float w = max(mul(ViewProj, float4((a0 + a1) * 0.5f, 1.0f)).w, 0.01f);
	float pixR = rMax * ProjScaleY * Screen.y * 0.5f / w;
	float grow = pixR < MinPixelRadius ? MinPixelRadius / max(pixR, 1e-3f) : 1.0f;
	ra *= grow;
	rb *= grow;
	rMax *= grow;

	float3 axis = a1 - a0;
	float axisLen = length(axis);
	float3 ax = axisLen > 1e-4f ? axis / axisLen : chordDir;
	float3 side = ViewRight - ax * dot(ViewRight, ax);
	if (dot(side, side) < 1e-4f)
		side = ViewUp - ax * dot(ViewUp, ax);
	side = normalize(side);
	float3 viewDir = normalize((a0 + a1) * 0.5f);
	float pad = rMax * 1.2f;
	static const float2 corners[6] = { float2(0,-1), float2(0,1), float2(1,1), float2(0,-1), float2(1,1), float2(1,-1) };
	float2 cc = corners[corner];
	float3 wr = lerp(a0 - ax * pad, a1 + ax * pad, cc.x) + side * pad * cc.y - viewDir * rMax;

	o.kind = 0u;
	o.a = a0;
	o.b = a1;
	o.radii = float2(ra, rb);
	o.profile = p.profile;
	o.vel = lerp(q.vel, p.vel, 0.5f);
	o.film = 0u;
	o.alpha = 1.0f / grow;
	o.amount = 1.0f / (grow * grow * grow);
	o.pos = mul(DrawViewProj, float4(wr, 1.0f));
	o.rel = wr;
	return o;
}

// Web / drip links, drawn as thin strands that sag in the middle (two tapered tubes per link) and
// thin as they stretch. Drawn once per link: by the end with the lower serial, or by the only end
// holding it (a drip's bead).
StructuredBuffer<uint4> Bonds : register(t15);

VSOut VSBond(uint vid : SV_VertexID)
{
	VSOut o = (VSOut)0;
	const uint kPieces = 4u;
	uint perBond = kPieces * 6u;
	uint perParticle = BONDS_PER_PARTICLE * perBond;
	uint instance = vid / perParticle;
	uint k = (vid / perBond) % BONDS_PER_PARTICLE;
	uint piece = (vid / 6u) % kPieces;
	uint corner = vid % 6u;
	if (instance >= RangeCount)
		return o;
	uint slot = (RangeStart + instance) % Capacity;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f)
		return o;
	uint4 bd = Bonds[slot * BONDS_PER_PARTICLE + k];
	if (bd.y == 0)
		return o;
	Particle q = Particles[bd.x];
	if ((q.flags & FLAG_ALIVE) == 0 || q.serial != bd.y)
		return o;
	if (ActorBondMeshes > 0.5f && ((p.flags | q.flags) & FLAG_ON_ACTOR) != 0)
		return o;  // those links are drawn by VSBondMesh instead
	// draw once: the other end draws it if it holds the same link and has the lower serial
	bool mutual = false;
	[unroll] for (uint m = 0; m < BONDS_PER_PARTICLE; ++m) {
		uint4 qb = Bonds[bd.x * BONDS_PER_PARTICLE + m];
		mutual = mutual || (qb.y == p.serial && qb.x == slot);
	}
	if (mutual && q.serial < p.serial)
		return o;

	Profile pr = Profiles[p.profile];
	bool drip = asfloat(bd.w) < 0.0f;  // owner is the bead, q is the fluid it hangs from
	float3 A = p.pos - EyePos;
	float3 B = q.pos - EyePos;
	float L = max(length(B - A), 1e-3f);
	float birth = max(abs(asfloat(bd.w)), 0.05f);

	// volume-conserving thickness (OStrands): r = r0 * sqrt(birth / L); beads up as it nears snapping
	float r0 = drip ? p.radius / (1.0f + pr.beadSize) * max(pr.webThickness, 0.05f) * 1.3f
	                : min(p.radius, q.radius) * max(pr.webThickness, 0.05f);
	float rs = max(r0 * sqrt(saturate(birth / L)), 0.015f);
	float rmin = r0 * 0.3f;
	float beading = saturate(1.0f - (rs - rmin) / (0.8f * rmin));

	// a sagging curve (quadratic Bezier); drips hang straight
	float3 ctrl = (A + B) * 0.5f + float3(0, 0, -1) * (drip ? 0.0f : pr.webSag * L * 0.3f);
	float t0 = float(piece) / kPieces, t1 = float(piece + 1u) / kPieces;
	float3 a0 = (1 - t0) * (1 - t0) * A + 2 * (1 - t0) * t0 * ctrl + t0 * t0 * B;
	float3 a1 = (1 - t1) * (1 - t1) * A + 2 * (1 - t1) * t1 * ctrl + t1 * t1 * B;

	// radius profile along the strand: webs thicker at both ends; a drip is thick where it leaves
	// the fluid, thin in the middle, swelling into the bead (the bead itself is the particle at A)
	float prof0, prof1;
	if (drip) {
		prof0 = t0 < 0.25f ? lerp(1.5f, 1.0f, t0 / 0.25f) : 1.0f + 0.6f * saturate((t0 - 0.75f) / 0.25f);
		prof1 = t1 < 0.25f ? lerp(1.5f, 1.0f, t1 / 0.25f) : 1.0f + 0.6f * saturate((t1 - 0.75f) / 0.25f);
	} else {
		prof0 = 1.0f + 0.6f * (1.0f - sin(3.14159265f * t0));
		prof1 = 1.0f + 0.6f * (1.0f - sin(3.14159265f * t1));
	}
	// beading: alternate fat and thin along the strand as it thins out (interior joints only)
	float bead0 = (piece > 0u) ? 1.0f + 0.5f * beading * ((piece % 2u) ? 1.0f : -0.6f) : 1.0f;
	float bead1 = (piece + 1u < kPieces) ? 1.0f + 0.5f * beading * (((piece + 1u) % 2u) ? 1.0f : -0.6f) : 1.0f;
	float ra = rs * prof0 * bead0, rb = rs * prof1 * bead1;

	float rMax = max(ra, rb);
	float w = max(mul(ViewProj, float4((a0 + a1) * 0.5f, 1.0f)).w, 0.01f);
	float pixR = rMax * ProjScaleY * Screen.y * 0.5f / w;
	float grow = pixR < MinPixelRadius ? MinPixelRadius / max(pixR, 1e-3f) : 1.0f;
	ra *= grow;
	rb *= grow;
	rMax *= grow;

	float3 v = normalize((a0 + a1) * 0.5f);
	float3 axis = a1 - a0;
	float axisLen = length(axis);
	float3 ax = axisLen > 1e-4f ? axis / axisLen : ViewUp;
	float3 side = cross(ax, v);
	if (length(side) < 1e-4f) {
		ax = ViewUp;
		side = ViewRight;
	} else {
		side = normalize(side);
	}
	float pad = rMax * 1.15f;
	static const float2 corners[6] = { float2(0, -1), float2(0, 1), float2(1, 1), float2(0, -1), float2(1, 1), float2(1, -1) };
	float2 cc = corners[corner];
	float3 wr = lerp(a0 - ax * pad, a1 + ax * pad, cc.x) + side * pad * cc.y - v * rMax;

	o.kind = 0u;
	o.a = a0;
	o.b = a1;
	o.radii = float2(ra, rb);
	o.profile = p.profile;
	o.vel = (p.vel + q.vel) * 0.5f;
	o.film = 0u;  // strands hang in the air
	o.alpha = 1.0f / grow;
	o.amount = 1.0f / (grow * grow * grow);
	o.pos = mul(DrawViewProj, float4(wr, 1.0f));
	o.rel = wr;
	return o;
}

// Velocity-aligned tapered trail for fast particles that have no live parent or web/drip bond.
// Drawn as a separate ray-traced round cone so the particle keeps its normal anisotropic body.
VSOut VSTrail(uint vid : SV_VertexID)
{
	VSOut o = (VSOut)0;
	uint instance = vid / 6u;
	uint corner = vid % 6u;
	if (instance >= RangeCount || TrailEnabled < 0.5f || TrailLength <= 0.0f)
		return o;
	uint slot = (RangeStart + instance) % Capacity;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f || (p.flags & (FLAG_STUCK | FLAG_ATTACHED | FLAG_MESH)) != 0)
		return o;
	float speed = length(p.vel);
	if (speed <= TrailMinSpeed)
		return o;

	bool connected = false;
	if (p.parentSerial != 0 && p.parent < Capacity) {
		Particle parent = Particles[p.parent];
		connected = (parent.flags & FLAG_ALIVE) != 0 && parent.wet > 0.0f && parent.serial == p.parentSerial;
	}
	if (!connected) {
		[unroll] for (uint k = 0; k < BONDS_PER_PARTICLE; ++k) {
			uint4 bd = Bonds[slot * BONDS_PER_PARTICLE + k];
			if (bd.y != 0 && bd.x < Capacity) {
				Particle q = Particles[bd.x];
				connected = connected || ((q.flags & FLAG_ALIVE) != 0 && q.wet > 0.0f && q.serial == bd.y);
			}
		}
	}
	if (connected)
		return o;

	float fade = smoothstep(TrailMinSpeed, TrailMinSpeed * 2.0f, speed);
	float3 A = p.pos - EyePos;
	float3 B = A - p.vel * (TrailLength * fade / speed);
	float ra = p.radius;
	float rb = max(p.radius * TrailWidth, 0.005f);
	float rMax = max(ra, rb);
	float w = max(mul(ViewProj, float4((A + B) * 0.5f, 1.0f)).w, 0.01f);
	float pixR = rMax * ProjScaleY * Screen.y * 0.5f / w;
	float grow = pixR < MinPixelRadius ? MinPixelRadius / max(pixR, 1e-3f) : 1.0f;
	ra *= grow;
	rb *= grow;
	rMax *= grow;

	float3 v = normalize((A + B) * 0.5f);
	float3 axis = B - A;
	float axisLen = length(axis);
	float3 ax = axisLen > 1e-4f ? axis / axisLen : ViewUp;
	float3 side = cross(ax, v);
	if (length(side) < 1e-4f) {
		ax = ViewUp;
		side = ViewRight;
	} else {
		side = normalize(side);
	}
	float pad = rMax * 1.15f;
	static const float2 corners[6] = { float2(0, -1), float2(0, 1), float2(1, 1), float2(0, -1), float2(1, 1), float2(1, -1) };
	float2 cc = corners[corner];
	float3 wr = lerp(A - ax * pad, B + ax * pad, cc.x) + side * pad * cc.y - v * rMax;

	o.kind = 0u;
	o.a = A;
	o.b = B;
	o.radii = float2(ra, rb);
	o.profile = p.profile;
	o.vel = p.vel;
	o.film = 0u;
	o.alpha = 1.0f / grow;
	o.amount = 1.0f / (grow * grow * grow);
	o.pos = mul(DrawViewProj, float4(wr, 1.0f));
	o.rel = wr;
	return o;
}

// GPU-generated polygonal tubes for links touching skin-pinned particles. The ordinary
// round-cone impostor path remains active for every other link.
struct BondMeshOut
{
	float4 pos : SV_Position;
	float3 rel : TEXCOORD0;
	float3 normal : TEXCOORD1;
	float  radius : TEXCOORD2;
	nointerpolation uint profile : TEXCOORD3;
	float3 vel : TEXCOORD4;
};

BondMeshOut VSBondMesh(uint vid : SV_VertexID)
{
	BondMeshOut o = (BondMeshOut)0;
	const uint kSpans = 4u;
	const uint kSides = 8u;
	const uint kVertsPerSpan = kSides * 6u;
	const uint kVertsPerBond = kSpans * kVertsPerSpan;
	const uint kVertsPerParticle = BONDS_PER_PARTICLE * kVertsPerBond;
	uint instance = vid / kVertsPerParticle;
	uint k = (vid / kVertsPerBond) % BONDS_PER_PARTICLE;
	uint span = (vid / kVertsPerSpan) % kSpans;
	uint side = (vid / 6u) % kSides;
	uint corner = vid % 6u;
	if (instance >= RangeCount)
		return o;
	uint slot = (RangeStart + instance) % Capacity;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f)
		return o;
	uint4 bd = Bonds[slot * BONDS_PER_PARTICLE + k];
	if (bd.y == 0)
		return o;
	Particle q = Particles[bd.x];
	if ((q.flags & FLAG_ALIVE) == 0 || q.serial != bd.y || ((p.flags | q.flags) & FLAG_ON_ACTOR) == 0)
		return o;
	bool mutual = false;
	[unroll] for (uint m = 0; m < BONDS_PER_PARTICLE; ++m) {
		uint4 qb = Bonds[bd.x * BONDS_PER_PARTICLE + m];
		mutual = mutual || (qb.y == p.serial && qb.x == slot);
	}
	if (mutual && q.serial < p.serial)
		return o;

	Profile pr = Profiles[p.profile];
	bool drip = asfloat(bd.w) < 0.0f;
	float3 A = p.pos - EyePos;
	float3 B = q.pos - EyePos;
	float L = max(length(B - A), 1e-3f);
	float birth = max(abs(asfloat(bd.w)), 0.05f);
	float r0 = drip ? p.radius / (1.0f + pr.beadSize) * max(pr.webThickness, 0.05f) * 1.3f
	                : min(p.radius, q.radius) * max(pr.webThickness, 0.05f);
	float baseRadius = max(r0 * sqrt(saturate(birth / L)), 0.015f);
	float t0 = float(span) / kSpans;
	float t1 = float(span + 1u) / kSpans;
	float3 ctrl = (A + B) * 0.5f + float3(0, 0, -1) * (drip ? 0.0f : pr.webSag * L * 0.3f);
	float t = (corner == 0u || corner == 3u || corner == 5u) ? t0 : t1;
	float3 center = (1 - t) * (1 - t) * A + 2 * (1 - t) * t * ctrl + t * t * B;
	float3 tangent = normalize(2 * (1 - t) * (ctrl - A) + 2 * t * (B - ctrl));
	float3 plane = cross(B - A, ctrl - (A + B) * 0.5f);
	plane -= tangent * dot(plane, tangent);
	if (dot(plane, plane) < 1e-8f) {
		plane = ViewUp - tangent * dot(ViewUp, tangent);
		if (dot(plane, plane) < 1e-8f)
			plane = ViewRight - tangent * dot(ViewRight, tangent);
	}
	plane = normalize(plane);
	float3 frameX = normalize(cross(tangent, plane));
	float3 frameZ = normalize(cross(frameX, tangent));
	uint radial = (corner == 2u || corner == 4u || corner == 5u) ? (side + 1u) % kSides : side;
	float angle = 6.28318530718f * float(radial) / kSides;
	float3 normal = frameX * cos(angle) + frameZ * sin(angle);
	float profileRadius = 1.0f + 0.6f * (1.0f - sin(3.14159265f * t));
	if (drip) {
		profileRadius = t < 0.25f ? lerp(1.5f, 1.0f, t / 0.25f) : 1.0f + 0.6f * saturate((t - 0.75f) / 0.25f);
	}
	float3 worldRel = center + normal * baseRadius * profileRadius;
	o.pos = mul(DrawViewProj, float4(worldRel, 1.0f));
	o.rel = worldRel;
	o.normal = normal;
	o.radius = baseRadius * profileRadius;
	o.profile = p.profile;
	o.vel = (p.vel + q.vel) * 0.5f;
	return o;
}

// iq's ray / round-cone intersection (ray from the eye). Returns t, and the normal via n.
float RoundConeHit(float3 rd, float3 pa, float3 pb, float ra, float rb, out float3 n)
{
	n = -rd;
	float3 ro = 0;
	float3 ba = pb - pa;
	float3 oa = ro - pa;
	float3 ob = ro - pb;
	float rr = ra - rb;
	float m0 = dot(ba, ba);
	// one end sphere swallows the other (or no segment): plain sphere
	if (m0 <= rr * rr + 1e-6f) {
		float3 c = ra >= rb ? pa : pb;
		float r = max(ra, rb);
		float3 oc = ro - c;
		float b = dot(rd, oc);
		float h = b * b - dot(oc, oc) + r * r;
		if (h < 0.0f)
			return -1.0f;
		float t = -b - sqrt(h);
		n = (oc + t * rd) / r;
		return t;
	}
	float m1 = dot(ba, oa);
	float m2 = dot(ba, rd);
	float m3 = dot(rd, oa);
	float m5 = dot(oa, oa);
	float m6 = dot(ob, rd);
	float m7 = dot(ob, ob);
	float d2 = m0 - rr * rr;
	float k2 = d2 - m2 * m2;
	float k1 = d2 * m3 - m1 * m2 + m2 * rr * ra;
	float k0 = d2 * m5 - m1 * m1 + m1 * rr * ra * 2.0f - m0 * ra * ra;
	float h = k1 * k1 - k0 * k2;
	if (h < 0.0f)
		return -1.0f;
	float t = (-sqrt(h) - k1) / k2;
	float y = m1 - ra * rr + t * m2;
	if (y > 0.0f && y < d2) {
		n = normalize(d2 * (oa + t * rd) - ba * y);
		return t;
	}
	float h1 = m3 * m3 - m5 + ra * ra;
	float h2 = m6 * m6 - m7 + rb * rb;
	if (max(h1, h2) < 0.0f)
		return -1.0f;
	float best = 1e20f;
	if (h1 > 0.0f) {
		float t1 = -m3 - sqrt(h1);
		best = t1;
		n = (oa + t1 * rd) / ra;
	}
	if (h2 > 0.0f) {
		float t2 = -m6 - sqrt(h2);
		if (t2 < best) {
			best = t2;
			n = (ob + t2 * rd) / rb;
		}
	}
	return best;
}

struct SurfaceOut
{
	float  depth : SV_Target0;     // distance along view forward (MIN blended)
	float  thickness : SV_Target1; // ADD blended
	float4 matA : SV_Target2;      // color.rgb, milkiness (opacity)      (* weight, ADD)
	float4 matB : SV_Target3;      // refraction, specular, gloss/512 | rim, smoothing (* weight, ADD)
	float  weight : SV_Target4;    // material weight (ADD)
	float4 matC : SV_Target5;      // toon, light steps, outline, highlight size (* weight, ADD)
	float4 vel : SV_Target6;       // world velocity (* weight, ADD)
};

// Ray / ellipsoid (rows = principal axes / radii, camera-relative centre c). Exact chord + normal.
bool EllipsoidHit(float3 rd, float3 c, float3 i0, float3 i1, float3 i2, out float t0, out float t1, out float3 n)
{
	float3 o = -float3(dot(i0, c), dot(i1, c), dot(i2, c));
	float3 ld = float3(dot(i0, rd), dot(i1, rd), dot(i2, rd));
	float a = dot(ld, ld);
	float b = dot(o, ld);
	float cc = dot(o, o) - 1.0f;
	float disc = b * b - a * cc;
	t0 = 0;
	t1 = 0;
	n = -rd;
	if (disc < 0)
		return false;
	float sq = sqrt(disc);
	t0 = (-b - sq) / a;
	t1 = (-b + sq) / a;
	float3 l = o + ld * t0;
	n = normalize(i0 * l.x + i1 * l.y + i2 * l.z);
	return t0 > 0;
}

SurfaceOut PSSurface(VSOut i)
{
	float3 rd = normalize(i.rel);
	float3 n;
	float tNear, chord;
	if (i.kind == 2u) {
		float3 sn = cross(ddx(i.rel), ddy(i.rel));
		n = dot(sn, sn) > 1e-12f ? normalize(sn) : -rd;
		if (dot(n, rd) > 0)
			n = -n;
		tNear = length(i.rel);
		chord = i.radii.x / max(abs(dot(n, rd)), 0.25f);  // a slab seen edge-on looks thicker
	} else if (i.kind == 1u) {
		float t1;
		if (!EllipsoidHit(rd, i.a, i.e0, i.e1, i.e2, tNear, t1, n))
			discard;
		chord = t1 - tNear;
	} else {
		tNear = RoundConeHit(rd, i.a, i.b, i.radii.x, i.radii.y, n);
		if (tNear <= 0.0f)
			discard;
		chord = 2.0f * max(i.radii.x, i.radii.y) * saturate(dot(n, -rd));
	}

	float dist = dot(rd * tNear, ViewForward);

	// Soft occlusion against the (stabilised) scene depth: fluid fades across a slack band instead
	// of switching off, so fluid lying on skin doesn't shimmer as the two depths cross.
	float vis = 1.0f;
	int2 px = int2(i.pos.xy);
	float d = SceneDepth.Load(int3(px, 0));
	if (!IsSky(d)) {
		float sceneDist = dot(Reconstruct(i.pos.xy * Screen.zw, d), ViewForward);
		float slack = DepthBias + (i.film != 0u ? FilmSlack : 0.0f);
		vis = saturate((sceneDist + slack - dist) / max(slack, 0.25f));
		if (vis <= 0.0f)
			discard;
	}

	Profile pr = Profiles[i.profile];
	// in flight (anything not lying on a surface) the fluid can be made milkier and thicker so small
	// particles stay visible; once it lands it uses the normal look
	float air = i.film != 0u ? 0.0f : 1.0f;
	float thick = chord * i.amount * vis * pr.thicknessScale * lerp(1.0f, pr.airThickness, air);
	float milk = saturate(pr.opacity * lerp(pr.surfaceMilkiness, pr.airMilkiness, air));
	float3 bodyColor = pr.color * max(pr.brightness, 0.0f) * (i.film == 2u ? max(pr.actorBrightness, 0.0f) : 1.0f);

	SurfaceOut o;
	o.depth = (i.alpha > 0.5f && vis > 0.5f) ? dist : NO_DEPTH;
	o.thickness = thick;
	o.matA = float4(bodyColor, milk) * thick;
	o.matB = float4(pr.refraction, pr.specular, pr.toon > 0.5f ? pr.rim : pr.gloss / 512.0f, pr.smoothing) * thick;
	o.weight = thick;
	o.matC = float4(pr.toon, pr.toonBands, pr.outline, pr.highlightSize) * thick;
	o.vel = float4(i.vel * thick, air * thick);  // w: airborne share (strand roundness / edge softness)
	return o;
}

SurfaceOut PSBondMesh(BondMeshOut i)
{
	float3 rd = normalize(i.rel);
	float3 n = normalize(i.normal);
	if (dot(n, rd) > 0.0f)
		n = -n;
	float dist = dot(i.rel, ViewForward);
	float vis = 1.0f;
	int2 px = int2(i.pos.xy);
	float d = SceneDepth.Load(int3(px, 0));
	if (!IsSky(d)) {
		float sceneDist = dot(Reconstruct(i.pos.xy * Screen.zw, d), ViewForward);
		float slack = DepthBias + FilmSlack;
		vis = saturate((sceneDist + slack - dist) / max(slack, 0.25f));
		if (vis <= 0.0f)
			discard;
	}
	Profile pr = Profiles[i.profile];
	float chord = 2.0f * i.radius * max(abs(dot(n, -rd)), 0.25f);
	float thick = chord * vis * pr.thicknessScale;
	float milk = saturate(pr.opacity * pr.surfaceMilkiness);
	float3 bodyColor = pr.color * max(pr.brightness, 0.0f) * max(pr.actorBrightness, 0.0f);
	SurfaceOut o;
	o.depth = vis > 0.5f ? dist : NO_DEPTH;
	o.thickness = thick;
	o.matA = float4(bodyColor, milk) * thick;
	o.matB = float4(pr.refraction, pr.specular, pr.toon > 0.5f ? pr.rim : pr.gloss / 512.0f, pr.smoothing) * thick;
	o.weight = thick;
	o.matC = float4(pr.toon, pr.toonBands, pr.outline, pr.highlightSize) * thick;
	o.vel = float4(i.vel * thick, 0.0f);
	return o;
}

float3 RayFor(float2 px)
{
	float2 uv = px * Screen.zw;
	float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, ReverseZ ? 0.1f : 0.9f, 1.0f);
	float4 rel = mul(InvDrawViewProj, clip);
	return normalize(rel.xyz / rel.w);
}

// ---------------------------------------------------------------- scene depth stabilisation
// Nearest depth within StabRadius px, horizontal then vertical. Fills the moving checkerboard holes
// Skyrim dithers into actors near the camera, which otherwise make fluid flicker behind them and
// jitter on their surface.

Texture2D<float>   StabIn  : register(t4);
RWTexture2D<float> StabOut : register(u0);

cbuffer PassCB : register(b2)
{
	int   AtrousStep;      // a-trous tap spacing, px
	int   FirstPass;       // a-trous: read the raw targets
	float EdgeMu;          // depth band the smoothing won't cross (units)
	float ThickSmoothing;  // thickness smoothing radius relative to the surface's
	float FullCover;       // thickness at which fluid fully covers a pixel
	float SmoothingMul;    // global multiplier on profile smoothing
	int   StabRadius;
	int   StabDirX;
	float2 ResScale;       // rendered fraction of the targets (DLSS/FSR render into the top-left corner)
	float  Roundness;      // thin fluid (strands, drops) gets less smoothing, so it stays round
	float  CurvStrength;   // curvature-flow step size
	float  EdgeSoft;       // silhouettes fade out over this much thickness (x full cover); 0 = hard
	int    NormalRadius;   // px radius of the surface fit that normals come from
	float2 PassPad2;
};

Texture2D<float4> RawVel : register(t14);  // xyz velocity, w airborne share (all weighted by thickness)

// Share of a pixel's fluid that is airborne (0 = landed on skin or the world).
float AirShare(int2 p, float rawW) { return rawW > 1e-5f ? saturate(RawVel.Load(int3(p, 0)).w / rawW) : 0.0f; }

// How much of the smoothing a pixel gets from its thickness: thin airborne strands and drops seen
// side-on are only a particle or two thick, and full smoothing flattens them into ribbons. Landed
// fluid is thin too, but a coating should blend into one layer, so it always gets full smoothing.
float ThinFactor(float T, float air)
{
	float thin = lerp(1.0f - saturate(Roundness), 1.0f, saturate(T / max(FullCover * 2.5f, 1e-3f)));
	return lerp(1.0f, thin, air);
}

void MinDepth(uint2 id, int2 dir)
{
	if (any(id >= uint2(Screen.xy)))
		return;
	int2 hi = int2(Screen.xy) - 1;
	float m = ReverseZ ? 0.0f : 1.0f;
	for (int k = -StabRadius; k <= StabRadius; ++k) {
		float v = StabIn.Load(int3(clamp(int2(id) + dir * k, int2(0, 0), hi), 0));
		m = ReverseZ ? max(m, v) : min(m, v);
	}
	StabOut[id] = m;
}

[numthreads(8, 8, 1)] void CSMinDepthH(uint3 id : SV_DispatchThreadID) { MinDepth(id.xy, int2(1, 0)); }
[numthreads(8, 8, 1)] void CSMinDepthV(uint3 id : SV_DispatchThreadID) { MinDepth(id.xy, int2(0, 1)); }

// ---------------------------------------------------------------- smoothing (a-trous)
// Edge-aware a-trous filtering (as in SVGF): each pass is a full 2D 5x5 B-spline kernel with its
// taps AtrousStep px apart; passes run at 1, 2, 4, 8, 16 px, so the reach grows to ~60 px with every
// scale covered and no axis-aligned streaks. Depth uses the narrow-range rule (Truong & Yuksel
// 2018): neighbours far behind are another layer and skipped, nearer ones are clamped into a band
// around the centre. Thickness is smoothed with the same kernel, guided by depth. Each scale fades
// in with the radius instead of switching on at a threshold (that flickered at some distances).

Texture2D<float>   RawDepth     : register(t4);
Texture2D<float>   RawThickness : register(t5);
Texture2D<float4>  RawMatB      : register(t6);
Texture2D<float2>  BlurIn       : register(t7);
Texture2D<float>   RawWeight    : register(t10);
RWTexture2D<float2> BlurOut     : register(u0);

static const float kAtrous[3] = { 0.375f, 0.25f, 0.0625f };

float2 LoadPair(int2 p)
{
	p = clamp(p, int2(0, 0), int2(Screen.xy) - 1);
	if (FirstPass)
		return float2(RawDepth.Load(int3(p, 0)), RawThickness.Load(int3(p, 0)));
	return BlurIn.Load(int3(p, 0));
}

[numthreads(8, 8, 1)]
void CSAtrous(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= uint2(Screen.xy)))
		return;
	int2 p = int2(id.xy);
	float2 c = LoadPair(p);
	bool hasDepth = c.x < NO_DEPTH * 0.5f;

	float rawW = RawWeight.Load(int3(p, 0));
	float smoothingWorld = (rawW > 1e-5f ? RawMatB.Load(int3(p, 0)).w / rawW : 1.0f) * SmoothingMul;
	float pxPerUnit = ProjScaleY * Screen.y * 0.5f / max(hasDepth ? c.x : 200.0f, 1.0f);
	float radius = min(smoothingWorld * pxPerUnit, 64.0f) * ThinFactor(c.y, AirShare(p, rawW));
	float radiusT = hasDepth ? min(radius * ThickSmoothing, 64.0f) : 4.0f * ThickSmoothing;

	float step = float(AtrousStep);
	float level = saturate(radius / (2.0f * step) - 1.0f);
	float levelT = saturate(radiusT / (2.0f * step) - 1.0f);
	if (level <= 0.0f && levelT <= 0.0f) {
		BlurOut[id.xy] = c;
		return;
	}

	float mu = EdgeMu;
	float dSum = 0, dW = 0, tSum = 0, tW = 0;
	float holeMin = NO_DEPTH, holeMax = 0.0f;
	[unroll] for (int y = -2; y <= 2; ++y) {
		[unroll] for (int x = -2; x <= 2; ++x) {
			float w = kAtrous[abs(x)] * kAtrous[abs(y)];
			float2 s = LoadPair(p + int2(x, y) * AtrousStep);
			bool sd = s.x < NO_DEPTH * 0.5f;
			if (hasDepth && sd && s.x <= c.x + mu) {
				dSum += max(s.x, c.x - mu) * w;
				dW += w;
			} else if (!hasDepth && sd && AtrousStep <= 2) {
				// Fill only tiny rasterization gaps, and only when the surrounding fluid lies
				// on one depth layer. Later, wider a-trous scales must not grow the silhouette.
				dSum += s.x * w;
				dW += w;
				holeMin = min(holeMin, s.x);
				holeMax = max(holeMax, s.x);
			}
			float wt = w;
			if (hasDepth && sd) {
				float dz = (s.x - c.x) / (mu * 2.0f);
				wt *= exp(-dz * dz);
			}
			tSum += s.y * wt;  // empty neighbours count as zero: silhouettes soften
			tW += wt;
		}
	}
	float2 o = c;
	if (hasDepth && dW > 0)
		o.x = lerp(c.x, dSum / dW, level);
	else if (!hasDepth && AtrousStep <= 2 && dW >= 0.25f && holeMax - holeMin <= mu)
		o.x = dSum / dW;
	o.y = lerp(c.y, tSum / max(tW, 1e-5f), levelT);
	BlurOut[id.xy] = o;
}

// ---------------------------------------------------------------- curvature flow
// Screen-space curvature flow (van der Laan, Green & Sainz 2009): each pass moves the fluid depth
// along its mean curvature, the way surface tension evens out a real liquid surface. Bumps between
// particles level out and the surface settles into smooth, rounded shapes without the plateaus and
// puffed edges a blur leaves. Neighbours that are empty or across a depth edge count as level with
// the centre (zero slope), so silhouettes and separate layers don't get dragged in.
[numthreads(8, 8, 1)]
void CSCurvature(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= uint2(Screen.xy)))
		return;
	int2 p = int2(id.xy);
	int2 hi = int2(Screen.xy) - 1;
	float2 c = BlurIn.Load(int3(p, 0));
	if (c.x >= NO_DEPTH * 0.5f) {
		BlurOut[id.xy] = c;
		return;
	}
	float z = c.x;
	float zs[3][3];
	[unroll] for (int y = -1; y <= 1; ++y) {
		[unroll] for (int x = -1; x <= 1; ++x) {
			float d = BlurIn.Load(int3(clamp(p + int2(x, y), int2(0, 0), hi), 0)).x;
			zs[y + 1][x + 1] = (d >= NO_DEPTH * 0.5f || abs(d - z) > EdgeMu) ? z : d;
		}
	}
	float h = max(z, 1.0f) / (ProjScaleY * Screen.y * 0.5f);  // world units per pixel at this depth
	float zx = (zs[1][2] - zs[1][0]) / (2.0f * h);
	float zy = (zs[2][1] - zs[0][1]) / (2.0f * h);
	float zxx = (zs[1][2] - 2.0f * z + zs[1][0]) / (h * h);
	float zyy = (zs[2][1] - 2.0f * z + zs[0][1]) / (h * h);
	float zxy = (zs[2][2] - zs[2][0] - zs[0][2] + zs[0][0]) / (4.0f * h * h);
	float g = 1.0f + zx * zx + zy * zy;
	float H = ((1.0f + zx * zx) * zyy - 2.0f * zx * zy * zxy + (1.0f + zy * zy) * zxx) / (2.0f * g * sqrt(g));
	float dt = 0.2f * h * h * saturate(CurvStrength) * ThinFactor(c.y, AirShare(p, RawWeight.Load(int3(p, 0))));  // explicit step, stable below h^2/4
	c.x = z + clamp(H * dt, -EdgeMu * 0.25f, EdgeMu * 0.25f);
	BlurOut[id.xy] = c;
}

// ---------------------------------------------------------------- temporal accumulation
// Each fluid pixel is reprojected to where that point was last frame (both cameras); if last frame's
// surface there is at the matching depth, depth and thickness blend with it. History thickness is
// clamped to the current 3x3 neighbourhood (no ghosting), and a pixel that loses its fluid for a
// frame while its neighbours keep theirs is briefly filled from history, so nothing blinks.

Texture2D<float2>   TemporalCur  : register(t7);
Texture2D<float2>   TemporalHist : register(t13);
RWTexture2D<float2> TemporalOut  : register(u0);

cbuffer TemporalCB : register(b3)
{
	float4x4 PrevDrawViewProj;
	float3   PrevEyeDelta;    // previous eye - current eye (camera-relative spaces differ by this)
	float    HistWeight;
	float3   PrevForward;
	float    HistValid;
	float    DepthTolerance;
	float    HoleFill;
	float2   TemporalPad;
};

[numthreads(8, 8, 1)]
void CSTemporal(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= uint2(Screen.xy)))
		return;
	int2 p = int2(id.xy);
	int2 hi = int2(Screen.xy) - 1;
	float2 cur = TemporalCur.Load(int3(p, 0));
	if (HistValid < 0.5f || HistWeight <= 0.0f) {
		TemporalOut[id.xy] = cur;
		return;
	}

	float tmin = cur.y, tmax = cur.y;
	bool anyFluid = false;
	[unroll] for (int y = -1; y <= 1; ++y) {
		[unroll] for (int x = -1; x <= 1; ++x) {
			float2 s = TemporalCur.Load(int3(clamp(p + int2(x, y), int2(0, 0), hi), 0));
			tmin = min(tmin, s.y);
			tmax = max(tmax, s.y);
			anyFluid = anyFluid || s.x < NO_DEPTH * 0.5f;
		}
	}

	float a = HistWeight;
	float2 o = cur;
	if (cur.x < NO_DEPTH * 0.5f) {
		float3 rd = RayFor(float2(p) + 0.5f);
		float3 P = rd * (cur.x / max(dot(rd, ViewForward), 1e-3f));  // camera-relative, this frame
		float3 prevRel = P - PrevEyeDelta;                            // camera-relative, last frame
		float4 clip = mul(PrevDrawViewProj, float4(prevRel, 1.0f));
		if (clip.w > 0.01f) {
			float2 puv = float2(clip.x / clip.w * 0.5f + 0.5f, -clip.y / clip.w * 0.5f + 0.5f);
			if (all(puv > 0.0f) && all(puv < 1.0f)) {
				float expected = dot(prevRel, PrevForward);
				float2 h = TemporalHist.Load(int3(clamp(int2(puv * Screen.xy), int2(0, 0), hi), 0));
				if (h.x < NO_DEPTH * 0.5f && abs(h.x - expected) < max(DepthTolerance, expected * 0.02f)) {
					o.x = cur.x + (h.x - expected) * a;
					o.y = lerp(cur.y, clamp(h.y, tmin, tmax), a);
				}
			}
		}
	} else if (anyFluid && HoleFill > 0.0f) {
		float2 h = TemporalHist.Load(int3(p, 0));
		if (h.x < NO_DEPTH * 0.5f)
			o = float2(h.x, h.y * HoleFill);
	}
	TemporalOut[id.xy] = o;
}

// ---------------------------------------------------------------- composite

Texture2D<float2> Smoothed : register(t8);
Texture2D<float4> RawMatA  : register(t9);
Texture2D<float4> RawMatC  : register(t11);

struct CompositeOut
{
	float4 color : SV_Target0;
	float2 motion : SV_Target1;  // only bound before TAA
};

// The game's motion vector: UV offset back to where this point was last frame.
float2 MotionVector(float3 rel, float3 vel)
{
	float4 cur = mul(CurUnjittered, float4(rel, 1.0f));
	float4 prev = mul(PrevUnjittered, float4(rel - vel * DeltaTime, 1.0f));
	return float2(-0.5f, 0.5f) * (cur.xy / max(cur.w, 1e-4f) - prev.xy / max(prev.w, 1e-4f));
}

struct FSOut
{
	float4 pos : SV_Position;
};

FSOut VSFullscreen(uint vid : SV_VertexID)
{
	FSOut o;
	float2 uv = float2((vid << 1) & 2, vid & 2);
	o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}

float3 SurfacePos(int2 p, out bool valid)
{
	float d = Smoothed.Load(int3(clamp(p, int2(0, 0), int2(Screen.xy) - 1), 0)).x;
	valid = d < NO_DEPTH * 0.5f;
	float3 rd = RayFor(float2(p) + 0.5f);
	return rd * (d / max(dot(rd, ViewForward), 1e-3f));
}

float Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

// Screen uv (0..1 over the rendered region) -> scene copy. With DLSS/FSR the scene only fills the
// top-left ResScale of the full-size texture; clamp half a texel inside it so we never read past it.
float3 Background(float2 uv)
{
	float2 halfTexel = 0.5f * Screen.zw * ResScale;
	float2 t = clamp(saturate(uv) * ResScale, halfTexel, ResScale - halfTexel);
	return SceneColor.SampleLevel(LinearClamp, t, 0).rgb;
}

// Soft screen-space environment: a small blurred footprint around a direction.
float3 Environment(float2 uv)
{
	const float r = 0.012f;
	return (Background(uv) * 2.0f + Background(uv + float2(r, 0)) + Background(uv - float2(r, 0)) +
	        Background(uv + float2(0, r)) + Background(uv - float2(0, r))) / 6.0f;
}

CompositeOut PSComposite(FSOut i)
{
	int2 p = int2(i.pos.xy);
	float2 s = Smoothed.Load(int3(p, 0));
	float T = max(s.y, 0.0f);
	if (T <= 1e-4f || s.x >= NO_DEPTH * 0.5f)
		discard;

	float rawW = RawWeight.Load(int3(p, 0));
	float4 mA = float4(1, 1, 1, 0.5f), mB = float4(0.3f, 0.5f, 0.2f, 0), mC = float4(0, 3, 0, 0.5f);
	if (rawW > 1e-5f) {
		mA = RawMatA.Load(int3(p, 0)) / rawW;
		mB = RawMatB.Load(int3(p, 0)) / rawW;
		mC = RawMatC.Load(int3(p, 0)) / rawW;
	} else {
		// smoothing spread fluid here but nothing was drawn: borrow the nearest material
		bool found = false;
		[loop] for (int k = 1; k <= 8 && !found; ++k) {
			int2 offs[4] = { int2(k, 0), int2(-k, 0), int2(0, k), int2(0, -k) };
			[unroll] for (int j = 0; j < 4; ++j) {
				int2 q = clamp(p + offs[j], int2(0, 0), int2(Screen.xy) - 1);
				float tt = RawWeight.Load(int3(q, 0));
				if (!found && tt > 1e-5f) {
					mA = RawMatA.Load(int3(q, 0)) / tt;
					mB = RawMatB.Load(int3(q, 0)) / tt;
					mC = RawMatC.Load(int3(q, 0)) / tt;
					found = true;
				}
			}
		}
	}
	float3 albedo = pow(max(mA.rgb, 0.0f), 2.2f);  // colour picker is sRGB; lighting maths is linear HDR (may exceed 1: brightness)
	float milk = saturate(mA.a);
	float refraction = mB.x;
	float specular = mB.y;
	float toon = saturate(mC.x);

	// normal from smoothed depth: pick the smaller one-sided step on each axis (no edge smear)
	bool vc, vr, vl, vu, vd;
	float3 P = SurfacePos(p, vc);
	float3 rd = RayFor(float2(p) + 0.5f);
	float3 N = -rd;
	bool fitted = false;
	if (NormalRadius > 0) {
		// least-squares plane through the surface around this pixel: depth = zc + a*dx + b*dy, from
		// every neighbour within NormalRadius px on the same layer. Far steadier than two one-sided
		// differences, so highlights, milky scattering and cartoon bands don't sparkle or crawl.
		float zc = s.x;
		float sxd = 0, syd = 0, sxx = 0, syy = 0;
		int R = clamp(NormalRadius, 1, 4);
		int stepPx = 1 + R / 3;
		[loop] for (int y = -R; y <= R; ++y) {
			[loop] for (int x = -R; x <= R; ++x) {
				if (x == 0 && y == 0)
					continue;
				int2 off = int2(x, y) * stepPx;
				float d = Smoothed.Load(int3(clamp(p + off, int2(0, 0), int2(Screen.xy) - 1), 0)).x;
				float dz = d - zc;
				if (d >= NO_DEPTH * 0.5f || abs(dz) > EdgeMu * (1.0f + 0.5f * length(float2(x, y))))
					continue;
				float w = exp(-dot(float2(x, y), float2(x, y)) / float(R * R));
				sxd += w * off.x * dz;
				syd += w * off.y * dz;
				sxx += w * off.x * off.x;
				syy += w * off.y * off.y;
			}
		}
		if (sxx > 1e-3f && syy > 1e-3f) {
			float a = sxd / sxx, b = syd / syy;
			float3 rx = RayFor(float2(p) + float2(1.5f, 0.5f));
			float3 ry = RayFor(float2(p) + float2(0.5f, 1.5f));
			float3 Px = rx * ((zc + a) / max(dot(rx, ViewForward), 1e-3f));
			float3 Py = ry * ((zc + b) / max(dot(ry, ViewForward), 1e-3f));
			float3 cr = cross(Py - P, Px - P);
			if (dot(cr, cr) > 1e-12f) {
				N = normalize(cr);
				if (dot(N, -rd) < 0)
					N = -N;
				fitted = true;
			}
		}
	}
	if (!fitted) {
		float3 Pr = SurfacePos(p + int2(2, 0), vr);
		float3 Pl = SurfacePos(p - int2(2, 0), vl);
		float3 Pd = SurfacePos(p + int2(0, 2), vd);
		float3 Pu = SurfacePos(p - int2(0, 2), vu);
		float zc = dot(P, ViewForward);
		float3 ddxP = (!vl || (vr && abs(dot(Pr, ViewForward) - zc) < abs(zc - dot(Pl, ViewForward)))) ? Pr - P : P - Pl;
		float3 ddyP = (!vu || (vd && abs(dot(Pd, ViewForward) - zc) < abs(zc - dot(Pu, ViewForward)))) ? Pd - P : P - Pu;
		if ((vr || vl) && (vd || vu)) {
			float3 cr = cross(ddyP, ddxP);
			if (dot(cr, cr) > 1e-12f)
				N = normalize(cr);
			if (dot(N, -rd) < 0)
				N = -N;
		}
	}

	float2 uv = (float2(p) + 0.5f) * Screen.zw;
	float3 V = -rd;
	float NdotV = saturate(dot(N, V));
	float2 nS = float2(dot(N, ViewRight), -dot(N, ViewUp));

	// lighting estimated from the surroundings, so the fluid sits in the scene's exposure
	float lum = Luma(Environment(uv) + Background(uv + float2(0.04f, 0.04f)) + Background(uv - float2(0.04f, 0.04f))) / 3.0f;
	float light = clamp(lum * 1.4f, 0.02f, 16.0f);
	float3 L = normalize(LightDir);
	float3 H = normalize(L + V);
	float NdotH = saturate(dot(N, H));

	// participating medium: milkiness raises scattering, clear fluid mostly transmits
	float sigma = lerp(0.08f, 1.6f, milk);
	float tau = exp(-sigma * T);  // transmittance through the fluid
	float cover = saturate(T / max(FullCover, 1e-3f));

	float3 col;
	{
		// specular anti-aliasing (Toksvig-style): where the normal swings within a pixel, widen
		float gloss = max(mB.z * 512.0f, 1.0f);
		float3 dn = abs(ddx(N)) + abs(ddy(N));
		if (SpecularAA > 0.5f)
			gloss = gloss / (1.0f + gloss * dot(dn, dn) * 0.5f);

		float diffuse = light * (0.3f + 0.7f * saturate((dot(N, L) + 0.5f) / 1.5f));
		// two lobes: the sharp glint plus a broad sheen
		float spec = (pow(NdotH, gloss) + 0.06f * pow(NdotH, gloss * 0.125f)) * specular * light * 2.0f;
		float translucentL = light * pow(saturate(dot(-V, L)), 3.0f);

		float3 scatter = albedo * diffuse * (1.0f - tau) * lerp(0.2f, 1.0f, milk);
		float3 translucent = albedo * translucentL * (1.0f - tau) * tau * 2.0f * milk;
		// thin edges (stray drops, rims) get no reflection or highlight: at a silhouette the
		// fresnel term peaks, and on pixel-sized drops that is what flashed on and off
		float fres = (0.02f + 0.98f * pow(1.0f - NdotV, 5.0f)) * cover;
		spec *= cover;

		float2 ruv = uv + nS * refraction * 0.02f * saturate(T * 0.15f + 0.2f);
		float3 transmit = Background(ruv) * tau * lerp(float3(1, 1, 1), albedo, (1.0f - tau) * 0.6f);
		float3 R = reflect(-V, N);
		float2 rS = float2(dot(R, ViewRight), -dot(R, ViewUp));
		float3 env = Environment(uv + rS * 0.08f);
		float3 body = transmit + scatter + translucent;
		col = lerp(body, env, fres) + spec;
	}

	// soft silhouettes: the outline fades out with the fluid's thickness over a pixel or two, instead
	// of a hard cut where the depth ends (the body already contains the refracted background)
	float edgeCover = EdgeSoft > 0.001f ? lerp(1.0f, smoothstep(0.0f, FullCover * EdgeSoft, T), AirShare(p, rawW)) : 1.0f;
	float coverage = edgeCover;
	if (toon > 0.001f) {
		float bands = max(round(mC.y), 2.0f);
		float outline = saturate(mC.z);
		float hlSize = saturate(mC.w);
		float rimStrength = saturate(mB.z);
		float envLight = light;

		// stepped half-lambert ramp, each step anti-aliased over about a pixel
		float x = saturate(dot(N, L) * 0.5f + 0.5f) * bands;
		float w = max(fwidth(x), 1e-3f);
		float stepped = (floor(x) + saturate((frac(x) - (1.0f - w)) / w)) / bands;
		float3 lit = albedo * lerp(0.55f, 1.0f, stepped) * envLight;

		// crisp highlight blob, sized by the setting, never a pinpoint
		float hv = dot(N, H);
		float thr = 1.0f - lerp(0.02f, 0.25f, hlSize);
		float hw = max(fwidth(hv), 0.004f);
		float hl = smoothstep(thr - hw, thr + hw, hv) * step(0.001f, hlSize);

		float rv = 1.0f - NdotV;
		float rw = max(fwidth(rv), 0.01f);
		float rimMask = smoothstep(0.62f - rw, 0.62f + rw, rv);

		float body2 = saturate(max(1.0f - tau, milk));
		float3 toonCol = lerp(Background(uv + nS * refraction * 0.02f), lit, body2) + hl * envLight * 2.0f * specular + rimMask * albedo * envLight * 0.6f * rimStrength;

		if (outline > 0.001f) {
			int r = 1 + int(outline * 2.0f + 0.5f);
			float edge = 0.0f;
			int2 offs[4] = { int2(r, 0), int2(-r, 0), int2(0, r), int2(0, -r) };
			[unroll] for (int k = 0; k < 4; ++k) {
				float2 q = Smoothed.Load(int3(clamp(p + offs[k], int2(0, 0), int2(Screen.xy) - 1), 0));
				edge = max(edge, q.y < FullCover * 0.1f ? 1.0f : 0.0f);
				if (q.x < NO_DEPTH * 0.5f)
					edge = max(edge, saturate((abs(q.x - s.x) - 1.5f) / 1.5f));
			}
			toonCol = lerp(toonCol, albedo * envLight * 0.18f, edge * outline);
		}
		col = lerp(col, toonCol, toon);
		coverage = lerp(edgeCover, saturate(T / max(FullCover * 0.3f, 1e-3f)), toon);
	}

	// firefly clamp: no fluid pixel brighter than a multiple of its surroundings
	float maxL = max(lum, 0.05f) * 10.0f;
	float l = Luma(col);
	if (l > maxL)
		col *= maxL / l;

	CompositeOut o;
	o.color = float4(col, coverage);
	float3 vel = rawW > 1e-5f ? RawVel.Load(int3(p, 0)).xyz / rawW : float3(0, 0, 0);
	o.motion = MotionVector(P, vel);
	return o;
}
