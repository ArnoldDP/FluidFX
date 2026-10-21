#include "BoneTracker.h"

#include "Config.h"

namespace FluidFX
{
	namespace
	{
		// name, attach reach (game units from the bone to a surface point that may pin to it)
		struct BoneDef
		{
			const char* name;
			float       reach;
		};

		// Vanilla/XPMSE skeleton plus the 3BA / CBPC physics bones, so fluid jiggles with them.
		constexpr std::array<BoneDef, BoneTracker::kBonesPerActor> kBones{ {
			{ "NPC Pelvis [Pelv]", 16 },
			{ "NPC Spine [Spn0]", 16 },
			{ "NPC Spine1 [Spn1]", 16 },
			{ "NPC Spine2 [Spn2]", 16 },
			{ "NPC Neck [Neck]", 8 },
			{ "NPC Head [Head]", 13 },
			{ "NPC L Clavicle [LClv]", 9 },
			{ "NPC R Clavicle [RClv]", 9 },
			{ "NPC L UpperArm [LUar]", 7 },
			{ "NPC R UpperArm [RUar]", 7 },
			{ "NPC L UpperarmTwist1 [LUt1]", 7 },
			{ "NPC R UpperarmTwist1 [RUt1]", 7 },
			{ "NPC L Forearm [LLar]", 6 },
			{ "NPC R Forearm [RLar]", 6 },
			{ "NPC L ForearmTwist1 [LLt1]", 6 },
			{ "NPC R ForearmTwist1 [RLt1]", 6 },
			{ "NPC L Hand [LHnd]", 6 },
			{ "NPC R Hand [RHnd]", 6 },
			{ "NPC L Thigh [LThg]", 10 },
			{ "NPC R Thigh [RThg]", 10 },
			{ "NPC L FrontThigh", 9 },
			{ "NPC R FrontThigh", 9 },
			{ "NPC L RearThigh", 9 },
			{ "NPC R RearThigh", 9 },
			{ "NPC L Calf [LClf]", 7 },
			{ "NPC R Calf [RClf]", 7 },
			{ "NPC L Foot [Lft ]", 5 },
			{ "NPC R Foot [Rft ]", 5 },
			{ "L Breast01", 9 },
			{ "L Breast02", 9 },
			{ "L Breast03", 8 },
			{ "R Breast01", 9 },
			{ "R Breast02", 9 },
			{ "R Breast03", 8 },
			{ "NPC L Butt", 11 },
			{ "NPC R Butt", 11 },
			{ "NPC Belly", 12 },
			{ "NPC L Pussy02", 5 },
			{ "NPC R Pussy02", 5 },
			{ "VaginaB1", 5 },
			{ "Clitoral1", 4 },
			// penis bones deliberately absent: the shaft is where the fluid comes from, and pinning
			// to it made the tail of every spurt pool at the tip (skin-mesh attach skips it too)
			{ "NPC L Breast", 9 },
			{ "NPC R Breast", 9 },
			{ "NPC Spine2 [Spn2]", 14 },
			{ "NPC L Toe0 [LToe]", 4 },
			{ "NPC R Toe0 [RToe]", 4 },
			{ "NPC L Finger12 [LF12]", 3 },
			{ "NPC R Finger12 [RF12]", 3 },
		} };
	}

	void BoneTracker::RequestActor(RE::ActorHandle a_actor)
	{
		std::scoped_lock l(requestLock);
		if (std::find(requested.begin(), requested.end(), a_actor) == requested.end()) {
			requested.push_back(a_actor);
		}
	}

	void BoneTracker::ResolveNodes(Slot& a_slot, RE::Actor* a_actor)
	{
		auto root = a_actor->Get3D();
		if (root == a_slot.cachedRoot && root) {
			return;
		}
		a_slot.cachedRoot = root;
		for (std::size_t i = 0; i < kBones.size(); ++i) {
			a_slot.nodes[i].reset();
			if (root) {
				if (auto obj = root->GetObjectByName(RE::BSFixedString(kBones[i].name))) {
					a_slot.nodes[i] = RE::NiPointer<RE::NiAVObject>(obj);
				}
			}
		}
	}

	void BoneTracker::Update(const RE::NiPoint3& a_cameraPos)
	{
		float range;
		bool  enabled;
		{
			auto cfg = Config::Get();
			std::scoped_lock l(cfg->lock);
			enabled = cfg->settings.bodyAttach;
			range = cfg->settings.attachActorRange;
		}

		// candidates: actors that emitted, then the nearest loaded actors around the camera
		std::vector<std::pair<float, RE::ActorHandle>> candidates;
		if (enabled) {
			std::vector<RE::ActorHandle> req;
			{
				std::scoped_lock l(requestLock);
				req.swap(requested);
			}
			auto consider = [&](RE::ActorHandle h, float bias) {
				auto a = h.get();
				if (!a || !a->Get3D() || a->IsDisabled()) {
					return;
				}
				float d = a->GetPosition().GetDistance(a_cameraPos);
				if (d > range && bias == 0.0f) {
					return;
				}
				for (auto& c : candidates) {
					if (c.second == h) {
						return;
					}
				}
				candidates.emplace_back(d - bias, h);
			};
			for (auto& h : req) {
				consider(h, 100000.0f);
			}
			if (auto player = RE::PlayerCharacter::GetSingleton()) {
				consider(player->CreateRefHandle(), 0.0f);
			}
			if (auto pl = RE::ProcessLists::GetSingleton()) {
				for (auto& h : pl->highActorHandles) {
					consider(h, 0.0f);
				}
			}
			std::sort(candidates.begin(), candidates.end(), [](auto& a, auto& b) { return a.first < b.first; });
			if (candidates.size() > kMaxActors) {
				candidates.resize(kMaxActors);
			}
		}

		// keep slots whose actor is still a candidate, free the rest
		std::array<bool, kMaxActors> keep{};
		for (uint32_t s = 0; s < kMaxActors; ++s) {
			auto& slot = slots[s];
			if (!slot.generation) {
				continue;
			}
			bool still = false;
			for (auto& c : candidates) {
				if (c.second == slot.actor) {
					still = true;
					break;
				}
			}
			if (still) {
				keep[s] = true;
			} else {
				slot = Slot{};
			}
		}
		for (auto& c : candidates) {
			bool has = false;
			for (auto& slot : slots) {
				if (slot.generation && slot.actor == c.second) {
					has = true;
					break;
				}
			}
			if (has) {
				continue;
			}
			for (uint32_t s = 0; s < kMaxActors; ++s) {
				if (!slots[s].generation) {
					slots[s].actor = c.second;
					slots[s].generation = nextGeneration++;
					if (nextGeneration > 0xFFFF) {  // particles store 16-bit generations
						nextGeneration = 1;
					}
					keep[s] = true;
					break;
				}
			}
		}

		tracked = 0;
		trackedIDs.clear();
		for (uint32_t s = 0; s < kMaxActors; ++s) {
			auto& slot = slots[s];
			auto  actorPtr = slot.generation ? slot.actor.get() : RE::NiPointer<RE::Actor>();
			auto  actor = actorPtr.get();
			if (actor) {
				ResolveNodes(slot, actor);
				++tracked;
				trackedIDs.push_back(actor->GetFormID());
			}
			for (uint32_t b = 0; b < kBonesPerActor; ++b) {
				auto& out = bones[s * kBonesPerActor + b];
				auto& node = slot.nodes[b];
				if (!actor || !node) {
					out = GPUBone{};
					continue;
				}
				const auto& w = node->world;
				out.row0[0] = w.rotate.entry[0][0];
				out.row0[1] = w.rotate.entry[0][1];
				out.row0[2] = w.rotate.entry[0][2];
				out.row0[3] = w.translate.x;
				out.row1[0] = w.rotate.entry[1][0];
				out.row1[1] = w.rotate.entry[1][1];
				out.row1[2] = w.rotate.entry[1][2];
				out.row1[3] = w.translate.y;
				out.row2[0] = w.rotate.entry[2][0];
				out.row2[1] = w.rotate.entry[2][1];
				out.row2[2] = w.rotate.entry[2][2];
				out.row2[3] = w.translate.z;
				out.scale = w.scale > 1e-4f ? w.scale : 1.0f;
				out.generation = slot.generation;
				out.radius = kBones[b].reach * (actor->GetScale() > 0.0f ? actor->GetScale() : 1.0f);
				out.pad = 0;
			}
		}
	}
}
