// FluidFX shared definitions. Struct layouts must match FluidRenderer.h.

#define FLAG_ALIVE 1u
#define FLAG_STUCK 2u

struct Particle
{
	float3 pos;
	float  age;
	float3 vel;
	float  life;
	float3 normal;
	float  wet;
	uint   profile;
	uint   parent;
	uint   serial;
	uint   parentSerial;
	float  radius;
	uint   flags;
	uint   attachBones;   // bone0 | bone1 << 16
	float  attachWeight;  // weight of bone0
	float3 local0;        // position in bone0 space
	uint   attachGen;     // generation0 | generation1 << 16
	float3 local1;        // position in bone1 space
	float  rest;          // rope rest length to the parent (its spawn spacing)
};

// Drawn shape of a particle (Yu & Turk anisotropic kernel), written by CSAniso.
struct Splat
{
	float3 c;      // drawn centre (world)
	float  bound;  // largest radius
	float3 i0;     // rows: principal axis / radius (world)
	uint   flags;
	float3 i1;
	float  pad1;
	float3 i2;
	float  pad2;
};
#define SPLAT_VALID 1u
#define SPLAT_FILM 2u

#define FLAG_ATTACHED 4u   // pinned to two bones
#define FLAG_MESH 8u       // pinned to a skin-mesh triangle: attachBones = triangle,
                           // local0 = (barycentric b1, b2, offset along normal), attachGen = mesh generation
#define FLAG_ON_ACTOR (FLAG_ATTACHED | FLAG_MESH)

// Skinned actor meshes (body, hands, feet, face), skinned on the CPU each frame. See BodyMesh.cpp.
cbuffer MeshCB : register(b4)
{
	uint  MeshTriCount;
	float MeshCell;        // triangle hash cell size
	uint  MeshHashMask;
	uint  MeshGeneration;  // low 16 bits; changes when triangle numbering changes
	uint  MeshEnabled;
	float MeshReach;       // how far from a triangle a hit still counts, in particle radii
	uint  MeshVertCount;
	uint  MeshPad;
};

uint TriHash(int3 c)
{
	return ((uint)(c.x * 73856093) ^ (uint)(c.y * 19349663) ^ (uint)(c.z * 83492791)) & MeshHashMask;
}
#define MAX_BONES 384u

struct Bone
{
	float4 row0;  // rotation row, translation x
	float4 row1;
	float4 row2;
	float  scale;
	uint   generation;  // 0 = slot unused
	float  radius;      // attach reach
	float  pad;
};

float3 BoneToWorld(Bone b, float3 l)
{
	l *= b.scale;
	return float3(dot(b.row0.xyz, l), dot(b.row1.xyz, l), dot(b.row2.xyz, l)) + float3(b.row0.w, b.row1.w, b.row2.w);
}

float3 WorldToBone(Bone b, float3 w)
{
	float3 d = w - float3(b.row0.w, b.row1.w, b.row2.w);
	return (b.row0.xyz * d.x + b.row1.xyz * d.y + b.row2.xyz * d.z) / b.scale;
}

struct Spawn
{
	float3 pos;
	uint   slot;
	float3 vel;
	uint   profile;
	uint   parent;
	uint   serial;
	uint   parentSerial;
	float  radius;
	float  rest;
	float3 side;        // ribbon: direction to the neighbouring strand
	uint   sideSlot;    // ribbon: neighbouring strand's particle born with this one
	uint   sideSerial;  // 0 = none
	float  sideRest;    // ribbon: spacing to it at birth (a hair: it leaves as one line)
	float  sideMax;     // ribbon: spacing once fully fanned out
	float  fanOffset;   // ribbon: where this strand ends up across the ribbon (signed, units)
	float3 spawnPad;
};

struct Profile
{
	float3 color;
	float  opacity;
	float  refraction;
	float  specular;
	float  gloss;
	float  absorbRate;
	float  stringiness;
	float  stringLength;
	float  gravity;
	float  drag;
	float  viscosity;
	float  adhesion;
	float  airLifetime;
	float  smoothing;       // surface mode: blur size in game units
	float  thicknessScale;  // surface mode: how fast the fluid turns opaque as it builds up
	float  cohesion;        // neighbour pull: beads, merging, film that joins up
	float  toon;            // 0 = realistic liquid, 1 = cartoon (blends where fluids overlap)
	float  toonBands;       // light steps in the cartoon ramp
	float  outline;         // cartoon outline strength / width
	float  highlightSize;   // cartoon highlight blob size
	float  rim;             // cartoon rim light strength
	float  profilePad;
	float  membrane;        // ribbon sheet between strands (0 = separate strands)
	float  ribbonThickness; // ribbon sheet thickness
	float  fanDelay;        // seconds as one line before fanning out
	float  fanTime;         // seconds the fan-out takes
	float  airMilkiness;    // milkiness multiplier while in flight
	float  airThickness;    // thickness multiplier while in flight
	float  surfaceMilkiness;// milkiness multiplier once landed
	float  spreadiness;     // landed fluid's freedom to spread along the surface
	float  leveling;        // piled-up fluid slumps back down at this rate
	float  buildup;         // max pile height, particle radii
	float2 profilePad4;
	float  webStrength;     // 0 = no webs; how hard web strands pull
	float  webMaxLength;    // a web strand snaps past this length (game units)
	float  webPlasticity;   // how readily a held strand lengthens (thins) instead of snapping
	float  webThickness;    // strand radius relative to particle radius
	float  webSag;          // how much a strand sags in the middle
	float  dripRate;        // how readily collected fluid on undersides lets go as a hanging drip
	float  beadSize;        // a drip's bead is this much bigger than the fluid it came from
	float  actorBrightness; // brightness multiplier for fluid on characters
	float  dripStretch;     // seconds for a drip to grow by e (its strand lengthens on this timer)
	float  dripLife;        // a drip snaps after this many seconds
	float  beadWeight;      // extra weight of a drip's bead (pulls the strand down)
	float  brightness;      // brightness multiplier everywhere
	// classic solver (old cum-shader), per profile
	float  stringStiffness; // how hard webbing springs pull back
	float  surfaceTension;  // strands, necking and droplet formation
	float  stiffness;       // 0 = soft and squishy, 1 = rigidly incompressible
	float  filmStability;   // damps solver jitter in fluid resting on surfaces
	float  flingSensitivity;// how easily sudden body movement throws fluid off
	float  transferRate;    // how readily fluid moves to another body on contact
	float  dripLoad;        // classic: how much fluid must collect before it drips off
	float  discSize;        // size multiplier for the flat discs on surfaces
	float  streamProtect;   // seconds new airborne fluid skips the density push-apart
	float3 profilePad9;
};

#define FLAG_BEAD 16u  // a drip's bead: heavier, hangs from the fluid it left

// Web / drip links: up to BONDS_PER_PARTICLE per particle, owned per particle (both ends keep a
// copy for ordinary webs, so the pull is symmetric). uint4: partner slot, partner serial (0 = empty),
// rest length (asfloat), length at formation (asfloat; negative marks a drip link).
#define BONDS_PER_PARTICLE 4u

// While a particle is airborne its attachment fields are free, so they carry its ribbon link:
//   attachBones = neighbouring strand's slot, attachGen = its serial (0 = none),
//   local0 = ribbon side direction, local1 = (spacing at birth, spacing fanned out, fan offset).
// Landing overwrites them, which is exactly when a ribbon should end.
bool RibbonSide(Particle p, StructuredBuffer<Particle> ps, out Particle s)
{
	s = (Particle)0;
	if ((p.flags & FLAG_STUCK) || p.attachGen == 0)
		return false;
	s = ps[p.attachBones];
	return (s.flags & FLAG_ALIVE) && s.serial == p.attachGen;
}

cbuffer FrameCB : register(b0)
{
	float4x4 ViewProj;     // camera-relative world -> clip (game's own jittered matrix)
	float4x4 InvViewProj;  // clip -> camera-relative world
	float3   EyePos;       // world position the camera-relative space is centred on
	float    DeltaTime;
	float3   ViewForward;
	float    Time;
	float4   Screen;       // width, height, 1/width, 1/height
	float3   LightDir;     // world space, towards the light
	float    Ambient;
	uint     SpawnCount;
	uint     RangeStart;
	uint     RangeCount;
	uint     Capacity;
	float    Gravity;
	float    CollisionThickness;
	uint     ReverseZ;
	uint     DepthCollision;
	uint     BodyAttach;
	float    AttachReach;
	float2   FramePad;
	float4x4 DrawViewProj;     // what fluid is rasterized with: jittered before TAA (like the scene),
	float4x4 InvDrawViewProj;  // the game's un-jittered copy after it; depth tests use the jittered one
	float4x4 CurUnjittered;    // motion vectors, in the game's convention (un-jittered matrices)
	float4x4 PrevUnjittered;
};

float Hash(uint n)
{
	n = (n << 13u) ^ n;
	n = n * (n * n * 15731u + 789221u) + 1376312589u;
	return float(n & 0x7fffffffu) / float(0x7fffffff);
}

bool IsSky(float d)
{
	return ReverseZ ? (d <= 0.0f) : (d >= 1.0f);
}

// camera-relative position -> (uv, ndc depth). Returns false when off screen or behind the eye.
bool ProjectToScreen(float3 rel, out float2 uv, out float ndcZ)
{
	float4 clip = mul(ViewProj, float4(rel, 1.0f));
	uv = 0;
	ndcZ = 0;
	if (clip.w <= 0.001f)
		return false;
	float3 ndc = clip.xyz / clip.w;
	uv = float2(ndc.x * 0.5f + 0.5f, -ndc.y * 0.5f + 0.5f);
	ndcZ = ndc.z;
	return all(uv > 0.0f) && all(uv < 1.0f);
}

// screen uv + depth-buffer value -> camera-relative position
float3 Reconstruct(float2 uv, float d)
{
	float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, d, 1.0f);
	float4 rel = mul(InvViewProj, clip);
	return rel.xyz / rel.w;
}
