#pragma once

// Bone capsules for the classic solver (from the old cum-shader): the torso, head and limbs of
// every tracked actor as capsules on stable slots, so film attached to a slot keeps riding the
// same bone from frame to frame. Each slot also carries the bone's velocity and acceleration
// (fling, momentum) and its actor index (transfer between bodies, matching BodyMesh's bodies).

namespace FluidFX::Colliders
{
	constexpr int kMaxColliders = 256;

	// Must match the Collider struct in FluidClassic.hlsl.
	struct GPUCollider
	{
		float a[3];
		float radius;
		float b[3];
		float valid;
		float r0[4], r1[4], r2[4];  // rows of the bone's world rotation; w = bone velocity x, y, z
		float ts[4];                // translate xyz, scale w
		float acc[4];               // acceleration xyz, w = actor index
	};
	static_assert(sizeof(GPUCollider) == 112);

	// a_actors: this frame's actors in the same order given to BodyMesh::Update.
	// Returns the collider count to give the GPU (highest used slot + 1).
	int Build(const std::vector<RE::FormID>& a_actors, float a_dt);
	const std::array<GPUCollider, kMaxColliders>& Table();
}
