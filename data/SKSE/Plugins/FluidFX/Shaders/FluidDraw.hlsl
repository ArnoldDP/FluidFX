// FluidFX draw: each particle is a ray-traced capsule impostor (sphere when not linked),
// stretched to the particle it is strung to so streams read as continuous ribbons.

#include "FluidCommon.hlsli"

StructuredBuffer<Particle> Particles  : register(t0);
StructuredBuffer<Profile>  Profiles   : register(t1);
Texture2D<float>           SceneDepth : register(t2);
Texture2D<float4>          SceneColor : register(t3);
SamplerState               LinearClamp : register(s0);

cbuffer DrawCB : register(b1)
{
	float3 ViewRight;
	float  ProjScaleY;  // projection _22: pixels-per-unit = ProjScaleY * height * 0.5 / w
	float3 ViewUp;
	float  MinPixelRadius;
	float  DrawDepthBias;
	float  DrawFilmSlack;
	float  DrawSpecularAA;
	float  DrawPad0;
	float2 ResScale;      // rendered fraction of the targets (DLSS/FSR render into the top-left corner)
	float2 DrawPad1;
};

// Screen uv (0..1 over the rendered region) -> scene copy, kept inside the rendered region.
float4 SceneSample(float2 uv)
{
	float2 halfTexel = 0.5f * Screen.zw * ResScale;
	float2 t = clamp(saturate(uv) * ResScale, halfTexel, ResScale - halfTexel);
	return SceneColor.SampleLevel(LinearClamp, t, 0);
}

struct VSOut
{
	float4 pos : SV_Position;
	float3 rel : TEXCOORD0;
	nointerpolation float3 a : TEXCOORD1;
	nointerpolation float3 b : TEXCOORD2;
	nointerpolation float  radius : TEXCOORD3;
	nointerpolation uint   profile : TEXCOORD4;
	nointerpolation float  alpha : TEXCOORD5;
};

VSOut Degenerate()
{
	VSOut o = (VSOut)0;
	o.pos = float4(0, 0, 0, 0);
	return o;
}

VSOut VSMain(uint vid : SV_VertexID)
{
	uint instance = vid / 6u;
	uint corner = vid % 6u;
	if (instance >= RangeCount)
		return Degenerate();

	uint slot = (RangeStart + instance) % Capacity;
	Particle p = Particles[slot];
	if ((p.flags & FLAG_ALIVE) == 0 || p.wet <= 0.0f)
		return Degenerate();

	Profile pr = Profiles[p.profile];
	float3 A = p.pos - EyePos;
	float3 B = A;
	float r = p.radius;
	float alpha = 1.0f;

	if (p.flags & FLAG_STUCK) {
		// spreads out a little and fades as it soaks in
		r *= 1.0f + 0.6f * (1.0f - p.wet);
		alpha = saturate(p.wet * 1.5f);
	} else {
		bool linked = false;
		if (p.parentSerial != 0 && pr.stringiness > 0.05f) {
			Particle q = Particles[p.parent];
			if ((q.flags & FLAG_ALIVE) && q.serial == p.parentSerial) {
				B = q.pos - EyePos;
				linked = true;
			}
		}
		if (!linked)
			B = A - p.vel * (1.0f / 60.0f) * 1.5f;  // motion stretch
	}

	// keep tiny particles at least MinPixelRadius wide, fading them instead of shimmering
	float w = max(mul(ViewProj, float4(A, 1.0f)).w, 0.01f);
	float pixR = r * ProjScaleY * Screen.y * 0.5f / w;
	if (pixR < MinPixelRadius) {
		alpha *= pixR / MinPixelRadius;
		r *= MinPixelRadius / max(pixR, 1e-3f);
	}

	float3 mid = (A + B) * 0.5f;
	float3 v = normalize(mid);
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
	// widen slightly so the ray-traced silhouette never clips against the quad
	float pad = r * 1.15f;
	float3 c0 = A - ax * pad;
	float3 c1 = B + ax * pad;

	static const float2 corners[6] = { float2(0, -1), float2(0, 1), float2(1, 1), float2(0, -1), float2(1, 1), float2(1, -1) };
	float2 cc = corners[corner];
	float3 worldRel = lerp(c0, c1, cc.x) + side * pad * cc.y;
	// pull toward the camera by the radius so the front of the capsule is never behind the quad
	worldRel -= v * r;

	VSOut o;
	o.pos = mul(DrawViewProj, float4(worldRel, 1.0f));
	o.rel = worldRel;
	o.a = A;
	o.b = B;
	o.radius = r;
	o.profile = p.profile;
	o.alpha = alpha;
	return o;
}

// iq's ray/capsule intersection, ray origin at the eye
float CapsuleHit(float3 rd, float3 pa, float3 pb, float r)
{
	float3 ro = 0;
	float3 ba = pb - pa;
	float3 oa = ro - pa;
	float baba = dot(ba, ba);
	if (baba < 1e-8f) {
		float b = dot(rd, oa);
		float c = dot(oa, oa) - r * r;
		float h = b * b - c;
		return h < 0 ? -1.0f : -b - sqrt(h);
	}
	float bard = dot(ba, rd);
	float baoa = dot(ba, oa);
	float rdoa = dot(rd, oa);
	float oaoa = dot(oa, oa);
	float a = baba - bard * bard;
	float b = baba * rdoa - baoa * bard;
	float c = baba * oaoa - baoa * baoa - r * r * baba;
	float h = b * b - a * c;
	if (h >= 0.0f) {
		float t = (-b - sqrt(h)) / a;
		float y = baoa + t * bard;
		if (y > 0.0f && y < baba)
			return t;
		float3 oc = (y <= 0.0f) ? oa : ro - pb;
		b = dot(rd, oc);
		c = dot(oc, oc) - r * r;
		h = b * b - c;
		if (h > 0.0f)
			return -b - sqrt(h);
	}
	return -1.0f;
}

float3 CapsuleNormal(float3 pos, float3 a, float3 b, float r)
{
	float3 ba = b - a;
	float3 pa = pos - a;
	float bb = dot(ba, ba);
	float h = bb > 1e-8f ? clamp(dot(pa, ba) / bb, 0.0f, 1.0f) : 0.0f;
	return normalize(pa - h * ba);
}

float Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

struct PSOut
{
	float4 color : SV_Target0;
	float  depth : SV_Depth;
};

PSOut PSMain(VSOut i)
{
	float3 rd = normalize(i.rel);
	float t = CapsuleHit(rd, i.a, i.b, i.radius);
	if (t <= 0.0f)
		discard;

	float3 hit = rd * t;
	float3 N = CapsuleNormal(hit, i.a, i.b, i.radius);
	float hitDist = dot(hit, ViewForward);

	float2 uv = i.pos.xy * Screen.zw;
	int2 px = int2(i.pos.xy);
	float d = SceneDepth.Load(int3(px, 0));
	float soft = 1.0f;
	if (!IsSky(d)) {
		float sceneDist = dot(Reconstruct(uv, d), ViewForward);
		if (hitDist > sceneDist)
			discard;
		soft = saturate((sceneDist - hitDist) / max(i.radius * 1.5f, 0.05f));
	}

	Profile pr = Profiles[i.profile];
	float3 V = -rd;
	float NdotV = saturate(dot(N, V));
	float fres = 0.02f + 0.98f * pow(1.0f - NdotV, 5.0f);

	// screen-space normal for refraction / reflection offsets
	float2 nS = float2(dot(N, ViewRight), -dot(N, ViewUp));
	float w = max(dot(hit, ViewForward), 0.01f);
	float pixR = i.radius * ProjScaleY * Screen.y * 0.5f / w;
	float2 refrUV = uv - nS * pr.refraction * pixR * 2.5f * Screen.zw;
	float3 bg = SceneSample(refrUV).rgb;

	// cheap environment estimate: wide taps around the pixel (adapts body brightness to the scene)
	float2 tap = float2(0.04f, 0.06f);
	float3 env = (SceneSample(uv + float2(tap.x, tap.y)).rgb +
	              SceneSample(uv + float2(-tap.x, tap.y)).rgb +
	              SceneSample(uv + float2(tap.x, -tap.y)).rgb +
	              SceneSample(uv + float2(-tap.x, -tap.y)).rgb) * 0.25f;
	float envL = max(Luma(env), 0.02f);

	float3 L = normalize(LightDir);
	float3 H = normalize(L + V);
	float diffuse = saturate(dot(N, L)) * (1.0f - Ambient) + Ambient;
	float3 body = pr.color * diffuse * lerp(float3(envL, envL, envL), env, 0.5f) * 1.6f;

	// specular AA: small on-screen drops get a broader highlight so it can't shrink below a pixel
	float glossAA = max(pr.gloss, 1.0f) * saturate(pixR / 6.0f);
	glossAA = max(glossAA, 2.0f);
	float spec = pr.specular * pow(saturate(dot(N, H)), glossAA) * (pr.gloss + 2.0f) / (glossAA + 2.0f) * envL * 6.0f;
	float2 reflUV = uv + nS * pixR * 4.0f * Screen.zw;
	float3 refl = SceneSample(reflUV).rgb * fres * pr.specular;

	float3 transmission = bg * lerp(float3(1, 1, 1), pr.color, 0.35f);
	float3 col = lerp(transmission, body, saturate(pr.opacity)) + spec + refl;

	float maxL = max(envL, 0.05f) * 10.0f;
	float lum = Luma(col);
	if (lum > maxL)
		col *= maxL / lum;

	PSOut o;
	float alpha = soft * i.alpha;
	// the refraction already contains the background, so even watery fluids composite at full
	// coverage; low-opacity fluids read through their highlights and distortion instead
	o.color = float4(col, alpha);
	o.depth = saturate(hitDist / 100000.0f);
	return o;
}
