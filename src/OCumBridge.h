#pragma once

// Listens for the mod events OCum sends on orgasm and starts the matching fluid emitters.

namespace FluidFX
{
	class OCumBridge : public RE::BSTEventSink<SKSE::ModCallbackEvent>
	{
	public:
		static OCumBridge* Get()
		{
			static OCumBridge singleton;
			return &singleton;
		}

		void Register();

		// Fire a binding directly (menu test button). Skips the scene filter.
		static void Trigger(RE::Actor* a_actor, std::string_view a_eventName, float a_numArg);

		RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* a_event, RE::BSTEventSource<SKSE::ModCallbackEvent>*) override;
	};
}
