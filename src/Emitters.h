#pragma once

#include "Config.h"

namespace FluidFX
{
	class Emitters
	{
	public:
		static Emitters* Get()
		{
			static Emitters singleton;
			return &singleton;
		}

		// Start emitting for a binding from an actor. a_intensity scales speed and density (1 = normal).
		void Start(RE::Actor* a_actor, const Binding& a_binding, float a_intensity);
		void StopAll();
		void Update(float a_dt);  // render thread, once per frame

		std::size_t ActiveCount();

	private:
		struct Pulse
		{
			float start;
			float duration;
			float intensity;
		};

		struct Emitter
		{
			RE::ActorHandle              actor;
			Binding                      binding;
			int                          profileIndex{ 0 };
			float                        intensity{ 1.0f };
			std::vector<Pulse>           pulses;
			float                        elapsed{ 0.0f };
			float                        accumulator{ 0.0f };
			int                          budget{ 0 };
			int                          currentPulse{ -1 };
			static constexpr int         kMaxStrands = 9;
			std::array<uint32_t, kMaxStrands>     lastSlot{};
			std::array<uint32_t, kMaxStrands>     lastSerial{};
			std::array<RE::NiPoint3, kMaxStrands> lastSpawnPos{};
			RE::NiPoint3                 lastOrigin;
			float                        pulseSpeed{ 1.0f };   // per-pulse variation
			float                        pulseWidth{ 1.0f };
			float                        pulseTwist{ 0.0f };
			float                        phase[4]{};  // per-emitter wobble phases
			bool                         hasLastOrigin{ false };
			RE::NiPoint3                 smoothDir;      // aim, low-passed (the node's rotation jitters frame to frame)
			RE::NiPoint3                 smoothVel;      // node velocity, low-passed
			RE::NiPoint3                 prevDir, prevVel; // last frame's, so rows interpolate across the frame
			RE::NiPointer<RE::NiAVObject> node;
		};

		bool ResolveNode(Emitter& a_em, RE::Actor* a_actor);

		std::mutex           lock;
		std::vector<Emitter> emitters;
		std::mt19937         rng{ std::random_device{}() };
		uint32_t             serial{ 1 };
	};
}
