#include "Menu.h"

#include "BodyMesh.h"
#include "BoneTracker.h"
#include "Config.h"
#include "Emitters.h"
#include "FluidRenderer.h"
#include "OCumBridge.h"

#include "SKSEMenuFramework.h"

namespace FluidFX::Menu
{
	namespace
	{
		int  g_selectedProfile = 0;
		char g_newProfileName[64] = "New Fluid";
		bool g_dirtyProfiles = false;
		bool g_dirtySettings = false;

		void Tooltip(const char* a_text)
		{
			if (ImGui::IsItemHovered()) {
				ImGui::SetTooltip("%s", a_text);
			}
		}

		bool Slider(const char* a_label, float* a_v, float a_min, float a_max, const char* a_tip, const char* a_fmt = "%.3f")
		{
			bool changed = ImGui::SliderFloat(a_label, a_v, a_min, a_max, a_fmt);
			Tooltip(a_tip);
			return changed;
		}

		void __stdcall RenderGeneral()
		{
			auto cfg = Config::Get();
			auto renderer = FluidRenderer::Get();
			std::scoped_lock l(cfg->lock);
			auto& s = cfg->settings;

			g_dirtySettings |= ImGui::Checkbox("Enabled", &s.enabled);

			ImGui::SeparatorText("Status");
			if (!renderer->Ready()) {
				ImGui::TextColored(ImVec4(1, 0.6f, 0.2f, 1), "Renderer not initialised yet (starts on first frame in game)");
			}
			if (!renderer->LastError().empty()) {
				ImGui::TextColored(ImVec4(1, 0.3f, 0.3f, 1), "%s", renderer->LastError().c_str());
			}
			ImGui::Text("Live particles (approx): %u / %u", renderer->ApproxAlive(), renderer->Capacity());
			ImGui::Text("Active emitters: %zu", Emitters::Get()->ActiveCount());
			ImGui::Text("Reverse-Z depth detected: %s", renderer->ReverseZDetected() ? "yes" : "no");

			ImGui::SeparatorText("Rendering");
			const char* modes[] = { "Particles", "Liquid surface" };
			g_dirtySettings |= ImGui::Combo("Render mode", &s.renderMode, modes, 2);
			Tooltip("Liquid surface: strands become tapered tubes and nearby fluid is smoothed into one surface.");
			const char* stages[] = { "Before anti-aliasing", "Before tonemap" };
			g_dirtySettings |= ImGui::Combo("Render stage", &s.renderStage, stages, 2);
			Tooltip("Before anti-aliasing: the fluid is drawn before TAA / DLSS / FSR (with motion vectors), so they smooth its "
					"shimmer like the rest of the scene. Before tonemap: drawn after anti-aliasing (the old behaviour).");
			g_dirtySettings |= ImGui::Checkbox("Specular anti-aliasing", &s.specularAA);
			Tooltip("Widens highlights on tiny drops so they can't twinkle. With 'Before anti-aliasing' you can try it off for sharper highlights.");
			const char* camSources[] = { "Main camera cache", "Live renderer state" };
			g_dirtySettings |= ImGui::Combo("Camera source", &s.cameraSource, camSources, 2);
			Tooltip("Where the fluid takes its camera from. The cache keeps matrices and position from the same moment; "
					"the live state can pair them from different moments (fluid drifts with camera motion). Switch to compare.");
			g_dirtySettings |= ImGui::Checkbox("Stabilize (un-jittered camera)", &s.drawUnjittered);
			Tooltip("The fluid is drawn after the game's TAA, so drawing with TAA's per-frame camera jitter makes it wobble. Leave on unless it misaligns with the scene.");
			if (s.renderMode == 1) {
				g_dirtySettings |= Slider("Smoothing multiplier", &s.surfaceSmoothing, 0.0f, 3.0f, "Scales every profile's smoothing. 0 = tubes only, no blending.");
				g_dirtySettings |= ImGui::SliderInt("Smoothing passes", &s.smoothIterations, 1, 4);
				Tooltip("Rounds of a-trous smoothing (each covers 1 to 16 px scales). More = smoother, merges more.");
				g_dirtySettings |= Slider("Edge depth", &s.edgeDepth, 0.25f, 10.0f, "Depth gap (game units) the smoothing won't cross, so separate layers stay separate.");
				g_dirtySettings |= Slider("Strand roundness", &s.strandRoundness, 0.0f, 1.0f, "Thin fluid (strands, drops) gets less smoothing so it stays round instead of flattening into ribbons. 0 = smooth everything equally.");
				g_dirtySettings |= ImGui::SliderInt("Surface tension passes", &s.curvatureIterations, 0, 40);
				Tooltip("Curvature-flow passes after the smoothing: the surface evens out the way surface tension shapes real liquid, with no plateaus or puffy edges. 0 = off. Each pass costs a little GPU time.");
				g_dirtySettings |= Slider("Surface tension strength", &s.curvatureStrength, 0.0f, 1.0f, "Step size of each surface tension pass.");
				g_dirtySettings |= Slider("Edge softness", &s.edgeSoftness, 0.0f, 3.0f, "Outlines fade out with the fluid's thickness instead of a hard cut-out edge. 0 = hard edges.");
				g_dirtySettings |= ImGui::SliderInt("Normal smoothing (px)", &s.normalRadius, 0, 4);
				Tooltip("Surface direction is fitted over this many pixels around each point, so highlights, milkiness and cartoon bands don't sparkle or crawl. 0 = old two-pixel method.");
				g_dirtySettings |= Slider("Thickness smoothing", &s.thicknessSmoothing, 0.0f, 4.0f, "How far thickness (and so colour/opacity) spreads, relative to the surface smoothing.");
				g_dirtySettings |= Slider("Temporal blend", &s.temporalBlend, 0.0f, 0.95f, "Weight of last frame's surface. Higher = steadier, slight lag on fast fluid. 0 = off.");
				g_dirtySettings |= ImGui::SliderInt("Depth stabilize (px)", &s.depthStabilize, 0, 6);
				Tooltip("Fills the dithered holes Skyrim puts in actors near the camera, so fluid on them doesn't flicker.");

				ImGui::SeparatorText("Particle shape");
				g_dirtySettings |= ImGui::Checkbox("Draw strands as tubes", &s.ropeTubes);
				Tooltip("Off (default): airborne fluid is drawn as particles stretched along their motion and blended over frames, like the old shader, so streams read as smooth arcs. On: straight tubes between strand particles.");
				g_dirtySettings |= Slider("Drawn size", &s.renderRadiusScale, 0.5f, 3.0f, "Drawn particle size relative to the simulated one. Bigger overlaps into a continuous surface.");
				g_dirtySettings |= Slider("Neighbour shaping", &s.stretchAmount, 0.0f, 1.0f, "0 = round particles, 1 = flattened/stretched to fit their neighbours (sheets, puddles).");
				g_dirtySettings |= Slider("Max stretch", &s.maxStretch, 1.0f, 8.0f, "Longest to shortest axis cap.");
				g_dirtySettings |= Slider("Motion stretch", &s.motionStretch, 0.0f, 3.0f, "Loose airborne drops stretched along their path.");
				g_dirtySettings |= Slider("Film spread", &s.filmSpread, 0.0f, 4.0f, "Fluid on actors drawn as flat discs this much wider, so a sparse coating joins into one layer.");
				ImGui::SeparatorText("Trails");
				g_dirtySettings |= ImGui::Checkbox("Trails behind fast drops", &s.trail.enabled);
				Tooltip("Fast drops that aren't part of a strand leave a tapering tail along the curved path they just flew.");
				if (s.trail.enabled) {
					g_dirtySettings |= Slider("Trail time", &s.trail.time, 0.01f, 0.3f, "How much of the drop's recent path the tail covers.", "%.2f s");
					g_dirtySettings |= Slider("Trail max length", &s.trail.maxLength, 0.5f, 20.0f, "Longest a tail can get (game units).", "%.1f");
					g_dirtySettings |= Slider("Trail taper", &s.trail.taper, 0.0f, 1.0f, "Radius at the end of the tail, relative to the drop. 0 = a point.");
					g_dirtySettings |= Slider("Trail min speed", &s.trail.minSpeed, 5.0f, 400.0f, "Tails start at this speed and reach full length at twice it.", "%.0f");
				}
				ImGui::SeparatorText("Coating on characters");
				g_dirtySettings |= ImGui::Checkbox("Draw fluid on skin as a coating", &s.coat.enabled);
				Tooltip("Fluid that has landed on a character is painted onto the skin itself (in the body's texture space) instead of drawn as particles: it follows the body exactly, with a wet sheen where fluid has been. Strands, drips and fluid in the air are still particles.");
				if (s.coat.enabled) {
					const int resOptions[] = { 256, 512, 1024 };
					int resIdx = s.coat.resolution <= 256 ? 0 : (s.coat.resolution <= 512 ? 1 : 2);
					const char* resNames[] = { "256 (low)", "512", "1024 (high, 4x memory)" };
					if (ImGui::Combo("Coating detail", &resIdx, resNames, 3)) {
						s.coat.resolution = resOptions[resIdx];
						g_dirtySettings = true;
					}
					g_dirtySettings |= Slider("Coating spread", &s.coat.spread, 1.0f, 6.0f, "How far each landed particle spreads on the skin, relative to its size. Higher = smoother, more connected coating.");
					g_dirtySettings |= Slider("Coating blur", &s.coat.blur, 0.0f, 6.0f, "Extra softening of the coating's edges and bumps (texels).");
					g_dirtySettings |= Slider("Full layer height", &s.coat.fullHeight, 0.02f, 1.5f, "How much fluid counts as a full, milky layer. Lower = thin coverage already looks like fluid.");
					g_dirtySettings |= Slider("Coating opacity", &s.coat.opacity, 0.2f, 10.0f, "How quickly thicker fluid hides the skin underneath.");
					g_dirtySettings |= Slider("Coating relief", &s.coat.bump, 0.0f, 4.0f, "Bumps and edges from the fluid's thickness.");
					g_dirtySettings |= Slider("Coating highlights", &s.coat.specular, 0.0f, 3.0f, "Strength of the wet highlights.");
					g_dirtySettings |= Slider("Coating brightness", &s.coat.brightness, 0.25f, 4.0f, "Brightness of the fluid layer (on top of each profile's own brightness).");
					g_dirtySettings |= Slider("Impact streaks", &s.coat.streakTime, 0.0f, 0.1f, "Fast hits smear along the skin in the direction they were travelling: how many seconds of motion the streak covers. 0 = round stamps.", "%.3f s");
					g_dirtySettings |= Slider("Longest streak", &s.coat.streakMax, 0.5f, 20.0f, "Cap on how long an impact streak can be (game units).", "%.1f");
					g_dirtySettings |= ImGui::Checkbox("Coating depth (parallax)", &s.coat.parallax);
					Tooltip("The coating is treated as a real height field: thick fluid rises off the skin, hides what's behind it as the view changes, and shadows itself.");
					if (s.coat.parallax) {
						g_dirtySettings |= Slider("Height exaggeration", &s.coat.heightScale, 0.5f, 10.0f, "How much the coating's real thickness is exaggerated for depth and relief.");
						g_dirtySettings |= ImGui::SliderInt("Depth steps", &s.coat.parallaxSteps, 4, 32);
						Tooltip("Samples along the view ray. More = cleaner edges on thick blobs, slower.");
						g_dirtySettings |= Slider("Self-shadowing", &s.coat.selfShadow, 0.0f, 1.0f, "How dark thick fluid makes the skin and fluid behind it, away from the light.");
					}
					g_dirtySettings |= ImGui::Checkbox("Running fluid", &s.coat.flow);
					Tooltip("Fluid thicker than a thin clinging film runs down the body with gravity, in whatever position the character is in, leaving a wet trail.");
					if (s.coat.flow) {
						g_dirtySettings |= Slider("Run speed", &s.coat.flowSpeed, 0.5f, 30.0f, "How fast overflowing fluid runs down a vertical surface (units per second).", "%.1f");
						g_dirtySettings |= Slider("Clinging film", &s.coat.flowHold, 0.05f, 1.5f, "How much fluid clings in place, as a fraction of a full layer. Only what's above this runs. Lower = runs sooner, thinner drips.");
					}
					g_dirtySettings |= Slider("Coating fade time", &s.coat.fadeTime, 2.0f, 600.0f, "How long fluid on skin lasts before it has mostly soaked in / dried (seconds to fade to about a third).", "%.0f s");
					g_dirtySettings |= Slider("Wet trace time", &s.coat.wetTime, 1.0f, 120.0f, "How long skin stays wet where fluid has been.", "%.0f s");
					g_dirtySettings |= Slider("Wet darkening", &s.coat.wetDarken, 0.0f, 0.8f, "How much wet skin darkens.");
					g_dirtySettings |= Slider("Wet gloss", &s.coat.wetGloss, 0.0f, 1.0f, "How sharp and glossy the wet highlight is.");
					g_dirtySettings |= Slider("Coating lift", &s.coat.offset, 0.0f, 0.5f, "How far the coating sits above the skin. Raise if it flickers into the skin.", "%.2f");
					g_dirtySettings |= Slider("Coating depth slack", &s.coat.depthSlack, 0.25f, 8.0f, "Slack when hiding the coating behind things in front of the skin.");
				}
				g_dirtySettings |= ImGui::Checkbox("Flat discs on characters", &s.flattenActorFilm);
				Tooltip("On: fluid on characters is drawn as flat discs hugging the skin. Off: 3D blobs shaped by their neighbours, like puddles on the world.");
				g_dirtySettings |= ImGui::Checkbox("Flat discs on the world too", &s.flattenWorldFilm);
				Tooltip("Off: puddles and fluid on the world are 3D, shaped by their neighbours. On: drawn as flat discs like the coating on actors.");
				g_dirtySettings |= Slider("Shape steadiness", &s.shapeSmoothing, 0.05f, 1.0f, "Weight of this frame's shape vs last frame's. Lower = steadier shapes.");
				g_dirtySettings |= Slider("Depth bias", &s.depthBias, 0.0f, 3.0f, "Slack when hiding fluid behind scene geometry.");
				g_dirtySettings |= Slider("Film depth slack", &s.filmDepthSlack, 0.0f, 6.0f, "Extra slack for fluid lying on a surface, so the surface doesn't hide it.");

			}

			ImGui::SeparatorText("Fluid solve");
			{
				const char* solvers[] = { "FluidFX", "Classic (webbing, film, fling)" };
				g_dirtySettings |= ImGui::Combo("Solver", &s.solver, solvers, 2);
				Tooltip("Classic: the old cum-shader simulation - viscoelastic webbing, fluid film that rides bones and skin, fling, transfer and drip-off. Most of its fluid settings are per profile.");
			}
			if (s.solver == 1) {
				g_dirtySettings |= ImGui::SliderInt("Substeps", &s.substeps, 1, 6);
				Tooltip("Simulation steps per frame. More = stabler webs and film, slower.");
				g_dirtySettings |= ImGui::SliderInt("Iterations", &s.classicIterations, 1, 6);
				Tooltip("Solver passes per step. More = stiffer, slower.");
				g_dirtySettings |= Slider("Neighbour radius", &s.pbfKernelScale, 2.0f, 8.0f, "How far particles feel each other, as a multiple of particle size (classic default 4).");
				g_dirtySettings |= Slider("Capsule scale", &s.capsuleScale, 0.3f, 1.5f, "Backstop bone capsules, shrunk to sit inside the body (the skin mesh does the real collision).");
				g_dirtySettings |= ImGui::Checkbox("Depth collision for the world only", &s.depthWorldOnly);
				Tooltip("Actors collide through their skin meshes and capsules instead of the depth buffer.");
				g_dirtySettings |= Slider("Actor margin", &s.actorMargin, 0.0f, 30.0f, "Depth hits this close to an actor's capsules count as that actor.");
				g_dirtySettings |= Slider("Mesh attach distance", &s.meshAttachDistance, 0.5f, 20.0f, "Furthest from a body mesh a landing can be and still attach to it.");
				g_dirtySettings |= Slider("Emit clearance", &s.emitClearance, 0.0f, 0.5f, "Seconds new fluid ignores collisions, so it clears the emitter's own body.", "%.2f s");
				g_dirtySettings |= Slider("Surface tracking", &s.surfaceTracking, 0.0f, 1.0f, "Pull drifting film back onto visible skin.");
				g_dirtySettings |= Slider("Surface offset", &s.surfaceOffset, -1.0f, 2.0f, "Film distance off the surface, in particle radii.");
			}
			g_dirtySettings |= ImGui::Checkbox("Particles interact", &s.pbfEnabled);
			Tooltip("Position-based fluid: particles keep their volume, pull together (cohesion) and move as one mass (viscosity). Off = independent particles.");
			if (s.pbfEnabled) {
				g_dirtySettings |= ImGui::SliderInt("Solver iterations", &s.pbfIterations, 1, 6);
				Tooltip("More = stiffer, more liquid-like, slower.");
				g_dirtySettings |= Slider("Neighbour radius", &s.pbfKernelScale, 2.0f, 8.0f, "How far particles feel each other, as a multiple of particle size.");
			}

			ImGui::SeparatorText("Simulation");
			g_dirtySettings |= ImGui::SliderInt("GPU capacity", &s.capacity, 16384, 1048576);
			Tooltip("Size of the GPU particle pool. Takes effect after a restart.");
			const char* zModes[] = { "Auto", "Off", "On" };
			int zMode = s.reverseZ + 1;
			if (ImGui::Combo("Reverse-Z", &zMode, zModes, 3)) {
				s.reverseZ = zMode - 1;
				g_dirtySettings = true;
			}
			Tooltip("Bottled Shaders / some Community Shaders builds flip the depth buffer. Auto detects it from the projection.");
			g_dirtySettings |= ImGui::Checkbox("Collide with scene depth", &s.depthCollision);
			g_dirtySettings |= Slider("Collision thickness", &s.collisionThickness, 0.5f, 30.0f, "How far behind a visible surface a particle still counts as touching it.");
			g_dirtySettings |= Slider("World gravity", &s.worldGravity, 0.0f, 2000.0f, "Game units per second squared.", "%.0f");

			ImGui::SeparatorText("Actor attachment");
			g_dirtySettings |= ImGui::Checkbox("Stick to actors", &s.bodyAttach);
			Tooltip("Fluid that lands on a body is pinned to the nearest bones and follows animation and physics.");
			g_dirtySettings |= Slider("Attach reach", &s.attachReachScale, 0.25f, 3.0f, "Multiplier on how far from a bone a hit still pins to it. Raise for heavier body presets.");
			g_dirtySettings |= Slider("Actor range", &s.attachActorRange, 300.0f, 6000.0f, "Only actors this close to the camera are tracked (8 max).", "%.0f");
			ImGui::Text("Tracked actors: %u", BoneTracker::Get()->TrackedActors());
			g_dirtySettings |= ImGui::Checkbox("Stick to skin mesh", &s.meshAttach);
			Tooltip("Fluid collides with the actual body, hand, foot and face meshes and sticks to the skin itself, "
					"including the side facing away from the camera. Bone sticking is the fallback for clothing and creatures.");
			if (s.meshAttach) {
				g_dirtySettings |= Slider("Skin contact reach", &s.meshReach, 0.5f, 4.0f, "How close to the skin a particle has to get to touch it, in particle radii.");
				ImGui::TextDisabled("%s", BodyMesh::Status());
			}

			ImGui::SeparatorText("Lighting");
			g_dirtySettings |= ImGui::SliderFloat("Light dir X", &s.lightDir[0], -1.0f, 1.0f);
			g_dirtySettings |= ImGui::SliderFloat("Light dir Y", &s.lightDir[1], -1.0f, 1.0f);
			g_dirtySettings |= ImGui::SliderFloat("Light dir Z", &s.lightDir[2], -1.0f, 1.0f);
			g_dirtySettings |= Slider("Ambient", &s.ambient, 0.0f, 1.0f, "Unlit fraction of the body colour.");

			ImGui::Spacing();
			if (ImGui::Button("Clear all fluid")) {
				renderer->ClearAll();
				Emitters::Get()->StopAll();
			}
			ImGui::SameLine();
			if (ImGui::Button("Reload shaders")) {
				renderer->ReloadShaders();
			}
			Tooltip("Recompile the .hlsl files in Data/SKSE/Plugins/FluidFX/Shaders without restarting.");
			ImGui::SameLine();
			if (ImGui::Button(g_dirtySettings ? "Save settings *" : "Save settings")) {
				cfg->Save();
				g_dirtySettings = false;
			}
		}

		void __stdcall RenderProfiles()
		{
			auto cfg = Config::Get();
			std::scoped_lock l(cfg->lock);
			auto& profiles = cfg->profiles;
			if (profiles.empty()) {
				ImGui::Text("No profiles.");
				return;
			}
			g_selectedProfile = std::clamp(g_selectedProfile, 0, static_cast<int>(profiles.size()) - 1);

			if (ImGui::BeginCombo("Profile", profiles[g_selectedProfile].name.c_str())) {
				for (int i = 0; i < static_cast<int>(profiles.size()); ++i) {
					if (ImGui::Selectable(profiles[i].name.c_str(), i == g_selectedProfile)) {
						g_selectedProfile = i;
					}
				}
				ImGui::EndCombo();
			}

			auto& p = profiles[g_selectedProfile];
			bool c = false;

			ImGui::SeparatorText("Look");
			c |= ImGui::ColorEdit3("Colour", p.color.data());
			c |= Slider("Opacity", &p.opacity, 0.0f, 1.0f, "How much of the fluid's own colour shows vs. the refracted scene behind it.");
			c |= Slider("Air milkiness", &p.airMilkiness, 0.25f, 4.0f, "Milkiness multiplier while the fluid is in flight: brighter and more solid in the air, unchanged once it lands.");
			c |= Slider("Surface milkiness", &p.surfaceMilkiness, 0.25f, 4.0f, "Milkiness multiplier once the fluid has landed on a body or surface.");
			c |= Slider("Brightness", &p.brightness, 0.25f, 4.0f, "Brightness multiplier for this fluid everywhere: in the air, on the world and on characters.");
			c |= Slider("Flat disc size", &p.discSize, 0.1f, 2.0f, "Size of the flat discs this fluid is drawn as on surfaces (when flat discs are on). Lower = smaller, tighter coating.");
			c |= Slider("Brightness on characters", &p.actorBrightness, 0.25f, 4.0f, "Brightness multiplier for fluid on characters only (bodies, faces, hands).");
			c |= Slider("Air thickness", &p.airThickness, 0.25f, 4.0f, "Thickness multiplier while in flight, so thin streams of small particles stay visible.");
			c |= Slider("Refraction", &p.refraction, 0.0f, 2.0f, "How strongly the scene behind is distorted through the fluid.");
			c |= Slider("Specular", &p.specular, 0.0f, 2.0f, "Highlight and reflection strength.");
			c |= Slider("Gloss", &p.gloss, 4.0f, 512.0f, "Highlight tightness. Higher = wetter, sharper highlight.", "%.0f");

			ImGui::SeparatorText("Spray");
			c |= Slider("Particle size", &p.particleSize, 0.05f, 2.0f, "Particle radius in game units (1 unit is about 1.4 cm).");
			c |= ImGui::SliderInt("Particle count", &p.particleCount, 50, 20000);
			Tooltip("Particle budget for one whole emission event.");
			c |= Slider("Spray density", &p.sprayDensity, 50.0f, 8000.0f, "Particles emitted per second while a pulse is active.", "%.0f");
			c |= Slider("Spray tightness", &p.sprayTightness, 0.0f, 1.0f, "0 = wide cone, 1 = a straight stream.");
			c |= Slider("Stringiness", &p.stringiness, 0.0f, 1.0f, "0 = separate droplets, 1 = connected ropes / ribbons.");
			c |= Slider("String slack", &p.stringLength, 0.0f, 6.0f, "Extra slack in the links of less stringy fluids. Ropes (high stringiness) stay taut regardless.");
			c |= Slider("Speed", &p.speed, 10.0f, 800.0f, "Launch speed in game units per second.", "%.0f");

			ImGui::SeparatorText("Spurt shape");
			c |= ImGui::SliderInt("Strands", &p.strands, 1, 9);
			Tooltip("Parallel strands per pulse. 1 = a single rope; 3-7 = a ribbon bundle.");
			if (p.strands > 1) {
				c |= Slider("Ribbon width", &p.ribbonWidth, 0.2f, 8.0f, "Full width the ribbon fans out to (game units). It leaves the source as one line.");
				c |= Slider("Ribbon sheet", &p.membrane, 0.0f, 1.0f, "0 = separate strands, 1 = a continuous flat ribbon between them.");
				c |= Slider("Sheet thickness", &p.ribbonThickness, 0.05f, 1.0f, "Thickness of the ribbon sheet.");
				c |= Slider("Twist", &p.twist, 0.0f, 8.0f, "How fast the ribbon rotates as it's emitted.");
				c |= Slider("Fan delay", &p.fanDelay, 0.0f, 1.0f, "Seconds the spurt flies as one straight line before it fans out.", "%.2f s");
				c |= Slider("Fan time", &p.fanTime, 0.05f, 1.0f, "Seconds the fan-out takes to reach full width.", "%.2f s");
			}
			c |= Slider("Head glob", &p.headSize, 0.0f, 1.0f, "Dense, heavy glob leading each spurt.");
			c |= ImGui::Checkbox("Matched spacing", &p.stream.matchedSpacing);
			Tooltip("Emit the shot at the solver's own rest spacing, so it doesn't burst apart sideways the moment it leaves. Spray density is then set by the shot's speed instead.");
			if (p.stream.matchedSpacing)
				c |= Slider("Spacing", &p.stream.spacing, 0.4f, 2.0f, "Multiplier on the matched spacing. Lower = more particles, a denser and slightly fatter shot; higher = a finer line that breaks into drops sooner.");
			c |= Slider("Stream protection", &p.stream.protectTime, 0.0f, 1.0f, "Seconds a fresh shot ignores the solver's push-apart (it still holds together), so it stays a tight line. 0 = off.", "%.2f s");
			c |= Slider("Tail dribble", &p.tailDribble, 0.0f, 1.0f, "Slow tail at the end of each spurt that stretches back and snaps.");

			ImGui::SeparatorText("Webs and drips");
			c |= Slider("Web strength", &p.webStrength, 0.0f, 1.0f, "0 = no webs. Fluid that touches across two surfaces (skin on skin, a drop on a coating) links up and pulls into strands when they separate.");
			if (p.webStrength > 0.0f || p.dripRate > 0.0f) {
				c |= Slider("Web max length", &p.webMaxLength, 1.0f, 40.0f, "A strand snaps once it's stretched longer than this (game units).", "%.1f");
				c |= Slider("Web stretchiness", &p.webPlasticity, 0.0f, 2.0f, "How readily a held strand lengthens and thins instead of snapping.");
				c |= Slider("Web thickness", &p.webThickness, 0.05f, 1.0f, "Strand thickness relative to the fluid it joins.");
				c |= Slider("Web sag", &p.webSag, 0.0f, 2.0f, "How much strands hang down in the middle.");
			}
			c |= Slider("Drip rate", &p.dripRate, 0.0f, 3.0f, "How readily fluid collected on undersides lets go as a hanging drip with a bead on the end.");
			if (p.dripRate > 0.0f) {
				c |= Slider("Bead size", &p.beadSize, 0.0f, 2.0f, "How much bigger a drip's bead is than the fluid it came from.");
				c |= Slider("Bead weight", &p.beadWeight, 0.0f, 5.0f, "Extra weight of the bead: heavier beads stretch their strand faster.");
				c |= Slider("Drip stretch time", &p.dripStretch, 0.2f, 6.0f, "How fast a drip's strand lengthens (seconds). Lower = drips grow longer, faster.", "%.1f s");
				c |= Slider("Drip max life", &p.dripLife, 0.5f, 20.0f, "A drip snaps after hanging this long.", "%.1f s");
			}

			ImGui::SeparatorText("Physics");
			c |= Slider("Gravity", &p.gravity, 0.0f, 3.0f, "Multiplier on world gravity.");
			c |= Slider("Air drag", &p.drag, 0.0f, 0.5f, "Air resistance.");
			c |= Slider("Cohesion", &p.cohesion, 0.0f, 1.0f, "How strongly nearby fluid pulls together: beads, merging drops, film that joins up on skin.");
			c |= Slider("Viscosity", &p.viscosity, 0.0f, 1.0f, "Thickness: strands move together and slide slower on surfaces.");
			c |= Slider("Adhesion", &p.adhesion, 0.0f, 1.0f, "Chance a particle sticks to what it hits instead of bouncing.");
			c |= Slider("Spreadiness", &p.spreadiness, 0.0f, 1.0f, "How freely landed fluid spreads along the surface when more fluid pushes on it. Viscosity slows it too.");
			c |= Slider("Levelling", &p.leveling, 0.0f, 2.0f, "How fast piled-up fluid slumps back down and flattens into a puddle.");

			ImGui::SeparatorText("Classic solver");
			c |= Slider("String stiffness", &p.stringStiffness, 0.0f, 1.0f, "How hard webbing strings pull back.");
			c |= Slider("Surface tension", &p.surfaceTension, 0.0f, 1.0f, "Strands, necking and droplet formation.");
			c |= Slider("Stiffness", &p.stiffness, 0.0f, 1.0f, "0 = soft and squishy, 1 = rigidly incompressible.");
			c |= Slider("Film stability", &p.filmStability, 0.0f, 1.0f, "Damps solver jitter in fluid resting on surfaces.");
			c |= Slider("Fling sensitivity", &p.flingSensitivity, 0.0f, 4.0f, "How easily sudden body movement throws fluid off.");
			c |= Slider("Transfer rate", &p.transferRate, 0.0f, 4.0f, "How readily fluid moves to another body on contact.");
			c |= Slider("Drip rate##classic", &p.dripRate, 0.0f, 3.0f, "How readily fluid on the sides and undersides of a body runs off and drips. 0 = it clings forever.");
			c |= Slider("Drip load", &p.dripLoad, 0.0f, 1.0f, "How much fluid has to collect in one place before it drips. Lower = drips sooner, smaller.");
			c |= Slider("Max buildup", &p.buildup, 0.5f, 8.0f, "How high landed fluid can pile up, in particle radii.");
			c |= Slider("Absorption rate", &p.absorbRate, 0.0f, 2.0f, "How fast stuck fluid soaks in / disappears (fraction per second).");
			c |= Slider("Air lifetime", &p.airLifetime, 0.5f, 20.0f, "Seconds before airborne particles are removed.");
			ImGui::SeparatorText("Shading");
			const char* shadingModes[] = { "Realistic", "Cartoon" };
			c |= ImGui::Combo("Style", &p.shading, shadingModes, 2);
			Tooltip("Cartoon: flat stepped colour, crisp highlight, rim light and outline. Liquid surface mode only.");
			if (p.shading == 1) {
				c |= ImGui::SliderInt("Light steps", &p.toonBands, 2, 6);
				c |= Slider("Highlight size", &p.highlightSize, 0.0f, 1.0f, "Size of the crisp highlight blob. Brightness follows Specular.");
				c |= Slider("Rim light", &p.rim, 0.0f, 1.0f, "Light band around the edges of the fluid.");
				c |= Slider("Outline", &p.outline, 0.0f, 1.0f, "Dark line around the fluid's silhouette and where layers overlap.");
			}

			ImGui::SeparatorText("Liquid surface");
			c |= Slider("Smoothing", &p.smoothing, 0.0f, 4.0f, "How much nearby strands and droplets merge into one surface (game units).");
			c |= Slider("Thickness", &p.thicknessScale, 0.05f, 4.0f, "How quickly fluid turns opaque as it builds up. Low = clear streams, high = milky.");
			g_dirtyProfiles |= c;

			ImGui::Spacing();
			if (ImGui::Button(g_dirtyProfiles ? "Save profile *" : "Save profile")) {
				cfg->SaveProfile(p);
				g_dirtyProfiles = false;
			}
			ImGui::SameLine();
			ImGui::BeginDisabled(profiles.size() <= 1);
			if (ImGui::Button("Delete profile")) {
				cfg->DeleteProfile(g_selectedProfile);
				g_selectedProfile = 0;
			}
			ImGui::EndDisabled();

			ImGui::SeparatorText("New profile");
			ImGui::InputText("Name", g_newProfileName, sizeof(g_newProfileName));
			if (ImGui::Button("Create (copy of current)")) {
				std::string name = g_newProfileName;
				if (!name.empty() && cfg->FindProfile(name) < 0) {
					Profile copy = profiles[g_selectedProfile];
					copy.name = name;
					profiles.push_back(copy);
					cfg->SaveProfile(copy);
					g_selectedProfile = static_cast<int>(profiles.size()) - 1;
				}
			}
			Tooltip("New fluids (blood, urine...) start as a copy; bind them to a mod event on the Events page.");
		}

		void __stdcall RenderEvents()
		{
			auto cfg = Config::Get();
			bool fire = false;
			std::string fireEvent;
			{
				std::scoped_lock l(cfg->lock);
				ImGui::TextDisabled("Each binding maps a mod event (sent by OCum or any other mod) to a profile.");
				for (std::size_t i = 0; i < cfg->bindings.size(); ++i) {
					auto& b = cfg->bindings[i];
					ImGui::PushID(static_cast<int>(i));
					if (ImGui::CollapsingHeader(b.eventName.c_str())) {
						g_dirtySettings |= ImGui::Checkbox("Enabled", &b.enabled);
						if (ImGui::BeginCombo("Profile", b.profile.c_str())) {
							for (auto& p : cfg->profiles) {
								if (ImGui::Selectable(p.name.c_str(), p.name == b.profile)) {
									b.profile = p.name;
									g_dirtySettings = true;
								}
							}
							ImGui::EndCombo();
						}
						const char* patterns[] = { "Spurts", "Flow" };
						int pat = static_cast<int>(b.pattern);
						if (ImGui::Combo("Pattern", &pat, patterns, 2)) {
							b.pattern = static_cast<Pattern>(pat);
							g_dirtySettings = true;
						}
						if (b.pattern == Pattern::kSpurts) {
							g_dirtySettings |= ImGui::SliderInt("Pulses min", &b.pulsesMin, 1, 15);
							g_dirtySettings |= ImGui::SliderInt("Pulses max", &b.pulsesMax, 1, 15);
							g_dirtySettings |= ImGui::SliderFloat("Pulse duration", &b.pulseDuration, 0.02f, 1.5f);
							g_dirtySettings |= ImGui::SliderFloat("Gap min", &b.intervalMin, 0.0f, 2.0f);
							g_dirtySettings |= ImGui::SliderFloat("Gap max", &b.intervalMax, 0.0f, 2.0f);
							g_dirtySettings |= ImGui::SliderFloat("Intensity falloff", &b.intensityFalloff, 0.0f, 0.5f);
						} else {
							g_dirtySettings |= ImGui::SliderFloat("Flow duration", &b.flowDuration, 0.2f, 15.0f);
						}
						ImGui::SeparatorText("Emitter");
						if (!b.nodes.empty()) {
							char buf[128];
							strncpy_s(buf, b.nodes[0].c_str(), _TRUNCATE);
							if (ImGui::InputText("Node", buf, sizeof(buf))) {
								b.nodes[0] = buf;
								g_dirtySettings = true;
							}
							Tooltip("Skeleton node to emit from. Later entries in FluidFX.json are fallbacks.");
						}
						g_dirtySettings |= ImGui::SliderFloat("Dir X", &b.localDir[0], -1.0f, 1.0f);
						g_dirtySettings |= ImGui::SliderFloat("Dir Y", &b.localDir[1], -1.0f, 1.0f);
						g_dirtySettings |= ImGui::SliderFloat("Dir Z", &b.localDir[2], -1.0f, 1.0f);
						Tooltip("Emission direction in the node's local space.");
						g_dirtySettings |= ImGui::SliderFloat("Offset X", &b.localOffset[0], -10.0f, 10.0f);
						g_dirtySettings |= ImGui::SliderFloat("Offset Y", &b.localOffset[1], -10.0f, 10.0f);
						g_dirtySettings |= ImGui::SliderFloat("Offset Z", &b.localOffset[2], -10.0f, 10.0f);
						g_dirtySettings |= ImGui::Checkbox("Skip during vaginal / oral / anal", &b.skipInternalScenes);
						if (ImGui::Button("Test on player")) {
							fire = true;
							fireEvent = b.eventName;
						}
					}
					ImGui::PopID();
				}
				ImGui::Spacing();
				if (ImGui::Button(g_dirtySettings ? "Save bindings *" : "Save bindings")) {
					cfg->Save();
					g_dirtySettings = false;
				}
			}
			if (fire) {
				OCumBridge::Trigger(RE::PlayerCharacter::GetSingleton(), fireEvent, 0.5f);
			}
		}
	}

	void Register()
	{
		if (!SKSEMenuFramework::IsInstalled() || !menuFramework) {
			logger::warn("SKSE Menu Framework not found; no in-game menu");
			return;
		}
		SKSEMenuFramework::SetSection("FluidFX");
		SKSEMenuFramework::AddSectionItem("General", RenderGeneral);
		SKSEMenuFramework::AddSectionItem("Profiles", RenderProfiles);
		SKSEMenuFramework::AddSectionItem("Events", RenderEvents);
		logger::info("menu registered");
	}
}
