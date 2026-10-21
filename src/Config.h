#pragma once

// Fluid profiles (one JSON file each under Profiles/) and event bindings (FluidFX.json).
// Everything here is edited live from the menu; the renderer reads it every frame.

namespace FluidFX
{
	// How a shot leaves the source (per profile).
	struct StreamSettings
	{
		bool  matchedSpacing{ true };  // emit particles at the solver's own rest spacing (no burst apart at birth)
		float spacing{ 1.0f };         // matched spacing multiplier (lower = denser, slightly fatter shot)
		float protectTime{ 0.25f };    // seconds new airborne fluid ignores the solver's push-apart (0 = off)
	};

	struct Profile
	{
		std::string name{ "New Fluid" };

		// look
		std::array<float, 3> color{ 0.95f, 0.94f, 0.90f };
		float opacity{ 0.85f };     // 0 = invisible, 1 = fully opaque body colour
		float airMilkiness{ 1.0f }; // milkiness multiplier while in flight (brighter, more solid)
		float airThickness{ 1.0f }; // thickness multiplier while in flight (thin streams stay visible)
		float surfaceMilkiness{ 1.0f }; // milkiness multiplier once landed on a body or surface
		float actorBrightness{ 1.0f };  // brightness multiplier for fluid on characters
		float brightness{ 1.0f };       // brightness multiplier everywhere (air, world, characters)
		float discSize{ 1.0f };         // size of the flat discs fluid is drawn as on surfaces
		float refraction{ 0.35f };  // screen-space refraction strength of the scene behind
		float specular{ 0.6f };     // highlight intensity
		float gloss{ 96.0f };       // highlight tightness

		// particles
		float particleSize{ 0.35f };      // radius in game units
		int   particleCount{ 1500 };      // particle budget per emission event
		float sprayDensity{ 900.0f };     // particles per second while a pulse is active
		float sprayTightness{ 0.92f };    // 0 = wide cone, 1 = laser-straight stream
		float stringiness{ 0.6f };        // 0 = loose droplets, 1 = connected ribbons
		float stringLength{ 1.2f };       // rest distance between linked particles
		float speed{ 260.0f };            // launch speed, game units/s

		// physics
		float gravity{ 1.0f };        // multiplier on world gravity
		float drag{ 0.02f };          // air resistance
		float viscosity{ 0.5f };      // damping on linked particles / slide speed on surfaces
		float adhesion{ 0.7f };       // chance-ish of sticking vs. bouncing off surfaces
		float absorbRate{ 0.08f };    // fraction of a stuck particle absorbed per second
		float spreadiness{ 0.5f };    // how freely landed fluid spreads along the surface when pushed
		float leveling{ 0.4f };       // how fast piled-up fluid slumps back down and flattens out
		float buildup{ 3.0f };        // how high landed fluid can pile up, in particle radii

		// webs and drips
		float webStrength{ 0.6f };    // 0 = no webs; how strongly the fluid forms stretchy strings
		float webMaxLength{ 14.0f };  // a web strand snaps past this length (game units)
		float webPlasticity{ 0.3f };  // how readily a held strand lengthens (thins) instead of snapping
		float stringStiffness{ 0.5f };  // classic: how hard webbing strings pull back
		float surfaceTension{ 0.1f };   // classic: strands, necking and droplet formation
		float stiffness{ 0.3f };        // classic: 0 = soft and squishy, 1 = rigidly incompressible
		float filmStability{ 0.6f };    // classic: damps solver jitter in fluid resting on surfaces
		float flingSensitivity{ 1.0f }; // classic: how easily sudden body movement throws fluid off
		float transferRate{ 1.0f };     // classic: how readily fluid moves to another body on contact
		float dripLoad{ 0.3f };         // classic: how much fluid must collect before it drips off
		float webThickness{ 0.35f };  // strand thickness relative to the particles it joins
		float webSag{ 0.5f };         // how much strands sag in the middle
		float dripRate{ 1.0f };       // how readily collected fluid on undersides lets go as hanging drips
		float beadSize{ 0.6f };       // a drip's bead is this much bigger than the fluid it came from
		float dripStretch{ 1.5f };    // a drip's strand lengthens on this timer (seconds to grow by e)
		float dripLife{ 6.0f };       // a drip snaps after hanging this long (seconds)
		float beadWeight{ 1.5f };     // extra weight of a drip's bead (pulls its strand down)
		float airLifetime{ 6.0f };    // seconds before an airborne particle is culled

		// surface mode
		float smoothing{ 1.2f };       // how much nearby strands/droplets merge, game units
		float thicknessScale{ 1.0f };  // how quickly built-up fluid turns opaque

		// fluid solve
		float cohesion{ 0.6f };        // neighbour pull: beads, merging, film that joins up

		// spurt shape and ribbons
		int   strands{ 1 };            // parallel strands per pulse (1 = a single rope; 3-7 = a ribbon)
		float ribbonWidth{ 1.6f };     // how wide the strand bundle is at the source (game units)
		float membrane{ 0.0f };        // 0 = separate strands, 1 = a continuous flat ribbon between them
		float ribbonThickness{ 0.25f };// thickness of the ribbon sheet (game units)
		float twist{ 1.5f };           // how fast the ribbon rotates as it's emitted (radians/s)
		float fan{ 0.12f };            // (unused since fan delay/time; kept so old profile files load)
		float fanDelay{ 0.18f };       // seconds after leaving the source before the line fans out
		float fanTime{ 0.25f };        // seconds the fan-out takes to reach full ribbon width
		float headSize{ 0.5f };        // dense, heavy glob at the front of each spurt
		float tailDribble{ 0.4f };     // slow tail at the end of each spurt that stretches and snaps
		StreamSettings stream;         // spacing at the source and protection from the solver's push-apart

		// shading (liquid surface mode)
		int   shading{ 0 };            // 0 = realistic, 1 = cartoon
		int   toonBands{ 3 };          // light steps in the cartoon ramp
		float outline{ 0.5f };         // cartoon outline strength
		float highlightSize{ 0.5f };   // cartoon highlight blob size
		float rim{ 0.5f };             // cartoon rim light strength
	};

	enum class Pattern : int
	{
		kSpurts = 0,  // discrete pulses with gaps (ejaculation, squirt spurts)
		kFlow = 1     // one continuous, wavering stream (squirt flow, urination)
	};

	// Maps a mod event to how it gets emitted.
	struct Binding
	{
		std::string eventName;
		bool        enabled{ true };
		std::string profile{ "Semen" };
		std::vector<std::string> nodes;              // first node found on the actor is used
		std::array<float, 3> localDir{ 0, 1, 0 };    // emission axis in node space
		std::array<float, 3> localOffset{ 0, 0, 0 };
		Pattern pattern{ Pattern::kSpurts };
		int   pulsesMin{ 4 };
		int   pulsesMax{ 7 };
		float pulseDuration{ 0.18f };
		float intervalMin{ 0.35f };
		float intervalMax{ 0.8f };
		float intensityFalloff{ 0.12f };  // each subsequent pulse loses this much intensity
		float flowDuration{ 3.0f };
		bool  useNumArgAsIntensity{ false };
		bool  skipInternalScenes{ false };  // mirror OCum: no external shot during vaginal/anal/oral
	};

	struct TrailSettings
	{
		bool  enabled{ true };
		float time{ 0.06f };      // seconds of path drawn behind a fast drop
		float maxLength{ 6.0f };  // longest tail (units)
		float taper{ 0.25f };     // tail end radius relative to the drop
		float minSpeed{ 60.0f };  // trails start at this speed and reach full length at twice it
	};

	struct CoatSettings
	{
		bool  enabled{ true };
		int   resolution{ 512 };      // texels per body (atlas tile side)
		float spread{ 1.3f };         // footprint of one particle, relative to its radius
		float blur{ 0.5f };           // extra blur in the atlas (texels)
		float fullHeight{ 0.25f };    // coverage (units) that counts as a full layer of fluid
		float opacity{ 3.0f };        // how quickly thicker coverage turns opaque
		float bump{ 1.0f };           // relief from the coverage
		float specular{ 1.0f };
		float brightness{ 1.0f };
		float wetTime{ 20.0f };       // seconds the wet trace takes to fade (to ~1/3)
		float wetDarken{ 0.25f };     // how much wet skin darkens
		float wetGloss{ 0.85f };      // smoothness of the wet highlight
		float offset{ 0.05f };        // the layer sits this far above the skin (units)
		float depthSlack{ 2.0f };     // occlusion slack against the scene (units)
		float fadeTime{ 60.0f };      // seconds for the coating to fade to ~1/3 (absorbed / dried)
		float streakTime{ 0.02f };    // a fast hit smears along its path: seconds of motion (0 = round stamps)
		float streakMax{ 6.0f };      // longest impact streak (units)
		bool  parallax{ true };       // the coating has real height: parallax, occlusion, self-shadow
		float heightScale{ 3.0f };    // exaggerates the coating's height for parallax and relief
		int   parallaxSteps{ 12 };
		float selfShadow{ 0.6f };
		bool  flow{ true };           // fluid above the held film runs down the body (drips, wet trails)
		float flowSpeed{ 6.0f };      // units per second down a vertical surface, at full overflow
		float flowHold{ 0.35f };      // fraction of a full layer that clings instead of running
	};

	struct Settings
	{
		bool  enabled{ true };
		int   capacity{ 262144 };  // GPU particle pool size (restart to apply)
		int   reverseZ{ -1 };      // -1 auto-detect, 0 off, 1 on
		float collisionThickness{ 6.0f };
		bool  depthCollision{ true };
		float worldGravity{ 980.0f * 0.7f };
		std::array<float, 3> lightDir{ 0.3f, 0.4f, 0.85f };
		float ambient{ 0.55f };
		bool  bodyAttach{ true };            // stuck particles ride the nearest actor bones
		float attachReachScale{ 1.0f };      // multiplier on each bone's attach reach
		float attachActorRange{ 2500.0f };   // actors farther than this from the camera aren't tracked
		bool  meshAttach{ true };            // collide with and stick to the actual skin meshes (bones are the fallback)
		float meshReach{ 1.5f };             // how close to a skin triangle counts as touching, in particle radii
		int   renderMode{ 1 };               // 0 = particles, 1 = liquid surface (tubes + smoothing)
		int   renderStage{ 0 };              // 0 = before anti-aliasing (TAA/DLSS/FSR resolve it), 1 = before tonemap
		bool  specularAA{ true };            // widen highlights on tiny drops (less needed before TAA)
		bool  drawUnjittered{ true };        // draw with the un-jittered camera (we render after TAA)
		int   cameraSource{ 0 };             // 0 = main camera's cached state (consistent), 1 = live renderer state
		float surfaceSmoothing{ 1.0f };      // global multiplier on profile smoothing
		int   maxBlurRadius{ 16 };           // pixels, caps smoothing cost up close

		// screen-space surface (ported from the old cum-shader renderer)
		float renderRadiusScale{ 1.6f };   // drawn particle size relative to the simulated radius
		bool  ropeTubes{ false };          // draw strands as straight tubes between particles (off = old stretched particles)
		int   smoothIterations{ 2 };       // a-trous rounds (each = 5 scales, 1..16 px)
		float edgeDepth{ 2.0f };           // depth gap (units) the smoothing won't cross
		float strandRoundness{ 0.7f };     // thin fluid gets less smoothing so strands stay round
		int   curvatureIterations{ 12 };   // curvature-flow passes after the a-trous smoothing (0 = off)
		float curvatureStrength{ 1.0f };   // curvature-flow step size
		float edgeSoftness{ 0.6f };        // silhouettes fade out with thickness (0 = hard edge)
		int   normalRadius{ 2 };           // px radius of the surface fit for normals (0 = old 2-tap)
		float thicknessSmoothing{ 1.5f };  // thickness smoothing relative to the surface's
		float temporalBlend{ 0.7f };       // weight of last frame's fluid surface (0 = off)
		float stretchAmount{ 1.0f };       // 0 = round particles, 1 = fully shaped by neighbours
		float maxStretch{ 4.0f };          // longest : shortest axis cap
		float motionStretch{ 1.0f };       // airborne drops stretched along their path
		float filmSpread{ 2.0f };          // fluid on actors drawn as flat discs this much wider (0 = off)
		bool  flattenWorldFilm{ false };   // also draw fluid on the world as flat discs (off = 3D puddles)
		bool  flattenActorFilm{ true };    // draw fluid on characters as flat discs (off = 3D like the world)
		CoatSettings coat;
		TrailSettings trail;  // tails behind fast drops that aren't part of a strand  // fluid on characters drawn as a layer on the skin (FluidCoat.hlsl)
		float shapeSmoothing{ 0.6f };      // weight of this frame's particle shape (lower = steadier)
		int   depthStabilize{ 2 };         // px: nearest-depth filter over scene depth (fills dithered actors)
		float depthBias{ 0.5f };           // slack when testing fluid against scene depth (units)
		float filmDepthSlack{ 2.0f };      // extra slack for fluid lying on a surface

		// particle fluid solve (position-based fluids)
		int   solver{ 1 };            // 0 = FluidFX solver, 1 = classic (old cum-shader: webbing, film, fling)
		int   substeps{ 3 };          // classic: simulation steps per frame
		int   classicIterations{ 3 }; // classic: solver iterations per step
		float capsuleScale{ 0.7f };   // classic: backstop bone capsules, shrunk to sit inside the body
		bool  depthWorldOnly{ true }; // classic: depth collision for the world only; actors use their meshes
		float actorMargin{ 8.0f };    // classic: depth hits this close to an actor's capsules count as that actor
		float meshAttachDistance{ 6.0f }; // classic: furthest from a body mesh a landing can be and still attach
		float emitClearance{ 0.06f }; // classic: seconds new fluid ignores collisions (clears the emitter's body)
		float surfaceTracking{ 0.6f };// classic: pull drifting film back onto visible skin
		float surfaceOffset{ 0.0f };  // classic: film distance off the surface, in particle radii
		bool  pbfEnabled{ true };     // particles interact: incompressibility, cohesion, viscosity
		int   pbfIterations{ 2 };     // density solver passes per frame
		float pbfKernelScale{ 4.0f }; // neighbour radius as a multiple of particle size

	};

	class Config
	{
	public:
		static Config* Get()
		{
			static Config singleton;
			return &singleton;
		}

		void Load();
		void Save();
		void SaveProfile(const Profile& a_profile);
		void DeleteProfile(std::size_t a_index);

		[[nodiscard]] int FindProfile(std::string_view a_name) const;
		[[nodiscard]] const Binding* FindBinding(std::string_view a_eventName) const;

		std::recursive_mutex  lock;
		Settings              settings;
		std::vector<Profile>  profiles;
		std::vector<Binding>  bindings;

		static std::filesystem::path Root();

	private:
		void AddDefaults();
	};
}
