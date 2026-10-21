// FluidFX: spatial hash of the skinned actor-mesh triangles, rebuilt every frame.
// Each triangle goes into the cell of its centroid as a linked list (head per cell, next per
// triangle); cells are larger than a triangle, so a 3x3x3 neighbourhood finds every candidate.
// (Same scheme as the old cum-shader TriBinShaders.)

#include "FluidCommon.hlsli"

StructuredBuffer<float4> Skinned  : register(t4);
StructuredBuffer<uint4>  MeshTris : register(t5);
RWStructuredBuffer<int>  TriHead  : register(u0);
RWStructuredBuffer<int>  TriNext  : register(u1);

[numthreads(256, 1, 1)]
void CSTriClear(uint3 id : SV_DispatchThreadID)
{
	if (id.x <= MeshHashMask)
		TriHead[id.x] = -1;
}

[numthreads(256, 1, 1)]
void CSTriBin(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= MeshTriCount)
		return;
	uint4 t = MeshTris[id.x];
	TriNext[id.x] = -1;
	// a corner that wasn't skinned (w = 0, see BodyMesh.cpp) sits at the world origin: leave the
	// triangle out, so nothing can collide with or stick to a sliver stretched across the room
	if (min(Skinned[t.x].w, min(Skinned[t.y].w, Skinned[t.z].w)) < 0.5f)
		return;
	float3 c = (Skinned[t.x].xyz + Skinned[t.y].xyz + Skinned[t.z].xyz) / 3.0f;
	int prev;
	InterlockedExchange(TriHead[TriHash(int3(floor(c / MeshCell)))], int(id.x), prev);
	TriNext[id.x] = prev;
}
