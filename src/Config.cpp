#include "Config.h"

namespace FluidFX
{
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(StreamSettings,
		matchedSpacing, spacing, protectTime)

	// Profile has more fields than nlohmann's macros take (64), so its JSON is written by hand from
	// this list. Same keys as before; a key missing from a file keeps its default.
#define FLUIDFX_PROFILE_FIELDS(X) \
	X(name) X(color) X(opacity) X(refraction) X(specular) X(gloss) X(particleSize) X(particleCount) \
	X(sprayDensity) X(sprayTightness) X(stringiness) X(stringLength) X(speed) X(gravity) X(drag) X(viscosity) \
	X(adhesion) X(absorbRate) X(airLifetime) X(smoothing) X(thicknessScale) X(cohesion) X(shading) X(toonBands) \
	X(outline) X(highlightSize) X(rim) X(strands) X(ribbonWidth) X(membrane) X(ribbonThickness) X(twist) \
	X(fan) X(headSize) X(tailDribble) X(fanDelay) X(fanTime) X(airMilkiness) X(airThickness) X(surfaceMilkiness) \
	X(spreadiness) X(leveling) X(buildup) X(webStrength) X(webMaxLength) X(webPlasticity) X(webThickness) X(webSag) \
	X(dripRate) X(beadSize) X(actorBrightness) X(dripStretch) X(dripLife) X(beadWeight) X(stringStiffness) X(surfaceTension) \
	X(stiffness) X(filmStability) X(flingSensitivity) X(transferRate) X(dripLoad) X(brightness) X(discSize) X(stream)

	void to_json(json& a_j, const Profile& a_p)
	{
#define FLUIDFX_TO(f) a_j[#f] = a_p.f;
		FLUIDFX_PROFILE_FIELDS(FLUIDFX_TO)
#undef FLUIDFX_TO
	}

	void from_json(const json& a_j, Profile& a_p)
	{
		const Profile def{};
#define FLUIDFX_FROM(f) \
		if (auto it = a_j.find(#f); it != a_j.end()) \
			it->get_to(a_p.f); \
		else \
			a_p.f = def.f;
		FLUIDFX_PROFILE_FIELDS(FLUIDFX_FROM)
#undef FLUIDFX_FROM
	}
#undef FLUIDFX_PROFILE_FIELDS

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Binding,
		eventName, enabled, profile, nodes, localDir, localOffset, pattern,
		pulsesMin, pulsesMax, pulseDuration, intervalMin, intervalMax, intensityFalloff,
		flowDuration, useNumArgAsIntensity, skipInternalScenes)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(CoatSettings,
		enabled, resolution, spread, blur, fullHeight, opacity, bump, specular, brightness, wetTime, wetDarken, wetGloss, offset, depthSlack, fadeTime, streakTime, streakMax, parallax, heightScale, parallaxSteps, selfShadow, flow, flowSpeed, flowHold)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(TrailSettings,
		enabled, time, maxLength, taper, minSpeed)

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings,
		enabled, capacity, reverseZ, collisionThickness, depthCollision, worldGravity, lightDir, ambient,
		bodyAttach, attachReachScale, attachActorRange, meshAttach, meshReach, renderMode, renderStage, specularAA, drawUnjittered, cameraSource, surfaceSmoothing, maxBlurRadius,
		pbfEnabled, pbfIterations, pbfKernelScale,
		solver, substeps, classicIterations, capsuleScale, depthWorldOnly, actorMargin, meshAttachDistance, emitClearance, surfaceTracking, surfaceOffset,
		renderRadiusScale, ropeTubes, smoothIterations, edgeDepth, strandRoundness, curvatureIterations, curvatureStrength, edgeSoftness, normalRadius, thicknessSmoothing, temporalBlend, stretchAmount, maxStretch,
		motionStretch, filmSpread, flattenWorldFilm, flattenActorFilm, shapeSmoothing, depthStabilize, depthBias, filmDepthSlack, coat, trail)

	std::filesystem::path Config::Root()
	{
		return std::filesystem::path("Data/SKSE/Plugins/FluidFX");
	}

	static std::string SafeFileName(std::string_view a_name)
	{
		std::string out;
		for (char c : a_name) {
			out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == ' ') ? c : '_';
		}
		return out.empty() ? "Unnamed" : out;
	}

	void Config::AddDefaults()
	{
		if (FindProfile("Semen") < 0) {
			Profile p;
			p.name = "Semen";
			p.strands = 5;
			p.membrane = 0.8f;
			p.stringiness = 0.85f;
			p.webStrength = 0.6f;
			p.dripRate = 0.5f;
			profiles.push_back(p);
		}
		if (FindProfile("Squirt") < 0) {
			Profile p;
			p.name = "Squirt";
			p.color = { 0.92f, 0.93f, 0.95f };
			p.opacity = 0.12f;
			p.refraction = 0.8f;
			p.specular = 0.9f;
			p.gloss = 160.0f;
			p.particleSize = 0.28f;
			p.particleCount = 2500;
			p.sprayDensity = 2200.0f;
			p.sprayTightness = 0.75f;
			p.stringiness = 0.05f;
			p.stringLength = 0.8f;
			p.speed = 300.0f;
			p.viscosity = 0.02f;
			p.adhesion = 0.3f;
			p.absorbRate = 0.5f;
			p.smoothing = 0.6f;
			p.thicknessScale = 0.6f;
			p.cohesion = 0.15f;
			profiles.push_back(p);
		}

		if (!FindBinding("ocum_play_cum_shoot_effect")) {
			Binding b;
			b.eventName = "ocum_play_cum_shoot_effect";
			b.profile = "Semen";
			b.nodes = { "Urethra", "NPC Genitals06 [Gen06]" };
			b.useNumArgAsIntensity = true;
			b.skipInternalScenes = true;
			bindings.push_back(b);
		}
		if (!FindBinding("ocum_squirt_spurt")) {
			Binding b;
			b.eventName = "ocum_squirt_spurt";
			b.profile = "Squirt";
			b.nodes = { "NPC Genitals02 [Gen02]", "NPC Pelvis [Pelv]" };
			b.pulsesMin = 1;
			b.pulsesMax = 7;
			b.pulseDuration = 0.25f;
			b.intervalMin = 0.2f;
			b.intervalMax = 0.5f;
			b.intensityFalloff = 0.08f;
			bindings.push_back(b);
		}
		if (!FindBinding("ocum_squirt_flow")) {
			Binding b;
			b.eventName = "ocum_squirt_flow";
			b.profile = "Squirt";
			b.nodes = { "NPC Genitals02 [Gen02]", "NPC Pelvis [Pelv]" };
			b.pattern = Pattern::kFlow;
			b.flowDuration = 3.0f;
			bindings.push_back(b);
		}
	}

	void Config::Load()
	{
		std::scoped_lock l(lock);
		profiles.clear();
		bindings.clear();

		const auto root = Root();
		try {
			std::ifstream in(root / "FluidFX.json");
			if (in) {
				json j = json::parse(in, nullptr, true, true);
				settings = j.value("settings", Settings{});
				bindings = j.value("bindings", std::vector<Binding>{});
			}
		} catch (const std::exception& e) {
			logger::error("FluidFX.json: {}", e.what());
		}

		std::error_code ec;
		for (auto& entry : std::filesystem::directory_iterator(root / "Profiles", ec)) {
			if (entry.path().extension() != ".json") {
				continue;
			}
			try {
				std::ifstream in(entry.path());
				Profile p = json::parse(in, nullptr, true, true).get<Profile>();
				if (FindProfile(p.name) >= 0) {
					logger::warn("duplicate profile '{}' in {}, skipped", p.name, entry.path().filename().string());
					continue;
				}
				profiles.push_back(std::move(p));
			} catch (const std::exception& e) {
				logger::error("{}: {}", entry.path().filename().string(), e.what());
			}
		}

		const auto before = profiles.size() + bindings.size();
		AddDefaults();
		if (profiles.size() + bindings.size() != before) {
			Save();
			for (auto& p : profiles) {
				SaveProfile(p);
			}
		}
		logger::info("loaded {} profiles, {} bindings", profiles.size(), bindings.size());
	}

	void Config::Save()
	{
		std::scoped_lock l(lock);
		try {
			std::filesystem::create_directories(Root());
			json j;
			j["settings"] = settings;
			j["bindings"] = bindings;
			std::ofstream(Root() / "FluidFX.json") << j.dump(2);
		} catch (const std::exception& e) {
			logger::error("saving FluidFX.json: {}", e.what());
		}
	}

	void Config::SaveProfile(const Profile& a_profile)
	{
		try {
			std::filesystem::create_directories(Root() / "Profiles");
			std::ofstream(Root() / "Profiles" / (SafeFileName(a_profile.name) + ".json")) << json(a_profile).dump(2);
		} catch (const std::exception& e) {
			logger::error("saving profile '{}': {}", a_profile.name, e.what());
		}
	}

	void Config::DeleteProfile(std::size_t a_index)
	{
		std::scoped_lock l(lock);
		if (a_index >= profiles.size()) {
			return;
		}
		std::error_code ec;
		std::filesystem::remove(Root() / "Profiles" / (SafeFileName(profiles[a_index].name) + ".json"), ec);
		profiles.erase(profiles.begin() + a_index);
	}

	int Config::FindProfile(std::string_view a_name) const
	{
		for (std::size_t i = 0; i < profiles.size(); ++i) {
			if (_stricmp(profiles[i].name.c_str(), std::string(a_name).c_str()) == 0) {
				return static_cast<int>(i);
			}
		}
		return -1;
	}

	const Binding* Config::FindBinding(std::string_view a_eventName) const
	{
		for (auto& b : bindings) {
			if (_stricmp(b.eventName.c_str(), std::string(a_eventName).c_str()) == 0) {
				return &b;
			}
		}
		return nullptr;
	}
}
