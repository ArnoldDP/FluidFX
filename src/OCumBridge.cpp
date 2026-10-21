#include "OCumBridge.h"

#include "Config.h"
#include "Emitters.h"

namespace FluidFX
{
	namespace
	{
		float IntensityFrom(const Binding& a_binding, float a_numArg)
		{
			// OCum passes load size as a fraction of max storage (0..1) for cum shots
			return a_binding.useNumArgAsIntensity ? std::clamp(0.6f + a_numArg * 1.2f, 0.6f, 1.6f) : 1.0f;
		}

		// OCum skips the external cum shot during vaginal sex, blowjobs and anal; we ask OStim's
		// OMetadata the same questions through Papyrus before emitting.
		struct SceneCheck
		{
			RE::ActorHandle actor;
			Binding         binding;
			float           intensity{ 1.0f };
			std::atomic<int> pending{ 0 };
			std::atomic<bool> internal{ false };
		};

		class FindActionCallback : public RE::BSScript::IStackCallbackFunctor
		{
		public:
			explicit FindActionCallback(std::shared_ptr<SceneCheck> a_check) :
				check(std::move(a_check)) {}

			void operator()(RE::BSScript::Variable a_result) override
			{
				if (a_result.IsInt() && a_result.GetSInt() != -1) {
					check->internal = true;
				}
				if (--check->pending == 0 && !check->internal) {
					if (auto actor = check->actor.get()) {
						Emitters::Get()->Start(actor.get(), check->binding, check->intensity);
					}
				} else if (check->pending == 0) {
					logger::info("'{}' skipped: internal scene", check->binding.eventName);
				}
			}
			void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

		private:
			std::shared_ptr<SceneCheck> check;
		};

		void StartWithSceneFilter(RE::Actor* a_actor, const Binding& a_binding, float a_intensity, const std::string& a_sceneID)
		{
			auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			if (!vm || a_sceneID.empty()) {
				Emitters::Get()->Start(a_actor, a_binding, a_intensity);
				return;
			}
			static constexpr std::array actions{ "vaginalsex", "blowjob", "analsex" };
			auto check = std::make_shared<SceneCheck>();
			check->actor = a_actor->CreateRefHandle();
			check->binding = a_binding;
			check->intensity = a_intensity;
			check->pending = static_cast<int>(actions.size());
			for (auto action : actions) {
				RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb(new FindActionCallback(check));
				auto args = RE::MakeFunctionArguments(std::string(a_sceneID), std::string(action));
				if (!vm->DispatchStaticCall("OMetadata", "FindAction", args, cb)) {
					// OStim not present or call failed: treat as external
					logger::warn("OMetadata.FindAction dispatch failed; emitting without scene filter");
					if (--check->pending == 0 && !check->internal) {
						Emitters::Get()->Start(a_actor, a_binding, a_intensity);
					}
				}
			}
		}
	}

	void OCumBridge::Register()
	{
		if (auto source = SKSE::GetModCallbackEventSource()) {
			source->AddEventSink(this);
			logger::info("listening for mod events");
		}
	}

	void OCumBridge::Trigger(RE::Actor* a_actor, std::string_view a_eventName, float a_numArg)
	{
		auto cfg = Config::Get();
		Binding binding;
		{
			std::scoped_lock l(cfg->lock);
			auto b = cfg->FindBinding(a_eventName);
			if (!b) {
				return;
			}
			binding = *b;
		}
		Emitters::Get()->Start(a_actor, binding, IntensityFrom(binding, a_numArg));
	}

	RE::BSEventNotifyControl OCumBridge::ProcessEvent(const SKSE::ModCallbackEvent* a_event, RE::BSTEventSource<SKSE::ModCallbackEvent>*)
	{
		if (!a_event || !a_event->sender) {
			return RE::BSEventNotifyControl::kContinue;
		}
		auto cfg = Config::Get();
		Binding binding;
		{
			std::scoped_lock l(cfg->lock);
			if (!cfg->settings.enabled) {
				return RE::BSEventNotifyControl::kContinue;
			}
			auto b = cfg->FindBinding(a_event->eventName.c_str());
			if (!b || !b->enabled) {
				return RE::BSEventNotifyControl::kContinue;
			}
			binding = *b;
		}
		auto actor = a_event->sender->As<RE::Actor>();
		if (!actor) {
			return RE::BSEventNotifyControl::kContinue;
		}

		float intensity = IntensityFrom(binding, a_event->numArg);
		std::string sceneID = a_event->strArg.c_str() ? a_event->strArg.c_str() : "";
		if (binding.skipInternalScenes) {
			StartWithSceneFilter(actor, binding, intensity, sceneID);
		} else {
			Emitters::Get()->Start(actor, binding, intensity);
		}
		return RE::BSEventNotifyControl::kContinue;
	}
}
