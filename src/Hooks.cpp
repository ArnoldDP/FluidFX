#include "Hooks.h"

#include "FluidRenderer.h"

namespace FluidFX::Hooks
{
	namespace
	{
		// The call into the post-processing chain (Main_PostProcessing), which is where Community
		// Shaders runs DLSS/FSR and where vanilla TAA runs inside the original. Drawing into kMAIN
		// here puts the fluid before every form of temporal anti-aliasing, which resolves its
		// sub-pixel shimmer like the rest of the scene. Community Shaders hooks this same call at
		// kPostPostLoad; we install later (kDataLoaded) so we wrap its thunk and run first.
		struct Main_PostProcessing
		{
			static void thunk(RE::ImageSpaceManager* a_this, uint32_t a3, RE::RENDER_TARGET a_target, void* a_4, bool a_5)
			{
				FluidRenderer::Get()->Render(RE::RENDER_TARGET::kMAIN, RenderStage::kBeforeTAA);
				func(a_this, a3, a_target, a_4, a_5);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The call into the HDR tonemap/cinematic blend pass. a_source is the HDR scene target about
		// to be tonemapped, so drawing into it puts the fluid under the tonemapper and the UI, but
		// after anti-aliasing. Kept as the "before tonemap" render stage.
		struct HDRTonemapBlendCinematic_Render
		{
			static void thunk(RE::ImageSpaceManager* a_this, RE::ImageSpaceEffect* a_effect, uint32_t a_source,
				uint32_t a_dest, RE::ImageSpaceShaderParam* a_param)
			{
				FluidRenderer::Get()->Render(a_source, RenderStage::kBeforeTonemap);
				func(a_this, a_effect, a_source, a_dest, a_param);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <class Hook>
		bool WriteCall(std::uintptr_t a_site, const char* a_what)
		{
			if (*reinterpret_cast<const std::uint8_t*>(a_site) != 0xE8) {
				logger::error("{} call site {:X} is not a CALL (byte {:02X}); not hooked",
					a_what, a_site - REL::Module::get().base(), *reinterpret_cast<const std::uint8_t*>(a_site));
				return false;
			}
			auto& trampoline = SKSE::GetTrampoline();
			Hook::func = trampoline.write_call<5>(a_site, Hook::thunk);
			logger::info("hooked {}", a_what);
			return true;
		}
	}

	void Install()
	{
		{
			REL::Relocation<std::uintptr_t> fn{ REL::RelocationID(100430, 107148) };
			WriteCall<Main_PostProcessing>(fn.address() + REL::Relocate(0x1F0, 0x1E7), "post-processing (before TAA)");
		}

		REL::Relocation<std::uintptr_t> fn{ REL::RelocationID(99023, 105674) };
		WriteCall<HDRTonemapBlendCinematic_Render>(fn.address() + REL::Relocate(0x1EA, 0x178), "HDR tonemap pass");
		// SE has a second call path into the same pass (mirrors Community Shaders)
		if (REL::Module::IsSE()) {
			const std::uintptr_t site2 = fn.address() + 0x230;
			if (*reinterpret_cast<const std::uint8_t*>(site2) == 0xE8) {
				auto& trampoline = SKSE::GetTrampoline();
				trampoline.write_call<5>(site2, HDRTonemapBlendCinematic_Render::thunk);
			}
		}
	}
}
