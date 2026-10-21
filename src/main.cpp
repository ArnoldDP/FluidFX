#include "Config.h"
#include "Hooks.h"
#include "Menu.h"
#include "OCumBridge.h"

namespace
{
	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			FluidFX::Menu::Register();
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			// after Community Shaders' kPostPostLoad hooks, so our tonemap thunk wraps theirs
			FluidFX::Hooks::Install();
			FluidFX::OCumBridge::Get()->Register();
			break;
		default:
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse, { .trampoline = true, .trampolineSize = 64 });
	logger::info("FluidFX {} loading", SKSE::GetPluginVersion().string());

	FluidFX::Config::Get()->Load();

	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
