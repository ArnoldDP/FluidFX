#pragma once

// GPU particle fluid: a ring-allocated particle pool simulated by compute shaders and drawn
// as lit, refractive capsule impostors into the HDR scene target right before tonemapping.

namespace FluidFX
{
	// Must match FluidCommon.hlsli
	struct GPUParticle
	{
		float    pos[3];
		float    age;
		float    vel[3];
		float    life;
		float    normal[3];
		float    wet;
		uint32_t profile;
		uint32_t parent;
		uint32_t serial;
		uint32_t parentSerial;
		float    radius;
		uint32_t flags;
		uint32_t attachBones;  // bone0 | bone1 << 16 (indices into the bone buffer)
		float    attachWeight; // weight of bone0
		float    local0[3];    // position in bone0 space
		uint32_t attachGen;    // generation0 | generation1 << 16
		float    local1[3];    // position in bone1 space
		float    rest;         // rope rest length to the parent (its spawn spacing)
	};
	static_assert(sizeof(GPUParticle) == 112);

	// One new particle; the emit shader copies it into pool[slot].
	struct GPUSpawn
	{
		float    pos[3];
		uint32_t slot;
		float    vel[3];
		uint32_t profile;
		uint32_t parent;
		uint32_t serial;
		uint32_t parentSerial;
		float    radius;
		float    rest;
		float    side[3];      // ribbon: direction to the neighbouring strand
		uint32_t sideSlot;     // ribbon: neighbouring strand's particle born with this one
		uint32_t sideSerial;   // 0 = no neighbour
		float    sideRest;     // ribbon: spacing to it at birth (a hair: it leaves as one line)
		float    sideMax;      // ribbon: spacing once fully fanned out
		float    fanOffset;    // ribbon: where this strand ends up across the ribbon (signed, units)
		float    pad[3];
	};
	static_assert(sizeof(GPUSpawn) == 96);

	struct GPUProfile
	{
		float color[3];
		float opacity;
		float refraction;
		float specular;
		float gloss;
		float absorbRate;
		float stringiness;
		float stringLength;
		float gravity;
		float drag;
		float viscosity;
		float adhesion;
		float airLifetime;
		float smoothing;
		float thicknessScale;
		float cohesion;
		float toon;
		float toonBands;
		float outline;
		float highlightSize;
		float rim;
		float pad;
		float membrane;
		float ribbonThickness;
		float fanDelay;
		float fanTime;
		float airMilkiness;
		float airThickness;
		float surfaceMilkiness;
		float spreadiness;
		float leveling;
		float buildup;
		float pad4[2];
		float webStrength;
		float webMaxLength;
		float webPlasticity;
		float webThickness;
		float webSag;
		float dripRate;
		float beadSize;
		float actorBrightness;
		float dripStretch;
		float dripLife;
		float beadWeight;
		float brightness;
		float stringStiffness;
		float surfaceTension;
		float stiffness;
		float filmStability;
		float flingSensitivity;
		float transferRate;
		float dripLoad;
		float discSize;
		float streamProtect;  // seconds new airborne fluid skips the density push-apart
		float pad9[3];
	};
	static_assert(sizeof(GPUProfile) == 240);
	static_assert(sizeof(GPUProfile) % 16 == 0);

	struct Settings;

	enum class RenderStage
	{
		kBeforeTAA,      // Main_PostProcessing: before vanilla TAA and Community Shaders' upscalers
		kBeforeTonemap   // HDR tonemap pass: after anti-aliasing
	};

	class FluidRenderer
	{
	public:
		static FluidRenderer* Get()
		{
			static FluidRenderer singleton;
			return &singleton;
		}

		// Called from the tonemap hook with the HDR render target about to be tonemapped.
		void Render(uint32_t a_hdrTarget, RenderStage a_stage);

		// Ring allocation of particle slots. Returns the first slot; slots wrap at capacity.
		uint32_t AllocSlots(uint32_t a_count);
		uint32_t Capacity() const { return capacity; }
		void     QueueSpawns(std::vector<GPUSpawn>&& a_spawns, float a_maxLife);

		void ClearAll() { clearRequested = true; }
		bool Ready() const { return initialized; }
		std::string LastError() const { return lastError; }
		uint32_t ApproxAlive() const { return approxAlive; }
		bool ReverseZDetected() const { return reverseZDetected; }
		void ReloadShaders() { reloadShaders = true; }

	private:
		bool Init();
		bool CompileShaders();
		bool EnsureSceneCopy(ID3D11Texture2D* a_src);
		bool EnsureSurfaceTargets(UINT a_width, UINT a_height);
		// coating: fluid on characters painted onto the skin (FluidCoat.hlsl). Returns true if drawn.
		// once per frame after the solve: fade, deposit what hit skin, remove everything that hit anything
		void UpdateCoat(const Settings& a_settings, float a_dt);
		bool RenderCoat(ID3D11RenderTargetView* a_target, ID3D11RenderTargetView* a_motionVectors, const Settings& a_settings,
			ID3D11ShaderResourceView* a_sceneDepth, float a_resX, float a_resY);
		bool EnsureCoat(UINT a_tileRes);
		void WriteCoatCB(const Settings& a_settings, float a_resX, float a_resY, uint32_t a_blurAxis);
		struct Coat
		{
			static constexpr UINT kTiles = 4;  // 4 x 4 bodies
			bool     shadersOk{ false };
			bool     active{ false };          // drawn this frame (particles on skin are then skipped)
			bool     prevValid{ false };
			bool     clearWet{ true };
			UINT     tileRes{ 0 };
			UINT     prevCapacity{ 0 };
			// a/b: the persistent coverage; Out: blurred copy that is drawn; Tmp: blur scratch
			ComPtr<ID3D11Texture2D>           aTex, bTex, aTmp, bTmp, aOut, bOut, wetTex, gravTex;
			ComPtr<ID3D11RenderTargetView>    aRTV, bRTV, gravRTV;
			ComPtr<ID3D11ShaderResourceView>  aSRV, bSRV, aTmpSRV, bTmpSRV, aOutSRV, bOutSRV, wetSRV, gravSRV;
			ComPtr<ID3D11UnorderedAccessView> aUAV, bUAV, aTmpUAV, bTmpUAV, aOutUAV, bOutUAV, wetUAV, gravUAV;
			ID3D11ShaderResourceView*         drawA{ nullptr };  // what the coating pass reads this frame
			ID3D11ShaderResourceView*         drawB{ nullptr };
			bool                              updated{ false };  // UpdateCoat ran this frame
			ComPtr<ID3D11Buffer>              uv, bodies, prev, normals, cb;
			ComPtr<ID3D11ShaderResourceView>  uvSRV, bodiesSRV, prevSRV, normalsSRV;
			ComPtr<ID3D11UnorderedAccessView> normalsUAV;
			ComPtr<ID3D11VertexShader>        vsDeposit, vsCoat, vsFade, vsGrav;
			ComPtr<ID3D11PixelShader>         psDeposit, psCoat, psFade, psGrav;
			ComPtr<ID3D11ComputeShader>       csBlur, csWet, csNormals, csKill, csFlow;
			ComPtr<ID3D11BlendState>          addBlend, coatBlend, coatBlendMV, fadeBlend;
			UINT                              normalsCapacity{ 0 };
		} coat;

		void RenderSurface(ID3D11RenderTargetView* a_target, uint32_t a_count, const Settings& a_settings, ID3D11ShaderResourceView* a_sceneDepth,
			ID3D11RenderTargetView* a_motionVectors);

		// liquid-surface mode: tubes into fluid depth/thickness/material, smoothed, composited
		struct Surface
		{
			bool ready{ false };
			UINT width{ 0 }, height{ 0 };
			ComPtr<ID3D11Texture2D>           depthTex, thickTex, matATex, matBTex, weightTex, matCTex, velTex, tmpTex, smoothTex;
			ComPtr<ID3D11RenderTargetView>    depthRTV, thickRTV, matARTV, matBRTV, weightRTV, matCRTV, velRTV;
			ComPtr<ID3D11ShaderResourceView>  depthSRV, thickSRV, matASRV, matBSRV, weightSRV, matCSRV, velSRV, tmpSRV, smoothSRV;
			ComPtr<ID3D11BlendState>          compositeMVBlend;  // colour blended + motion vectors replaced
			ComPtr<ID3D11UnorderedAccessView> tmpUAV, smoothUAV;
			ComPtr<ID3D11VertexShader>        vsSurface, vsFullscreen, vsBond, vsTrail;
			ComPtr<ID3D11PixelShader>         psSurface, psComposite;
			ComPtr<ID3D11ComputeShader>       csAtrous, csTemporal, csMinH, csMinV, csCurvature;
			// stabilised scene depth, temporal history and its resolve target
			ComPtr<ID3D11Texture2D>           stabTex, stabTmpTex, resolvedTex, histTex;
			ComPtr<ID3D11ShaderResourceView>  stabSRV, stabTmpSRV, resolvedSRV, histSRV;
			ComPtr<ID3D11UnorderedAccessView> stabUAV, stabTmpUAV, resolvedUAV;
			ComPtr<ID3D11Buffer>              temporalCB;
			bool                              histValid{ false };
			ComPtr<ID3D11BlendState>          mrtBlend, compositeBlend;
			ComPtr<ID3D11DepthStencilState>   noDepth;
			ComPtr<ID3D11Buffer>              blurCB;
			bool                              shadersOk{ false };
		} surface;

	private:
		void UpdateLiveRange(float a_now);

		ID3D11Device*        device{ nullptr };
		ID3D11DeviceContext* context{ nullptr };

		bool        initialized{ false };
		bool        failed{ false };
		bool        reloadShaders{ false };
		std::atomic<bool> clearRequested{ false };
		std::string lastError;

		uint32_t capacity{ 0 };
		uint32_t head{ 0 };  // next slot to allocate
		uint32_t serialCounter{ 1 };

		// CPU knowledge of where live particles may be: chunks of (start, count, deathTime)
		struct Chunk
		{
			uint32_t start;
			uint32_t count;
			float    deathTime;
		};
		std::vector<Chunk> chunks;
		uint32_t           approxAlive{ 0 };

		std::mutex            spawnLock;
		std::vector<GPUSpawn> pendingSpawns;

		ComPtr<ID3D11Buffer>              particleBuffer;
		ComPtr<ID3D11UnorderedAccessView> particleUAV;
		ComPtr<ID3D11ShaderResourceView>  particleSRV;

		ComPtr<ID3D11Buffer>             spawnBuffer;
		ComPtr<ID3D11ShaderResourceView> spawnSRV;
		uint32_t                         spawnCapacity{ 16384 };

		ComPtr<ID3D11Buffer>             profileBuffer;
		ComPtr<ID3D11ShaderResourceView> profileSRV;
		static constexpr uint32_t        kMaxProfiles = 64;

		ComPtr<ID3D11Buffer>             boneBuffer;
		ComPtr<ID3D11ShaderResourceView> boneSRV;

		// skinned actor meshes (BodyMesh) + their per-frame triangle hash
		struct Meshes
		{
			static constexpr UINT kHashSize = 1u << 16;
			bool     shadersOk{ false };
			bool     active{ false };
			uint64_t generation{ 0 };
			UINT     vertCapacity{ 0 }, triCount{ 0 }, vertCount{ 0 };
			ComPtr<ID3D11Buffer>              skinned, tris, adjStart, adjList, triHead, triNext, cb;
			ComPtr<ID3D11ShaderResourceView>  skinnedSRV, trisSRV, adjStartSRV, adjListSRV, triHeadSRV, triNextSRV;
			ComPtr<ID3D11UnorderedAccessView> triHeadUAV, triNextUAV;
			ComPtr<ID3D11ComputeShader>       csTriClear, csTriBin;
		} meshes;
		void UpdateMeshes(const Settings& a_settings);

		ComPtr<ID3D11Buffer> frameCB;

		ComPtr<ID3D11ComputeShader> csClear;
		ComPtr<ID3D11ComputeShader> csEmit;
		// position-based fluid solve (see FluidSim.hlsl)
		struct Pbf
		{
			static constexpr UINT kHashSize = 1u << 18;
			ComPtr<ID3D11Buffer>              pred, lambda, scratch, head, next, splats, shapeHist, bonds, cb;
			ComPtr<ID3D11UnorderedAccessView> predUAV, lambdaUAV, scratchUAV, headUAV, nextUAV, splatsUAV, shapeHistUAV, bondsUAV;
			ComPtr<ID3D11ShaderResourceView>  splatsSRV, bondsSRV;
			ComPtr<ID3D11ComputeShader>       csPredict, csHashClear, csHashBuild, csLambda, csDelta, csApply, csVelocity, csFinalize, csAniso, csBondUpdate;
		} pbf;
		void WritePbfConstants(const Settings& a_settings);

		// classic solver (FluidClassic.hlsl): its own particle buffer, exported into `particleBuffer`
		struct Classic
		{
			static constexpr int kKernels = 15;
			bool     ok{ false };
			bool     active{ false };      // this frame
			bool     needsClear{ true };
			float    activeUntil{ -1.0f }; // simTime until which the whole pool is simulated
			uint32_t seed{ 1 };
			int      colliderCount{ 0 };
			uint64_t meshGeneration{ 0 };
			float    camRight[3]{}, camUp[3]{}, camFwd[3]{}, eye[3]{};
			ComPtr<ID3D11Buffer>              particles, springs, colliders, bodies, cb;
			ComPtr<ID3D11UnorderedAccessView> particlesUAV, springsUAV;
			ComPtr<ID3D11ShaderResourceView>  collidersSRV, bodiesSRV;
			ComPtr<ID3D11ComputeShader>       cs[kKernels];
		} classic;
		void RunClassic(const Settings& a_settings, float a_dt, uint32_t a_spawnCount, ID3D11ShaderResourceView* a_depth);
		ComPtr<ID3D11VertexShader>  vsDraw;
		ComPtr<ID3D11PixelShader>   psDraw;

		ComPtr<ID3D11BlendState>        blendState;
		ComPtr<ID3D11DepthStencilState> depthState;
		ComPtr<ID3D11RasterizerState>   rasterState;
		ComPtr<ID3D11SamplerState>      linearSampler;
		ComPtr<ID3D11SamplerState>      pointSampler;

		ComPtr<ID3D11Texture2D>          sceneCopy;
		ComPtr<ID3D11ShaderResourceView> sceneCopySRV;
		D3D11_TEXTURE2D_DESC             sceneCopyDesc{};

		float simTime{ 0.0f };
		float coatUntil{ -1.0f };  // keep drawing until the coating has faded, even with no particles left

		// this frame's / last frame's drawing camera, for temporal reprojection
		Matrix   curDrawVP, prevDrawVP;
		Vector3  curEye, prevEye, curFwd, prevFwd;
		uint32_t lastSurfaceFrame{ 0xFFFFFFFE };
		float    curResX{ 1.0f }, curResY{ 1.0f };  // rendered fraction of the targets this frame
		float    prevResX{ 1.0f }, prevResY{ 1.0f };
		bool  reverseZDetected{ false };
		bool  reverseZLatched{ false };
		int   reverseZDisagree{ 0 };

		uint32_t              lastFrame{ 0xFFFFFFFF };
		std::vector<uint32_t> drawnTargets;

		RE::BSGraphics::ViewData lastGoodCam{};
		RE::NiPoint3             lastGoodEye{};
		bool                     hasGoodCam{ false };
		int                      camMismatchRun{ 0 };

		struct Diagnostics
		{
			uint32_t frames{ 0 };
			uint32_t extraCalls{ 0 };
			uint32_t extraTargets{ 0 };
			uint32_t targetChanges{ 0 };
			uint32_t lastTarget{ 0xFFFFFFFF };
			uint32_t cameraRejects{ 0 };
			uint32_t reverseZFlips{ 0 };
			float    maxEyeDelta{ 0.0f };
			uint32_t matrixMismatch{ 0 };
			uint32_t cacheMisses{ 0 };
		} diag;
	};
}
