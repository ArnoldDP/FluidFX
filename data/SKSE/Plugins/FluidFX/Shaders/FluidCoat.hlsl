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
	float2 CoatPad;
	float4 CamRight;      // camera basis (screen-space offsets for refraction / reflection)
	float4 CamUp;
};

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
	float2 d : TEXCOORD0;                         // offset from the centre, in footprint radii
	nointerpolation float4 colH : TEXCOORD1;      // colour, peak height
	nointerpolation float4 mat : TEXCOORD2;       // milkiness, specular, gloss, refraction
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

	static const float2 corners[6] = { float2(-1, -1), float2(1, -1), float2(-1, 1), float2(-1, 1), float2(1, -1), float2(1, 1) };
	float2 c = corners[vid % 6u];
	float2 tile = float2(body % (uint)AtlasTiles, body / (uint)AtlasTiles);
	float2 a = (tile + saturate(uv) + c * halfUV) / AtlasTiles;
	// clip to the body's own tile so a footprint near the uv edge can't paint a neighbour
	a = clamp(a, tile / AtlasTiles, (tile + 1.0f) / AtlasTiles);
	o.pos = float4(a.x * 2.0f - 1.0f, 1.0f - a.y * 2.0f, 0.5f, 1.0f);
	o.d = c;  // footprint radius R = 2 sigma
	Profile pr = Profiles[p.profile];
	o.colH = float4(pr.color * max(pr.brightness, 0.0f) * max(pr.actorBrightness, 0.0f), peak);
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
	float d2 = dot(i.d, i.d);
	if (d2 > 1.0f)
		discard;
	float h = i.colH.w * exp(-2.0f * d2);  // gaussian: d in footprint radii, sigma = half of one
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

CoatPS PSCoat(CoatOut i)
{
	float4 A = CoatA.SampleLevel(LinearClamp, i.auv, 0);
	float  wet = CoatWet.SampleLevel(LinearClamp, i.auv, 0);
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

	float4 B = CoatB.SampleLevel(LinearClamp, i.auv, 0);
	float  invH = 1.0f / max(h, 1e-5f);
	float3 albedo = pow(saturate(A.rgb * invH), 2.2f) * CoatBrightness;
	float  milk = saturate(B.x * invH);
	float  spec = B.y * invH;
	float  gloss = B.z * invH;
	float  refraction = B.w * invH;

	// relief from the coverage: its gradient in the atlas, carried to the screen through uv
	// derivatives, then applied as a surface gradient (no tangents needed)
	float  texel = 1.0f / (AtlasTiles * TileRes);
	float  hx = CoatA.SampleLevel(LinearClamp, i.auv + float2(texel, 0), 0).a - CoatA.SampleLevel(LinearClamp, i.auv - float2(texel, 0), 0).a;
	float  hy = CoatA.SampleLevel(LinearClamp, i.auv + float2(0, texel), 0).a - CoatA.SampleLevel(LinearClamp, i.auv - float2(0, texel), 0).a;
	float2 gUV = float2(hx, hy) / (2.0f * texel);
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
	col += GGXSpec(N, V, L, wetRough, 0.02f) * light * SpecStrength * wet;
	col = lerp(col, env, fres * wet * 0.5f);

	// 2. the fluid layer: milky medium over the (refracted) wet skin
	float  layer = saturate(h / max(FullHeight, 1e-4f));
	float  tau = exp(-FluidOpacity * h / max(FullHeight, 1e-4f) * lerp(0.4f, 2.0f, milk));
	float2 nS = float2(dot(N, CamRight.xyz), -dot(N, CamUp.xyz));
	float3 under = Background(uv + nS * refraction * 0.015f * layer) * lerp(1.0f, 1.0f - saturate(WetDarken), wet);
	float  diffuse = light * (0.35f + 0.65f * saturate(dot(N, L) * 0.5f + 0.5f));
	float3 body = albedo * diffuse * lerp(0.3f, 1.0f, milk);
	float3 fluid = lerp(body, under * lerp(float3(1, 1, 1), albedo, 0.5f), tau);
	float  fluidRough = lerp(0.3f, 0.03f, saturate(gloss * 2.0f));
	fluid += GGXSpec(N, V, L, fluidRough, 0.03f) * light * spec * SpecStrength * 2.0f;
	fluid = lerp(fluid, env, fres * 0.6f);
	col = lerp(col, fluid, smoothstep(0.0f, 0.15f, layer));

	// firefly clamp against the surroundings
	float maxL = max(lum, 0.05f) * 10.0f;
	float l = Luma(col);
	if (l > maxL)
		col *= maxL / l;

	CoatPS o;
	o.color = float4(col, saturate(max(wet * 4.0f, h / max(FullHeight * 0.05f, 1e-5f))) * vis);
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
