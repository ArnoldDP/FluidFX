#include "Colliders.h"

namespace FluidFX::Colliders
{
	namespace
	{
		// Skeleton capsules: bone A -> bone B with a radius. An empty B makes a sphere at A.
		struct BoneCapsule
		{
			const char* a;
			const char* b;
			float       radius;
		};
		constexpr BoneCapsule kCapsules[] = {
			{ "NPC Pelvis [Pelv]", "NPC Spine [Spn0]", 9.0f },
			{ "NPC Spine [Spn0]", "NPC Spine1 [Spn1]", 8.5f },
			{ "NPC Spine1 [Spn1]", "NPC Spine2 [Spn2]", 8.5f },
			{ "NPC Spine2 [Spn2]", "NPC Neck [Neck]", 7.5f },
			{ "NPC Neck [Neck]", "NPC Head [Head]", 3.5f },
			{ "NPC Head [Head]", nullptr, 8.0f },
			{ "NPC L Thigh [LThg]", "NPC L Calf [LClf]", 6.0f },
			{ "NPC R Thigh [RThg]", "NPC R Calf [RClf]", 6.0f },
			{ "NPC L Calf [LClf]", "NPC L Foot [Lft ]", 4.0f },
			{ "NPC R Calf [RClf]", "NPC R Foot [Rft ]", 4.0f },
			{ "NPC L UpperArm [LUar]", "NPC L Forearm [LLar]", 3.5f },
			{ "NPC R UpperArm [RUar]", "NPC R Forearm [RLar]", 3.5f },
			{ "NPC L Forearm [LLar]", "NPC L Hand [LHnd]", 2.8f },
			{ "NPC R Forearm [RLar]", "NPC R Hand [RHnd]", 2.8f },
		};
		constexpr int kCapsuleCount = static_cast<int>(std::size(kCapsules));

		struct SlotInfo
		{
			RE::FormID actor{ 0 };
			int        capsule{ 0 };
			uint32_t   lastFrame{ 0 };
		};

		std::array<GPUCollider, kMaxColliders> g_table{};
		std::array<SlotInfo, kMaxColliders>    g_slots{};
		std::array<RE::NiPoint3, kMaxColliders> g_slotPos{}, g_slotVel{};
		uint32_t                                g_frame{ 100 };
	}

	const std::array<GPUCollider, kMaxColliders>& Table() { return g_table; }

	int Build(const std::vector<RE::FormID>& a_actors, float a_dt)
	{
		++g_frame;
		for (int actorIndex = 0; actorIndex < static_cast<int>(a_actors.size()); ++actorIndex) {
			auto actor = RE::TESForm::LookupByID<RE::Actor>(a_actors[actorIndex]);
			auto root = actor ? actor->Get3D() : nullptr;
			if (!root) {
				continue;
			}
			const float scale = actor->GetScale();
			for (int i = 0; i < kCapsuleCount; ++i) {
				auto na = root->GetObjectByName(RE::BSFixedString(kCapsules[i].a));
				if (!na) {
					continue;
				}
				auto nb = kCapsules[i].b ? root->GetObjectByName(RE::BSFixedString(kCapsules[i].b)) : nullptr;
				const RE::FormID id = a_actors[actorIndex];

				int slot = -1, freeSlot = -1;
				for (int s = 0; s < kMaxColliders; ++s) {
					if (g_slots[s].actor == id && g_slots[s].capsule == i) {
						slot = s;
						break;
					}
					// reuse only slots idle long enough that nothing can still be stuck to them
					if (freeSlot < 0 && (g_slots[s].actor == 0 || g_frame - g_slots[s].lastFrame > 30)) {
						freeSlot = s;
					}
				}
				if (slot < 0) {
					slot = freeSlot;
				}
				if (slot < 0) {
					continue;
				}
				const bool continuing = g_slots[slot].actor == id && g_slots[slot].capsule == i && g_slots[slot].lastFrame == g_frame - 1;
				g_slots[slot] = { id, i, g_frame };

				// bone velocity and acceleration from frame to frame (fling and momentum)
				const auto&  f = na->world;
				RE::NiPoint3 vel{}, acc{};
				if (continuing && a_dt > 0.0f) {
					vel = (f.translate - g_slotPos[slot]) / a_dt;
					if (vel.Length() > 2000.0f) {
						vel = {};  // teleport, not motion
					}
					acc = (vel - g_slotVel[slot]) / a_dt;
					const float am = acc.Length();
					if (am > 40000.0f) {
						acc = acc * (40000.0f / am);
					}
				}
				g_slotPos[slot] = f.translate;
				g_slotVel[slot] = vel;

				auto&              g = g_table[slot];
				const RE::NiPoint3 b = nb ? nb->world.translate : f.translate;
				g.a[0] = f.translate.x, g.a[1] = f.translate.y, g.a[2] = f.translate.z;
				g.b[0] = b.x, g.b[1] = b.y, g.b[2] = b.z;
				g.radius = kCapsules[i].radius * scale;
				g.valid = 1.0f;
				float*      rows[3]{ g.r0, g.r1, g.r2 };
				const float velc[3]{ vel.x, vel.y, vel.z };
				for (int r = 0; r < 3; ++r) {
					for (int k = 0; k < 3; ++k) {
						rows[r][k] = f.rotate.entry[r][k];
					}
					rows[r][3] = velc[r];
				}
				g.ts[0] = f.translate.x, g.ts[1] = f.translate.y, g.ts[2] = f.translate.z;
				g.ts[3] = f.scale;
				g.acc[0] = acc.x, g.acc[1] = acc.y, g.acc[2] = acc.z;
				g.acc[3] = static_cast<float>(actorIndex);
			}
		}
		int highest = 0;
		for (int s = 0; s < kMaxColliders; ++s) {
			if (g_slots[s].lastFrame != g_frame) {
				g_table[s].valid = 0.0f;
			}
			if (g_slots[s].actor != 0) {
				highest = s + 1;
			}
		}
		return highest;
	}
}
