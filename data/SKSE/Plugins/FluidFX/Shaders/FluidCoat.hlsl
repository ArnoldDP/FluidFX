// FluidFX coating: fluid on characters drawn as a layer on the skin itself instead of as particles.
//
// Fluid doesn't stay on anything as particles: a particle that hits something is gone the same frame
// (CSKillStuck). If it hit a body triangle (FLAG_MESH), its volume is first added once into that body's
// tile of a persistent coverage atlas laid out in the body's own texture coordinates, which fades over
// time. The coating therefore follows every pose,
// morph and jiggle exactly and is filtered like a texture (no flat discs, no depth fighting with the
// skin, nothing to shimmer). A slow-fading wet trace is kept where fluid has been. The skinned body
// meshes are then drawn again with a coating material, before anti-aliasing and with motion vectors:
// thin coverage reads as wet skin (darker, with a sharp water highlight - the approach Community
// Shaders' wetness takes inside the game's own lighting shader), thicker coverage as the milky fluid,
// with bumps and edges from the coverage itself.
//
//   VSFade/PSFade        the whole atlas fades (blend factor), absorbing old fluid
//   VSDeposit/PSDeposit  footprints of particles that hit skin this frame (ADD, two targets)
//   CSKillStuck          every particle that hit anything this frame is removed
//   VSGrav/PSGrav        which way is downhill at every texel of the posed bodies (gravity map)
//   CSFlow               fluid above a held film runs downhill, leaving a wet trail
//   CSBlur               separable blur inside each tile, into a display copy
//   CSWet                wet trace: max(decayed trace, current coverage)
//   CSNormals            smooth vertex normals from the skinned positions
//   VSCoat/PSCoat        the coating pass over the skinned body triangles

#include "FluidCommon.hlsli"

struct BodyInfo { uint vOff; uint vCount; uint tOff; uint tCount; int actor; uint3 pad; };

StructuredBuffer<Particle> Particles   : register(t0);
StructuredBuffer<Profile>  Profiles    : register(t1);
Texture2D<float>           SceneDepth  : register(t2);
Texture2D<float4>          SceneColor  : register(t3);
StructuredBuffer<float4>   Skinned     : register(t4);   // world position per vertex (this frame)
StructuredBuffer<uint4>    Tris        : register(t5);   // global vertex indices
StructuredBuffer<float2>   UVs         : register(t6);   // texture coordinates per vertex
StructuredBuffer<BodyInfo> Bodies      : register(t7);
SamplerState               LinearClamp : register(s0);

cbuffer CoatCB : register(b5)
{
	float  AtlasTiles;    // tiles per side (bodies are laid out AtlasTiles x AtlasTiles)
	float  TileRes;       // texels per tile side
	float  Spread;        // footprint radius relative to the particle radius
	float  WetTime;       // seconds for the wet trace to fade to ~1/3
	float  WetDarken;     // how much wet skin darkens (0 = not at all)
	float  WetGloss;      // 0..1 smoothness of the wet highlight
	float  CoatOffset;    // the coating sits this far above the skin (units), against depth fighting
	float  FluidOpacity;  // how quickly coverage turns into opaque fluid
	float  BumpScale;     // relief from the coverage
	float  DepthSlack;    // occlusion slack against the scene depth (units)
	float2 ResScale;      // rendered fraction of the targets (DLSS/FSR)
	uint   BodyCount;
	float  SpecStrength;
	float  BlurRadius;    // texels
	uint   BlurAxis;      // 0 = horizontal, 1 = vertical
	float  FullHeight;    // coverage height (units) that counts as a full layer
	float  CoatBrightness;
	float  StreakTime;    // a fast hit smears its stamp along its path: this many seconds of motion
	float  StreakMax;     // longest streak (units)
	float4 CamRight;      // camera basis (screen-space offsets for refraction / reflection)
	float4 CamUp;
	float4 Parallax;      // height scale, march steps, self-shadow strength, on
	float4 Flow;          // speed (units/s down a vertical surface), hold (fraction of a full layer that stays), on, unused
};

// A skinned triangle that can be drawn: every vertex was actually skinned (w = 1, see BodyMesh.cpp)
// and no edge is longer than any real body triangle could be. Otherwise it would be a sliver from
// the body out to the world origin across the room.
bool TriUsable(uint4 tri)
{
	float4 a = Skinned[tri.x], b = Skinned[tri.y], c = Skinned[tri.z];
	if (min(a.w, min(b.w, c.w)) < 0.5f)
		return false;
	float3 e0 = b.xyz - a.xyz, e1 = c.xyz - b.xyz, e2 = a.xyz - c.xyz;
	return max(dot(e0, e0), max(dot(e1, e1), dot(e2, e2))) < 30.0f * 30.0f;
}

uint BodyOfTri(uint t)
{
	[loop] for (uint b = 0; b < BodyCount; ++b) {
		BodyInfo bi = Bodies[b];
		if (t >= bi.tOff && t < bi.tOff + bi.tCount)
			return b;
	}
	return 0xFFFFFFFFu;
}

// body uv -> atlas uv (half a texel inside the tile, so filtering never bleeds into the neighbour)
float2 AtlasUV(uint body, float2 uv)
{
	float2 tile = float2(body % (uint)AtlasTiles, body / (uint)AtlasTiles);
	float  inset = 0.5f / TileRes;
	return (tile + clamp(uv, inset, 1.0f - inset)) / AtlasTiles;
}

// ---------------------------------------------------------------- deposit

struct DepOut
{
	float4 pos : SV_Position;
	float2 d : TEXCOORD0;                         // along / across the streak, in footprint radii
	nointerpolation float4 colH : TEXCOORD1;      // colour, peak height
	nointerpolation float4 mat : TEXCOORD2;       // milkiness, specular, gloss, refraction
	nointerpolation float  len : TEXCOORD3;       // streak length in footprint radii (0 = round)
};

DepOut VSDeposit(uint vid : SV_VertexID)
{
	DepOut o = (DepOut)0;
	o.pos = float4(2, 2, 2, 1);
	uint slot = vid / 6u;
	if (slot >= Capacity)
		return o;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || (p.flags & FLAG_MESH) == 0 || p.wet <= 0.0f || MeshEnabled == 0)
		return o;
	uint t = p.attachBones;
	if (t >= MeshTriCount)
		return o;
	uint body = BodyOfTri(t);
	if (body == 0xFFFFFFFFu)
		return o;

	uint4  tri = Tris[t];
	if (!TriUsable(tri))
		return o;
	float3 b = float3(1.0f - p.local0.x - p.local0.y, p.local0.x, p.local0.y);
	float2 uv0 = UVs[tri.x], uv1 = UVs[tri.y], uv2 = UVs[tri.z];
	float2 uv = uv0 * b.x + uv1 * b.y + uv2 * b.z;
	float3 p0 = Skinned[tri.x].xyz, p1 = Skinned[tri.y].xyz, p2 = Skinned[tri.z].xyz;
	// texture units per world unit on this triangle (isotropic estimate)
	float areaW = length(cross(p1 - p0, p2 - p0));
	float2 e1 = uv1 - uv0, e2 = uv2 - uv0;
	float areaUV = abs(e1.x * e2.y - e1.y * e2.x);
	if (areaW < 1e-8f || areaUV < 1e-12f)
		return o;
	float uvPerUnit = sqrt(areaUV / areaW);

	// the particle's volume spread as a gaussian mound of footprint radius R (sigma = R / 2)
	float r = max(p.radius, 0.02f);
	float R = r * max(Spread, 0.5f);
	float sigma = R * 0.5f;
	float peak = (4.18879f * r * r * r) / (6.28319f * sigma * sigma) * saturate(p.wet);
	float halfUV = min(R * uvPerUnit, 0.08f);  // in tile uv; capped for degenerate triangles

	// A fast hit smears along the skin in the direction it was travelling: the tangential part of
	// the impact velocity, carried into uv through the triangle's own uv layout (least squares).
	float2 dirUV = float2(1, 0);
	float  lenR = 0.0f;  // streak length in footprint radii
	{
		float3 e1w = p1 - p0, e2w = p2 - p0;
		float3 n = normalize(cross(e1w, e2w));
		float3 vt = p.local1 - n * dot(p.local1, n);
		float  speedT = length(vt);
		float  len = min(speedT * StreakTime, StreakMax);
		if (len > R * 0.25f) {
			float g11 = dot(e1w, e1w), g12 = dot(e1w, e2w), g22 = dot(e2w, e2w);
			float det = g11 * g22 - g12 * g12;
			if (det > 1e-12f) {
				float r1 = dot(e1w, vt), r2 = dot(e2w, vt);
				float2 ab = float2(g22 * r1 - g12 * r2, g11 * r2 - g12 * r1) / det;
				float2 du = ab.x * e1 + ab.y * e2;
				if (dot(du, du) > 1e-16f) {
					dirUV = normalize(du);
					lenR = len / R;
				}
			}
		}
	}
	float2 perpUV = float2(-dirUV.y, dirUV.x);

	static const float2 corners[6] = { float2(-1, -1), float2(1, -1), float2(-1, 1), float2(-1, 1), float2(1, -1), float2(1, 1) };
	float2 c = corners[vid % 6u];
	float2 tile = float2(body % (uint)AtlasTiles, body / (uint)AtlasTiles);
	// quad spans the streak (impact point to impact + len) plus one footprint radius all round
	float  halfAlong = lenR * 0.5f + 1.0f;
	float2 centreUV = saturate(uv) + dirUV * (lenR * 0.5f * halfUV);
	float2 a = (tile + centreUV + (dirUV * c.x * halfAlong + perpUV * c.y) * halfUV) / AtlasTiles;
	// clip to the body's own tile so a footprint near the uv edge can't paint a neighbour
	a = clamp(a, tile / AtlasTiles, (tile + 1.0f) / AtlasTiles);
	o.pos = float4(a.x * 2.0f - 1.0f, 1.0f - a.y * 2.0f, 0.5f, 1.0f);
	o.d = float2(c.x * halfAlong, c.y);  // footprint radius R = 2 sigma
	o.len = lenR;
	// spread over a longer area, the same volume is thinner
	peak *= 3.14159f / (3.14159f + 2.0f * lenR);
	Profile pr = Profiles[p.profile];
	o.colH = float4(pr.color * max(pr.brightness, 0.0f) * max(pr.actorBrightness, 0.0f), peak);  // after the streak's thinning
	o.mat = float4(saturate(pr.opacity * pr.surfaceMilkiness), pr.specular, pr.gloss / 512.0f, pr.refraction);
	return o;
}

struct DepPS
{
	float4 a : SV_Target0;  // colour * h, h
	float4 b : SV_Target1;  // milkiness, specular, gloss, refraction (all * h)
};

DepPS PSDeposit(DepOut i)
{
	// distance to the streak's centre line (a capsule; just a point when it has no length)
	float  half = i.len * 0.5f;
	float  along = clamp(i.d.x, -half, half);
	float2 off = float2(i.d.x - along, i.d.y);
	float  d2 = dot(off, off);
	if (d2 > 1.0f)
		discard;
	float s = i.len > 0.0f ? (along + half) / i.len : 0.5f;  // fluid piles up toward the far end
	float h = i.colH.w * exp(-2.0f * d2) * lerp(0.6f, 1.4f, s);  // gaussian across: sigma = half a radius
	DepPS o;
	o.a = float4(i.colH.rgb * h, h);
	o.b = i.mat * h;
	return o;
}

// ---------------------------------------------------------------- blur / wet trace / normals

Texture2D<float4>   BlurIn   : register(t8);
RWTexture2D<float4> BlurOut  : register(u0);

[numthreads(8, 8, 1)]
void CSBlur(uint3 id : SV_DispatchThreadID)
{
	uint size = (uint)(AtlasTiles * TileRes);
	if (any(id.xy >= size))
		return;
	int2 p = int2(id.xy);
	int2 tileMin = (p / (int)TileRes) * (int)TileRes;
	int2 tileMax = tileMin + (int)TileRes - 1;
	int2 axis = BlurAxis == 0 ? int2(1, 0) : int2(0, 1);
	int  r = (int)ceil(BlurRadius);
	float sigma = max(BlurRadius * 0.5f, 0.3f);
	float4 sum = 0;
	float  wsum = 0;
	[loop] for (int k = -r; k <= r; ++k) {
		int2 q = clamp(p + axis * k, tileMin, tileMax);
		float w = exp(-0.5f * k * k / (sigma * sigma));
		sum += BlurIn.Load(int3(q, 0)) * w;
		wsum += w;
	}
	BlurOut[id.xy] = sum / max(wsum, 1e-5f);
}

Texture2D<float4>  CoverIn : register(t8);
RWTexture2D<float> WetOut  : register(u0);

[numthreads(8, 8, 1)]
void CSWet(uint3 id : SV_DispatchThreadID)
{
	uint size = (uint)(AtlasTiles * TileRes);
	if (any(id.xy >= size))
		return;
	float h = CoverIn.Load(int3(id.xy, 0)).a;
	float cur = saturate(h / max(FullHeight * 0.25f, 1e-4f));
	float prev = WetOut[id.xy];
	float decay = exp(-DeltaTime / max(WetTime, 0.1f));
	WetOut[id.xy] = max(prev * decay, cur);
}

StructuredBuffer<uint>     AdjStart  : register(t9);
StructuredBuffer<uint>     AdjList   : register(t10);
RWStructuredBuffer<float4> NormalOut : register(u0);

[numthreads(256, 1, 1)]
void CSNormals(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= MeshVertCount)
		return;
	float3 n = 0;
	uint a = AdjStart[id.x], e = AdjStart[id.x + 1];
	[loop] for (uint k = a; k < e && k < a + 32u; ++k) {
		uint4 t = Tris[AdjList[k]];
		float3 p0 = Skinned[t.x].xyz, p1 = Skinned[t.y].xyz, p2 = Skinned[t.z].xyz;
		n += cross(p1 - p0, p2 - p0);  // area weighted
	}
	NormalOut[id.x] = float4(dot(n, n) > 1e-12f ? normalize(n) : float3(0, 0, 1), 0);
}

// ---------------------------------------------------------------- coating pass

StructuredBuffer<float4> PrevSkinned : register(t11);
StructuredBuffer<float4> Normals     : register(t12);
Texture2D<float4>        CoatA       : register(t13);
Texture2D<float4>        CoatB       : register(t14);
Texture2D<float>         CoatWet     : register(t15);

struct CoatOut
{
	float4 pos : SV_Position;
	float3 rel : TEXCOORD0;      // camera-relative world position
	float3 prevRel : TEXCOORD1;  // where this point was last frame (camera-relative, this frame's origin)
	float3 n : TEXCOORD2;
	float2 auv : TEXCOORD3;      // atlas uv
};

CoatOut VSCoat(uint vid : SV_VertexID)
{
	CoatOut o = (CoatOut)0;
	o.pos = float4(2, 2, 2, 1);
	uint t = vid / 3u;
	if (t >= MeshTriCount)
		return o;
	uint body = BodyOfTri(t);
	if (body == 0xFFFFFFFFu)
		return o;
	uint4 tri = Tris[t];
	if (!TriUsable(tri))
		return o;  // all three corners agree, so the whole triangle is dropped
	uint  c = vid % 3u;
	uint  v = c == 0 ? tri.x : (c == 1 ? tri.y : tri.z);
	float3 n = Normals[v].xyz;
	float3 w = Skinned[v].xyz + n * CoatOffset;
	float3 pw = PrevSkinned[v].xyz + n * CoatOffset;
	o.rel = w - EyePos;
	o.prevRel = pw - EyePos;
	o.n = n;
	o.auv = AtlasUV(body, UVs[v]);
	o.pos = mul(DrawViewProj, float4(o.rel, 1.0f));
	return o;
}

float3 Background(float2 uv)
{
	float2 halfTexel = 0.5f * Screen.zw * ResScale;
	float2 t = clamp(saturate(uv) * ResScale, halfTexel, ResScale - halfTexel);
	return SceneColor.SampleLevel(LinearClamp, t, 0).rgb;
}

float Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

// GGX (Trowbridge-Reitz) specular with Schlick fresnel and Smith visibility
float GGXSpec(float3 N, float3 V, float3 L, float roughness, float f0)
{
	float3 H = normalize(L + V);
	float  NdotL = saturate(dot(N, L)), NdotV = saturate(dot(N, V)), NdotH = saturate(dot(N, H));
	float  a = max(roughness * roughness, 0.002f);
	float  a2 = a * a;
	float  dn = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
	float  D = a2 / (3.14159f * dn * dn);
	float  k = a * 0.5f;
	float  vis = 1.0f / ((NdotL * (1.0f - k) + k) * (NdotV * (1.0f - k) + k) + 1e-4f) * 0.25f;
	float  F = f0 + (1.0f - f0) * pow(1.0f - saturate(dot(H, V)), 5.0f);
	return D * vis * F * NdotL;
}

struct CoatPS
{
	float4 color : SV_Target0;
	float2 motion : SV_Target1;  // only bound before TAA
};

// Parallax occlusion: the coverage is a height field on the skin (exaggerated by Parallax.x). The view
// ray is marched down through it in the body's texture space, so thick fluid rises off the skin, hides
// what's behind it and shifts with the view; a short march toward the light gives it self-shadowing.
// Texture-space directions come from screen derivatives of position and uv (no tangents needed).
float2 ClampTile(float2 auv, float2 tileMin)
{
	float inset = 0.5f / (AtlasTiles * TileRes);
	return clamp(auv, tileMin + inset, tileMin + 1.0f / AtlasTiles - inset);
}

float2 ParallaxUV(float3 rel, float3 N, float2 auv, out float shadow)
{
	shadow = 1.0f;
	if (Parallax.w < 0.5f || Parallax.x <= 0.0f)
		return auv;
	float3 dpx = ddx(rel), dpy = ddy(rel);
	float2 dux = ddx(auv), duy = ddy(auv);
	float  det = dux.x * duy.y - dux.y * duy.x;
	if (abs(det) < 1e-14f)
		return auv;
	float3 T = (dpx * duy.y - dpy * dux.y) / det;  // world per atlas u
	float3 B = (dpy * dux.x - dpx * duy.x) / det;  // world per atlas v
	float  tt = max(dot(T, T), 1e-12f), bb = max(dot(B, B), 1e-12f);
	float2 tileMin = floor(auv * AtlasTiles) / AtlasTiles;
	float  hs = Parallax.x;
	float  hMax = FullHeight * hs * 1.5f;

	float3 V = normalize(-rel);
	float  vn = max(dot(V, N), 0.2f);
	float3 vt = V - N * dot(V, N);
	float2 vdir = float2(dot(vt, T) / tt, dot(vt, B) / bb) / vn;  // atlas uv per unit of height, toward the eye

	// from the top of the layer down: at height y the ray is over auv + vdir * y
	int    steps = clamp((int)Parallax.y, 4, 32);
	float  prevY = hMax;
	float  prevH = CoatA.SampleLevel(LinearClamp, ClampTile(auv + vdir * prevY, tileMin), 0).a * hs;
	float2 hit = auv;
	[loop] for (int k = 1; k <= steps; ++k) {
		float  y = hMax * (1.0f - (float)k / steps);
		float2 u = ClampTile(auv + vdir * y, tileMin);
		float  H = CoatA.SampleLevel(LinearClamp, u, 0).a * hs;
		if (H >= y) {
			float a0 = prevY - prevH, a1 = y - H;  // above the surface before, below it now
			float yy = lerp(prevY, y, saturate(a0 / max(a0 - a1, 1e-6f)));
			hit = ClampTile(auv + vdir * yy, tileMin);
			break;
		}
		prevY = y;
		prevH = H;
	}

	// self-shadow: anything taller between this point and the light
	float3 L = normalize(LightDir);
	float  ln = dot(L, N);
	if (Parallax.z > 0.0f && ln > 0.05f) {
		float3 lt = L - N * ln;
		float2 ldir = float2(dot(lt, T) / tt, dot(lt, B) / bb) / ln;
		float  h0 = CoatA.SampleLevel(LinearClamp, hit, 0).a * hs;
		float  occ = 0.0f;
		[loop] for (int j = 1; j <= 6; ++j) {
			float y = h0 + hMax * j / 6.0f;
			float H = CoatA.SampleLevel(LinearClamp, ClampTile(hit + ldir * (y - h0), tileMin), 0).a * hs;
			occ = max(occ, saturate((H - y) / max(hMax * 0.15f, 1e-4f)));
		}
		shadow = 1.0f - occ * saturate(Parallax.z);
	}
	return hit;
}

CoatPS PSCoat(CoatOut i)
{
	float  shadow;
	float2 auv = ParallaxUV(i.rel, normalize(i.n), i.auv, shadow);
	float4 A = CoatA.SampleLevel(LinearClamp, auv, 0);
	float  wet = CoatWet.SampleLevel(LinearClamp, auv, 0);
	float  h = A.a;
	if (h < 1e-4f && wet < 0.01f)
		discard;

	// hidden behind something in front of the skin (hands, hair, other bodies): fade out
	int2  px = int2(i.pos.xy);
	float dist = dot(i.rel, ViewForward);
	float d = SceneDepth.Load(int3(px, 0));
	float vis = 1.0f;
	if (!IsSky(d)) {
		float scene = dot(Reconstruct((i.pos.xy) * Screen.zw, d), ViewForward);
		vis = saturate((scene + DepthSlack - dist) / max(DepthSlack, 0.1f));
		if (vis <= 0.0f)
			discard;
	}

	float4 B = CoatB.SampleLevel(LinearClamp, auv, 0);
	float  invH = 1.0f / max(h, 1e-5f);
	float3 albedo = pow(saturate(A.rgb * invH), 2.2f) * CoatBrightness;
	float  milk = saturate(B.x * invH);
	float  spec = B.y * invH;
	float  gloss = B.z * invH;
	float  refraction = B.w * invH;

	// relief from the coverage: its gradient in the atlas, carried to the screen through uv
	// derivatives, then applied as a surface gradient (no tangents needed)
	float  texel = 1.0f / (AtlasTiles * TileRes);
	float  hx = CoatA.SampleLevel(LinearClamp, auv + float2(texel, 0), 0).a - CoatA.SampleLevel(LinearClamp, auv - float2(texel, 0), 0).a;
	float  hy = CoatA.SampleLevel(LinearClamp, auv + float2(0, texel), 0).a - CoatA.SampleLevel(LinearClamp, auv - float2(0, texel), 0).a;
	float2 gUV = float2(hx, hy) / (2.0f * texel) * max(Parallax.w > 0.5f ? Parallax.x : 1.0f, 1.0f);  // relief matches the height used
	float2 duvx = ddx(i.auv), duvy = ddy(i.auv);
	float  dhx = dot(gUV, duvx), dhy = dot(gUV, duvy);
	float3 N = normalize(i.n);
	float3 dpx = ddx(i.rel), dpy = ddy(i.rel);
	float3 r1 = cross(dpy, N), r2 = cross(N, dpx);
	float  det = dot(dpx, r1);
	if (abs(det) > 1e-10f) {
		float3 grad = sign(det) * (dhx * r1 + dhy * r2);
		N = normalize(abs(det) * N - grad * BumpScale);
	}
	float3 V = normalize(-i.rel);
	if (dot(N, V) < 0.0f)
		N = -N;

	float2 uv = i.pos.xy * Screen.zw;  // Screen is the rendered region
	float3 S = Background(uv);
	float  lum = Luma(S * 2.0f + Background(uv + float2(0.04f, 0.04f)) + Background(uv - float2(0.04f, 0.04f))) / 4.0f;
	float  light = clamp(lum * 1.6f, 0.02f, 16.0f);
	float3 L = normalize(LightDir);
	float  NdotV = saturate(dot(N, V));
	float  fres = 0.02f + 0.98f * pow(1.0f - NdotV, 5.0f);
	float3 R = reflect(-V, N);
	float2 rS = float2(dot(R, CamRight.xyz), -dot(R, CamUp.xyz));
	float3 env = Background(uv + rS * 0.06f);

	// 1. wet skin: darker, with a sharp water highlight and a faint reflection
	float3 col = S * lerp(1.0f, 1.0f - saturate(WetDarken), wet);
	float  wetRough = lerp(0.35f, 0.05f, saturate(WetGloss));
	col += GGXSpec(N, V, L, wetRough, 0.02f) * light * SpecStrength * wet * shadow;
	col = lerp(col, env, fres * wet * 0.5f);

	// 2. the fluid layer: milky medium over the (refracted) wet skin
	float  layer = saturate(h / max(FullHeight, 1e-4f));
	float  tau = exp(-FluidOpacity * h / max(FullHeight, 1e-4f) * lerp(0.4f, 2.0f, milk));
	float2 nS = float2(dot(N, CamRight.xyz), -dot(N, CamUp.xyz));
	float3 under = Background(uv + nS * refraction * 0.015f * layer) * lerp(1.0f, 1.0f - saturate(WetDarken), wet);
	float  diffuse = light * (0.35f + 0.65f * saturate(dot(N, L) * 0.5f + 0.5f) * shadow);
	float3 body = albedo * diffuse * lerp(0.3f, 1.0f, milk);
	float3 fluid = lerp(body, under * lerp(float3(1, 1, 1), albedo, 0.5f), tau);
	float  fluidRough = lerp(0.3f, 0.03f, saturate(gloss * 2.0f));
	fluid += GGXSpec(N, V, L, fluidRough, 0.03f) * light * spec * SpecStrength * 2.0f * shadow;
	fluid = lerp(fluid, env, fres * 0.6f);
	col = lerp(col, fluid, smoothstep(0.0f, 0.15f, layer));

	// firefly clamp against the surroundings
	float maxL = max(lum, 0.05f) * 10.0f;
	float l = Luma(col);
	if (l > maxL)
		col *= maxL / l;

	CoatPS o;
	o.color = float4(col, saturate(max(wet, smoothstep(0.0f, FullHeight * 0.15f, h))) * vis);
	float4 cur = mul(CurUnjittered, float4(i.rel, 1.0f));
	float4 prev = mul(PrevUnjittered, float4(i.prevRel, 1.0f));
	o.motion = float2(-0.5f, 0.5f) * (cur.xy / max(cur.w, 1e-4f) - prev.xy / max(prev.w, 1e-4f));
	return o;
}

// ---------------------------------------------------------------- fade / remove

struct FadeOut { float4 pos : SV_Position; };

FadeOut VSFade(uint vid : SV_VertexID)
{
	FadeOut o;
	float2 uv = float2((vid << 1) & 2, vid & 2);
	o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}

// Output is ignored: the blend state keeps dest * blend factor (the fade for this frame).
struct FadePS { float4 a : SV_Target0; float4 b : SV_Target1; };
FadePS PSFade(FadeOut i)
{
	FadePS o;
	o.a = 0;
	o.b = 0;
	return o;
}

// Particles never stay on anything: whatever stuck this frame (and was deposited above, if it was on
// skin) is removed.
RWStructuredBuffer<Particle> KillParticles : register(u0);

[numthreads(256, 1, 1)]
void CSKillStuck(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Capacity)
		return;
	uint f = KillParticles[id.x].flags;
	if ((f & FLAG_ALIVE) && (f & FLAG_STUCK))
		KillParticles[id.x].flags = 0;
}

// ---------------------------------------------------------------- running fluid

// Gravity map: every body triangle drawn into its tile of the atlas, writing the direction "down"
// takes in the body's texture space at that point (xy, a unit vector in tile uv), how steep the
// surface is (z: 0 level, 1 vertical) and how much tile uv one world unit is along that direction
// (w; 0 = no body here). Rebuilt every frame from the posed mesh, so fluid runs the right way
// whatever position the character is in.
struct GravOut
{
	float4 pos : SV_Position;
	nointerpolation float4 g : TEXCOORD0;
};

GravOut VSGrav(uint vid : SV_VertexID)
{
	GravOut o = (GravOut)0;
	o.pos = float4(2, 2, 2, 1);
	uint t = vid / 3u;
	if (t >= MeshTriCount)
		return o;
	uint body = BodyOfTri(t);
	if (body == 0xFFFFFFFFu)
		return o;
	uint4 tri = Tris[t];
	if (!TriUsable(tri))
		return o;
	float3 p0 = Skinned[tri.x].xyz, p1 = Skinned[tri.y].xyz, p2 = Skinned[tri.z].xyz;
	float2 u0 = UVs[tri.x], u1 = UVs[tri.y], u2 = UVs[tri.z];
	float3 e1w = p1 - p0, e2w = p2 - p0;
	float2 e1 = u1 - u0, e2 = u2 - u0;
	float3 n = cross(e1w, e2w);
	if (dot(n, n) < 1e-12f)
		return o;
	n = normalize(n);
	float3 down = float3(0, 0, -1);
	float3 vt = down - n * dot(down, n);  // downhill along the surface; its length is the steepness
	float  slope = length(vt);
	float2 dir = float2(0, 0);
	float  uvPerUnit = 0.0f;
	float  g11 = dot(e1w, e1w), g12 = dot(e1w, e2w), g22 = dot(e2w, e2w);
	float  det = g11 * g22 - g12 * g12;
	if (slope > 1e-3f && det > 1e-12f) {
		float  r1 = dot(e1w, vt), r2 = dot(e2w, vt);
		float2 ab = float2(g22 * r1 - g12 * r2, g11 * r2 - g12 * r1) / det;
		float2 du = ab.x * e1 + ab.y * e2;  // uv change for moving by vt
		float  l = length(du);
		if (l > 1e-8f) {
			dir = du / l;
			uvPerUnit = l / slope;
		}
	}
	if (uvPerUnit <= 0.0f) {
		// level here: nothing runs, but mark it as body
		float areaUV = abs(e1.x * e2.y - e1.y * e2.x);
		uvPerUnit = sqrt(areaUV / max(length(cross(e1w, e2w)), 1e-8f));
		slope = 0.0f;
	}
	uint  c = vid % 3u;
	float2 uv = c == 0 ? u0 : (c == 1 ? u1 : u2);
	float2 tile = float2(body % (uint)AtlasTiles, body / (uint)AtlasTiles);
	float2 a = (tile + saturate(uv)) / AtlasTiles;
	o.pos = float4(a.x * 2.0f - 1.0f, 1.0f - a.y * 2.0f, 0.5f, 1.0f);
	o.g = float4(dir, slope, uvPerUnit);
	return o;
}

float4 PSGrav(GravOut i) : SV_Target
{
	return i.g;
}

Texture2D<float4>   GravMap  : register(t16);
Texture2D<float4>   FlowInA  : register(t17);
Texture2D<float4>   FlowInB  : register(t18);
RWTexture2D<float4> FlowOutA : register(u0);
RWTexture2D<float4> FlowOutB : register(u1);

// Fluid running down the body. Only what's above the hold height moves (thin film stays: the wet
// trail); it moves downhill at a speed set by the slope and by how much fluid there is, carrying its
// colour and material with it. Semi-Lagrangian: each texel takes the running fluid from where it
// was a moment ago. The speed comes from the thicker of here and just uphill, so the front of a
// drip advances into dry skin instead of waiting for fluid that hasn't arrived. Nothing runs off
// the body or across into another body's tile.
[numthreads(8, 8, 1)]
void CSFlow(uint3 id : SV_DispatchThreadID)
{
	uint size = (uint)(AtlasTiles * TileRes);
	if (any(id.xy >= size))
		return;
	float4 a = FlowInA.Load(int3(id.xy, 0));
	float4 b = FlowInB.Load(int3(id.xy, 0));
	float4 g = GravMap.Load(int3(id.xy, 0));
	if (g.w <= 0.0f || Flow.z < 0.5f) {
		FlowOutA[id.xy] = a;
		FlowOutB[id.xy] = b;
		return;
	}
	float2 uv = (float2(id.xy) + 0.5f) / size;
	float2 tileMin = floor(uv * AtlasTiles) / AtlasTiles;
	float  hold = max(Flow.y * FullHeight, 1e-4f);
	float2 dirA = g.xy / AtlasTiles;          // atlas uv per tile uv
	float2 texelStep = g.xy / size;
	float  hUp = max(a.a, FlowInA.SampleLevel(LinearClamp, ClampTile(uv - texelStep * 1.5f, tileMin), 0).a);
	float  speed = Flow.x * g.z * saturate((hUp - hold) / hold);  // world units per second
	float2 src = ClampTile(uv - dirA * g.w * speed * DeltaTime, tileMin);
	if (GravMap.SampleLevel(LinearClamp, src, 0).w <= 0.0f)
		src = uv;  // nothing comes from outside the body
	float4 sa = FlowInA.SampleLevel(LinearClamp, src, 0);
	float4 sb = FlowInB.SampleLevel(LinearClamp, src, 0);
	// what stays here (up to the hold) + what ran in (the part above the hold where it came from)
	float keep = a.a > 1e-6f ? min(a.a, hold) / a.a : 0.0f;
	float came = sa.a > 1e-6f ? max(sa.a - hold, 0.0f) / sa.a : 0.0f;
	FlowOutA[id.xy] = a * keep + sa * came;
	FlowOutB[id.xy] = b * keep + sb * came;
}
