#pragma once

// Uploads skeleton bone transforms of nearby actors so stuck particles can ride on them.
// Each tracked actor owns a fixed slot of kBonesPerActor bones; a slot's generation changes
// when it is handed to a different actor, which detaches every particle still pinned to it.

namespace FluidFX
{
	// Must match FluidCommon.hlsli
	struct GPUBone
	{
		float    row0[4];  // rotation row 0, translation x
		float    row1[4];  // rotation row 1, translation y
		float    row2[4];  // rotation row 2, translation z
		float    scale;
		uint32_t generation;  // 0 = invalid
		float    radius;      // attach reach for this bone
		float    pad;
	};
	static_assert(sizeof(GPUBone) == 64);

	class BoneTracker
	{
	public:
		static constexpr uint32_t kMaxActors = 8;
		static constexpr uint32_t kBonesPerActor = 48;
		static constexpr uint32_t kMaxBones = kMaxActors * kBonesPerActor;

		static BoneTracker* Get()
		{
			static BoneTracker singleton;
			return &singleton;
		}

		// Main/render thread, once per frame. Fills `bones` (kMaxBones entries).
		void Update(const RE::NiPoint3& a_cameraPos);
		const std::array<GPUBone, kMaxBones>& Bones() const { return bones; }
		uint32_t TrackedActors() const { return tracked; }
		const std::vector<RE::FormID>& TrackedActorIDs() const { return trackedIDs; }

		void RequestActor(RE::ActorHandle a_actor);  // emitter actors are always tracked

	private:
		struct Slot
		{
			RE::ActorHandle actor;
			uint32_t        generation{ 0 };
			RE::NiAVObject* cachedRoot{ nullptr };
			std::array<RE::NiPointer<RE::NiAVObject>, kBonesPerActor> nodes{};
		};

		void ResolveNodes(Slot& a_slot, RE::Actor* a_actor);

		std::array<Slot, kMaxActors>      slots{};
		std::array<GPUBone, kMaxBones>    bones{};
		std::vector<RE::ActorHandle>      requested;
		std::mutex                        requestLock;
		uint32_t                          nextGeneration{ 1 };
		uint32_t                          tracked{ 0 };
		std::vector<RE::FormID>           trackedIDs;
	};
}
