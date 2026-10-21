#include "FluidRenderer.h"

#include "BodyMesh.h"
#include "BoneTracker.h"
#include "Colliders.h"
#include "Config.h"
#include "Emitters.h"

namespace FluidFX
{
	namespace
	{
		enum ClassicKernel
		{
			kCClear, kCSpawn, kCPredict, kCGridClear, kCGridBuild, kCSpringUpdate, kCLambda, kCDelta, kCApply,
			kCSpringSolve, kCVelocity, kCMeshResolve, kCViscosity, kCApplyVelocity, kCExport
		};
		constexpr const char* kClassicEntries[] = { "CSClear", "CSSpawn", "CSPredict", "CSGridClear", "CSGridBuild",
			"CSSpringUpdate", "CSLambda", "CSDelta", "CSApply", "CSSpringSolve", "CSVelocity", "CSMeshResolve",
			"CSViscosity", "CSApplyVelocity", "CSExport" };
		constexpr UINT kClassicStride = 96;  // CParticle

		struct ClassicCB
		{
			float    step[4], kernel[4], pbf[4], pbf2[4];
			uint32_t counts[4];
			float    life[4], camPos[4], camRight[4], camUp[4], camFwd[4], limits[4], depth[4], depth2[4],
				film[4], aniso[4], spring[4], motion[4], stable[4], mesh[4], mesh2[4];
			uint32_t mesh3[4];
			float    jitter[4];
		};
		static_assert(sizeof(ClassicCB) == 22 * 16);
	}

	namespace
	{
		struct FrameCB
		{
			Matrix   viewProj;
			Matrix   invViewProj;
			float    eyePos[3];
			float    deltaTime;
			float    viewForward[3];
			float    time;
			float    screen[4];
			float    lightDir[3];
			float    ambient;
			uint32_t spawnCount;
			uint32_t rangeStart;
			uint32_t rangeCount;
			uint32_t capacity;
			float    gravity;
			float    collisionThickness;
			uint32_t reverseZ;
			uint32_t depthCollision;
			uint32_t bodyAttach;
			float    attachReach;
			float    framePad[2];
			Matrix   drawViewProj;
			Matrix   invDrawViewProj;
			Matrix   curUnjittered;   // motion vectors use the game's un-jittered matrices
			Matrix   prevUnjittered;
		};

		struct DrawCB
		{
			float viewRight[3];
			float projScaleY;
			float viewUp[3];
			float minPixelRadius;
			float depthBias;
			float filmSlack;
			float specularAA;
			float ropeTubes;
			float resScale[2];
			float coatActive;  // fluid on skin is drawn by the coating, not as particles
			float pad2;
			float trail[4];    // seconds of path (0 = off), max length, taper, min speed
		};

		// Everything this renderer touches on the immediate context, saved and put back afterwards.
		struct StateBackup
		{
			ID3D11RenderTargetView*    rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ID3D11DepthStencilView*    dsv{};
			ID3D11BlendState*          blend{};
			float                      blendFactor[4]{};
			UINT                       sampleMask{};
			ID3D11DepthStencilState*   depth{};
			UINT                       stencilRef{};
			ID3D11RasterizerState*     raster{};
			D3D11_VIEWPORT             viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			UINT                       numViewports{ D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE };
			ID3D11VertexShader*        vs{};
			ID3D11PixelShader*         ps{};
			ID3D11GeometryShader*      gs{};
			ID3D11HullShader*          hs{};
			ID3D11DomainShader*        ds{};
			ID3D11ComputeShader*       cs{};
			ID3D11InputLayout*         layout{};
			D3D11_PRIMITIVE_TOPOLOGY   topology{};
			ID3D11Buffer*              vsCB[4]{};
			ID3D11Buffer*              psCB[4]{};
			ID3D11Buffer*              csCB[6]{};
			ID3D11ShaderResourceView*  vsSRV[16]{};
			ID3D11ShaderResourceView*  psSRV[16]{};
			ID3D11ShaderResourceView*  csSRV[16]{};
			ID3D11UnorderedAccessView* csUAV[8]{};
			ID3D11SamplerState*        psSampler[1]{};

			void Save(ID3D11DeviceContext* c)
			{
				c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
				c->OMGetBlendState(&blend, blendFactor, &sampleMask);
				c->OMGetDepthStencilState(&depth, &stencilRef);
				c->RSGetState(&raster);
				c->RSGetViewports(&numViewports, viewports);
				c->VSGetShader(&vs, nullptr, nullptr);
				c->PSGetShader(&ps, nullptr, nullptr);
				c->GSGetShader(&gs, nullptr, nullptr);
				c->HSGetShader(&hs, nullptr, nullptr);
				c->DSGetShader(&ds, nullptr, nullptr);
				c->CSGetShader(&cs, nullptr, nullptr);
				c->IAGetInputLayout(&layout);
				c->IAGetPrimitiveTopology(&topology);
				c->VSGetConstantBuffers(0, 4, vsCB);
				c->PSGetConstantBuffers(0, 4, psCB);
				c->CSGetConstantBuffers(0, 6, csCB);
				c->VSGetShaderResources(0, 16, vsSRV);
				c->PSGetShaderResources(0, 16, psSRV);
				c->CSGetShaderResources(0, 16, csSRV);
				c->CSGetUnorderedAccessViews(0, 8, csUAV);
				c->PSGetSamplers(0, 1, psSampler);
			}

			template <class T>
			static void Release(T*& p)
			{
				if (p) {
					p->Release();
					p = nullptr;
				}
			}

			void Restore(ID3D11DeviceContext* c)
			{
				c->CSSetUnorderedAccessViews(0, 8, csUAV, nullptr);
				c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
				c->OMSetBlendState(blend, blendFactor, sampleMask);
				c->OMSetDepthStencilState(depth, stencilRef);
				c->RSSetState(raster);
				c->RSSetViewports(numViewports, viewports);
				c->VSSetShader(vs, nullptr, 0);
				c->PSSetShader(ps, nullptr, 0);
				c->GSSetShader(gs, nullptr, 0);
				c->HSSetShader(hs, nullptr, 0);
				c->DSSetShader(ds, nullptr, 0);
				c->CSSetShader(cs, nullptr, 0);
				c->IASetInputLayout(layout);
				c->IASetPrimitiveTopology(topology);
				c->VSSetConstantBuffers(0, 4, vsCB);
				c->PSSetConstantBuffers(0, 4, psCB);
				c->CSSetConstantBuffers(0, 6, csCB);
				c->VSSetShaderResources(0, 16, vsSRV);
				c->PSSetShaderResources(0, 16, psSRV);
				c->CSSetShaderResources(0, 16, csSRV);
				c->PSSetSamplers(0, 1, psSampler);

				for (auto& p : rtvs) Release(p);
				Release(dsv);
				Release(blend);
				Release(depth);
				Release(raster);
				Release(vs);
				Release(ps);
				Release(gs);
				Release(hs);
				Release(ds);
				Release(cs);
				Release(layout);
				for (auto& p : vsCB) Release(p);
				for (auto& p : psCB) Release(p);
				for (auto& p : csCB) Release(p);
				for (auto& p : vsSRV) Release(p);
				for (auto& p : psSRV) Release(p);
				for (auto& p : csSRV) Release(p);
				for (auto& p : csUAV) Release(p);
				for (auto& p : psSampler) Release(p);
			}
		};

		ComPtr<ID3D11Buffer> g_drawCB;
		ComPtr<ID3D11Texture2D>        g_particleDepth;
		ComPtr<ID3D11DepthStencilView> g_particleDSV;
		UINT g_depthW = 0, g_depthH = 0;

		std::wstring ShaderPath(const wchar_t* a_file)
		{
			return (std::filesystem::path(L"Data/SKSE/Plugins/FluidFX/Shaders") / a_file).wstring();
		}

		ComPtr<ID3DBlob> Compile(const wchar_t* a_file, const char* a_entry, const char* a_target, std::string& a_err,
			const D3D_SHADER_MACRO* a_defines = nullptr)
		{
			ComPtr<ID3DBlob> code, errors;
			UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS;
			HRESULT hr = D3DCompileFromFile(ShaderPath(a_file).c_str(), a_defines, D3D_COMPILE_STANDARD_FILE_INCLUDE,
				a_entry, a_target, flags, 0, &code, &errors);
			if (FAILED(hr)) {
				a_err = std::format("{}:{} failed (0x{:08X}) {}", std::filesystem::path(a_file).string(), a_entry,
					static_cast<uint32_t>(hr), errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
				logger::error("{}", a_err);
				return nullptr;
			}
			return code;
		}
	}

	bool FluidRenderer::CompileShaders()
	{
		std::string err;
		{
			auto tc = Compile(L"FluidMesh.hlsl", "CSTriClear", "cs_5_0", err);
			auto tb = Compile(L"FluidMesh.hlsl", "CSTriBin", "cs_5_0", err);
			meshes.shadersOk = tc && tb &&
				SUCCEEDED(device->CreateComputeShader(tc->GetBufferPointer(), tc->GetBufferSize(), nullptr, meshes.csTriClear.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreateComputeShader(tb->GetBufferPointer(), tb->GetBufferSize(), nullptr, meshes.csTriBin.ReleaseAndGetAddressOf()));
		}
		auto clear = Compile(L"FluidSim.hlsl", "CSClear", "cs_5_0", err);
		auto emit = Compile(L"FluidSim.hlsl", "CSEmit", "cs_5_0", err);
		const char* pbfEntries[10] = { "CSPredict", "CSHashClear", "CSHashBuild", "CSLambda", "CSDelta", "CSApply", "CSVelocity", "CSFinalize", "CSAniso", "CSBondUpdate" };
		ComPtr<ID3DBlob> pbfBlobs[10];
		bool pbfOk = true;
		const D3D_SHADER_MACRO anisoDefines[] = { { "ANISO_PASS", "1" }, { nullptr, nullptr } };
		for (int i = 0; i < 10; ++i) {
			pbfBlobs[i] = Compile(L"FluidSim.hlsl", pbfEntries[i], "cs_5_0", err, i == 8 ? anisoDefines : nullptr);
			pbfOk = pbfOk && pbfBlobs[i];
		}
		auto sim = pbfOk ? pbfBlobs[0] : nullptr;
		{
			// classic solver: optional, FluidFX's own solver remains if it fails
			bool ok = true;
			for (int i = 0; i < Classic::kKernels; ++i) {
				auto blob = Compile(L"FluidClassic.hlsl", kClassicEntries[i], "cs_5_0", err);
				ok = ok && blob &&
				     SUCCEEDED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, classic.cs[i].ReleaseAndGetAddressOf()));
			}
			classic.ok = ok && classic.particles;
			if (!ok) {
				logger::error("classic solver unavailable: {}", err);
			}
		}
		auto vs = Compile(L"FluidDraw.hlsl", "VSMain", "vs_5_0", err);
		auto ps = Compile(L"FluidDraw.hlsl", "PSMain", "ps_5_0", err);
		if (!clear || !emit || !sim || !vs || !ps) {
			lastError = err;
			return false;
		}

		ComPtr<ID3D11ComputeShader> nClear, nEmit;
		ComPtr<ID3D11ComputeShader> nPbf[10];
		for (int i = 0; i < 10; ++i) {
			if (FAILED(device->CreateComputeShader(pbfBlobs[i]->GetBufferPointer(), pbfBlobs[i]->GetBufferSize(), nullptr, &nPbf[i]))) {
				lastError = std::string("shader object creation failed: ") + pbfEntries[i];
				logger::error("{}", lastError);
				return false;
			}
		}
		ComPtr<ID3D11VertexShader>  nVS;
		ComPtr<ID3D11PixelShader>   nPS;
		if (FAILED(device->CreateComputeShader(clear->GetBufferPointer(), clear->GetBufferSize(), nullptr, &nClear)) ||
			FAILED(device->CreateComputeShader(emit->GetBufferPointer(), emit->GetBufferSize(), nullptr, &nEmit)) ||
			FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &nVS)) ||
			FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &nPS))) {
			lastError = "shader object creation failed";
			logger::error("{}", lastError);
			return false;
		}
		csClear = nClear;
		csEmit = nEmit;
		pbf.csPredict = nPbf[0];
		pbf.csHashClear = nPbf[1];
		pbf.csHashBuild = nPbf[2];
		pbf.csLambda = nPbf[3];
		pbf.csDelta = nPbf[4];
		pbf.csApply = nPbf[5];
		pbf.csVelocity = nPbf[6];
		pbf.csFinalize = nPbf[7];
		pbf.csAniso = nPbf[8];
		pbf.csBondUpdate = nPbf[9];
		vsDraw = nVS;
		psDraw = nPS;
		lastError.clear();

		// surface mode is optional: if it fails we fall back to particle mode and say why
		{
			auto sVS = Compile(L"FluidSurface.hlsl", "VSSurface", "vs_5_0", err);
			auto sPS = Compile(L"FluidSurface.hlsl", "PSSurface", "ps_5_0", err);
			auto bVS = Compile(L"FluidSurface.hlsl", "VSBond", "vs_5_0", err);
			if (bVS) {
				device->CreateVertexShader(bVS->GetBufferPointer(), bVS->GetBufferSize(), nullptr, surface.vsBond.ReleaseAndGetAddressOf());
			}
			if (auto tVS = Compile(L"FluidSurface.hlsl", "VSTrail", "vs_5_0", err)) {
				device->CreateVertexShader(tVS->GetBufferPointer(), tVS->GetBufferSize(), nullptr, surface.vsTrail.ReleaseAndGetAddressOf());
			}
			auto at = Compile(L"FluidSurface.hlsl", "CSAtrous", "cs_5_0", err);
			auto tp = Compile(L"FluidSurface.hlsl", "CSTemporal", "cs_5_0", err);
			if (auto cv = Compile(L"FluidSurface.hlsl", "CSCurvature", "cs_5_0", err)) {
				device->CreateComputeShader(cv->GetBufferPointer(), cv->GetBufferSize(), nullptr, surface.csCurvature.ReleaseAndGetAddressOf());
			}
			auto mh = Compile(L"FluidSurface.hlsl", "CSMinDepthH", "cs_5_0", err);
			auto mv = Compile(L"FluidSurface.hlsl", "CSMinDepthV", "cs_5_0", err);
			auto fVS = Compile(L"FluidSurface.hlsl", "VSFullscreen", "vs_5_0", err);
			auto cPS = Compile(L"FluidSurface.hlsl", "PSComposite", "ps_5_0", err);
			surface.shadersOk = sVS && sPS && at && tp && mh && mv && fVS && cPS &&
				SUCCEEDED(device->CreateVertexShader(sVS->GetBufferPointer(), sVS->GetBufferSize(), nullptr, surface.vsSurface.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreatePixelShader(sPS->GetBufferPointer(), sPS->GetBufferSize(), nullptr, surface.psSurface.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreateComputeShader(at->GetBufferPointer(), at->GetBufferSize(), nullptr, surface.csAtrous.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreateComputeShader(tp->GetBufferPointer(), tp->GetBufferSize(), nullptr, surface.csTemporal.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreateComputeShader(mh->GetBufferPointer(), mh->GetBufferSize(), nullptr, surface.csMinH.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreateComputeShader(mv->GetBufferPointer(), mv->GetBufferSize(), nullptr, surface.csMinV.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreateVertexShader(fVS->GetBufferPointer(), fVS->GetBufferSize(), nullptr, surface.vsFullscreen.ReleaseAndGetAddressOf())) &&
				SUCCEEDED(device->CreatePixelShader(cPS->GetBufferPointer(), cPS->GetBufferSize(), nullptr, surface.psComposite.ReleaseAndGetAddressOf()));
			{
				auto dv = Compile(L"FluidCoat.hlsl", "VSDeposit", "vs_5_0", err);
				auto dp = Compile(L"FluidCoat.hlsl", "PSDeposit", "ps_5_0", err);
				auto cv = Compile(L"FluidCoat.hlsl", "VSCoat", "vs_5_0", err);
				auto cp = Compile(L"FluidCoat.hlsl", "PSCoat", "ps_5_0", err);
				auto cb = Compile(L"FluidCoat.hlsl", "CSBlur", "cs_5_0", err);
				auto cw = Compile(L"FluidCoat.hlsl", "CSWet", "cs_5_0", err);
				auto cn = Compile(L"FluidCoat.hlsl", "CSNormals", "cs_5_0", err);
				auto fv = Compile(L"FluidCoat.hlsl", "VSFade", "vs_5_0", err);
				auto fp = Compile(L"FluidCoat.hlsl", "PSFade", "ps_5_0", err);
				auto ck = Compile(L"FluidCoat.hlsl", "CSKillStuck", "cs_5_0", err);
				// running fluid is optional within the coating
				if (auto gv = Compile(L"FluidCoat.hlsl", "VSGrav", "vs_5_0", err)) {
					device->CreateVertexShader(gv->GetBufferPointer(), gv->GetBufferSize(), nullptr, coat.vsGrav.ReleaseAndGetAddressOf());
				}
				if (auto gp = Compile(L"FluidCoat.hlsl", "PSGrav", "ps_5_0", err)) {
					device->CreatePixelShader(gp->GetBufferPointer(), gp->GetBufferSize(), nullptr, coat.psGrav.ReleaseAndGetAddressOf());
				}
				if (auto cf = Compile(L"FluidCoat.hlsl", "CSFlow", "cs_5_0", err)) {
					device->CreateComputeShader(cf->GetBufferPointer(), cf->GetBufferSize(), nullptr, coat.csFlow.ReleaseAndGetAddressOf());
				}
				coat.shadersOk = dv && dp && cv && cp && cb && cw && cn && fv && fp && ck &&
					SUCCEEDED(device->CreateVertexShader(fv->GetBufferPointer(), fv->GetBufferSize(), nullptr, coat.vsFade.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreatePixelShader(fp->GetBufferPointer(), fp->GetBufferSize(), nullptr, coat.psFade.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreateComputeShader(ck->GetBufferPointer(), ck->GetBufferSize(), nullptr, coat.csKill.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreateVertexShader(dv->GetBufferPointer(), dv->GetBufferSize(), nullptr, coat.vsDeposit.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreatePixelShader(dp->GetBufferPointer(), dp->GetBufferSize(), nullptr, coat.psDeposit.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreateVertexShader(cv->GetBufferPointer(), cv->GetBufferSize(), nullptr, coat.vsCoat.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreatePixelShader(cp->GetBufferPointer(), cp->GetBufferSize(), nullptr, coat.psCoat.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreateComputeShader(cb->GetBufferPointer(), cb->GetBufferSize(), nullptr, coat.csBlur.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreateComputeShader(cw->GetBufferPointer(), cw->GetBufferSize(), nullptr, coat.csWet.ReleaseAndGetAddressOf())) &&
					SUCCEEDED(device->CreateComputeShader(cn->GetBufferPointer(), cn->GetBufferSize(), nullptr, coat.csNormals.ReleaseAndGetAddressOf()));
				if (!coat.shadersOk) {
					logger::error("coating unavailable (fluid on skin stays particles): {}", err);
				}
			}
			if (!surface.shadersOk) {
				lastError = "surface mode unavailable: " + err;
			}

			surface.ready = surface.shadersOk && surface.depthTex;
		}

		logger::info("shaders compiled");
		return true;
	}

	bool FluidRenderer::Init()
	{
		auto renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (!renderer) {
			return false;
		}
		device = reinterpret_cast<ID3D11Device*>(renderer->GetRuntimeData().forwarder);
		context = reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context);
		if (!device || !context) {
			return false;
		}

		{
			std::scoped_lock l(Config::Get()->lock);
			capacity = static_cast<uint32_t>(std::clamp(Config::Get()->settings.capacity, 4096, 2097152));
		}

		auto makeStructured = [&](uint32_t a_stride, uint32_t a_count, bool a_uav, bool a_dynamic,
								  ComPtr<ID3D11Buffer>& a_buf, ComPtr<ID3D11ShaderResourceView>& a_srv,
								  ComPtr<ID3D11UnorderedAccessView>* a_uavOut) -> bool {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = a_stride * a_count;
			bd.StructureByteStride = a_stride;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
			bd.Usage = a_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
			bd.CPUAccessFlags = a_dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &a_buf))) {
				return false;
			}
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = a_count;
			if (FAILED(device->CreateShaderResourceView(a_buf.Get(), &sd, &a_srv))) {
				return false;
			}
			if (a_uavOut) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_UNKNOWN;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.NumElements = a_count;
				if (FAILED(device->CreateUnorderedAccessView(a_buf.Get(), &ud, a_uavOut->GetAddressOf()))) {
					return false;
				}
			}
			return true;
		};

		if (!makeStructured(sizeof(GPUParticle), capacity, true, false, particleBuffer, particleSRV, &particleUAV) ||
			!makeStructured(sizeof(GPUSpawn), spawnCapacity, false, true, spawnBuffer, spawnSRV, nullptr) ||
			!makeStructured(sizeof(GPUProfile), kMaxProfiles, false, true, profileBuffer, profileSRV, nullptr) ||
			!makeStructured(sizeof(GPUBone), BoneTracker::kMaxBones, false, true, boneBuffer, boneSRV, nullptr)) {
			lastError = "buffer creation failed";
			return false;
		}

		{
			ComPtr<ID3D11ShaderResourceView> unused;
			if (!makeStructured(16, capacity, true, false, pbf.pred, unused, &pbf.predUAV) ||
				!makeStructured(4, capacity, true, false, pbf.lambda, unused, &pbf.lambdaUAV) ||
				!makeStructured(16, capacity, true, false, pbf.scratch, unused, &pbf.scratchUAV) ||
				!makeStructured(4, Pbf::kHashSize, true, false, pbf.head, unused, &pbf.headUAV) ||
				!makeStructured(4, capacity, true, false, pbf.next, unused, &pbf.nextUAV) ||
				!makeStructured(64, capacity, true, false, pbf.splats, pbf.splatsSRV, &pbf.splatsUAV) ||
				!makeStructured(16, capacity * 3, true, false, pbf.shapeHist, unused, &pbf.shapeHistUAV) ||
				!makeStructured(16, capacity * 4, true, false, pbf.bonds, pbf.bondsSRV, &pbf.bondsUAV)) {
				lastError = "fluid solver buffers failed to create";
				return false;
			}
		}

		{
			ComPtr<ID3D11ShaderResourceView> unused;
			ComPtr<ID3D11UnorderedAccessView> unusedUAV;
			if (!makeStructured(kClassicStride, capacity, true, false, classic.particles, unused, &classic.particlesUAV) ||
				!makeStructured(8, capacity * 8, true, false, classic.springs, unused, &classic.springsUAV) ||
				!makeStructured(sizeof(Colliders::GPUCollider), Colliders::kMaxColliders, false, true, classic.colliders, classic.collidersSRV, nullptr) ||
				!makeStructured(sizeof(BodyMesh::BodyInfo), BodyMesh::kMaxBodies, false, true, classic.bodies, classic.bodiesSRV, nullptr)) {
				logger::error("classic solver buffers failed to create");
				classic.particles.Reset();
			}
			D3D11_BUFFER_DESC ccb{};
			ccb.ByteWidth = sizeof(ClassicCB);
			ccb.Usage = D3D11_USAGE_DYNAMIC;
			ccb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			ccb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(device->CreateBuffer(&ccb, nullptr, &classic.cb))) {
				classic.particles.Reset();
			}
		}

		D3D11_BUFFER_DESC cbd{};
		cbd.ByteWidth = 96;
		cbd.Usage = D3D11_USAGE_DYNAMIC;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(device->CreateBuffer(&cbd, nullptr, &pbf.cb))) {
			return false;
		}
		cbd.ByteWidth = (sizeof(FrameCB) + 15) & ~15u;
		cbd.Usage = D3D11_USAGE_DYNAMIC;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(device->CreateBuffer(&cbd, nullptr, &frameCB))) {
			return false;
		}
		cbd.ByteWidth = (sizeof(DrawCB) + 15) & ~15u;
		if (FAILED(device->CreateBuffer(&cbd, nullptr, &g_drawCB))) {
			return false;
		}

		D3D11_BLEND_DESC blend{};
		blend.RenderTarget[0].BlendEnable = TRUE;
		blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		device->CreateBlendState(&blend, &blendState);

		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS;
		device->CreateDepthStencilState(&ds, &depthState);

		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_NONE;
		rs.DepthClipEnable = TRUE;
		device->CreateRasterizerState(&rs, &rasterState);

		D3D11_SAMPLER_DESC ss{};
		ss.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		ss.AddressU = ss.AddressV = ss.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		ss.MaxLOD = D3D11_FLOAT32_MAX;
		device->CreateSamplerState(&ss, &linearSampler);

		if (!CompileShaders()) {
			return false;
		}

		clearRequested = true;
		logger::info("renderer initialised: capacity {} particles ({} MB)", capacity, capacity * sizeof(GPUParticle) / (1024 * 1024));
		return true;
	}

	bool FluidRenderer::EnsureSceneCopy(ID3D11Texture2D* a_src)
	{
		D3D11_TEXTURE2D_DESC desc;
		a_src->GetDesc(&desc);
		if (sceneCopy && desc.Width == sceneCopyDesc.Width && desc.Height == sceneCopyDesc.Height && desc.Format == sceneCopyDesc.Format) {
			return true;
		}
		sceneCopy.Reset();
		sceneCopySRV.Reset();
		D3D11_TEXTURE2D_DESC cd = desc;
		cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		cd.Usage = D3D11_USAGE_DEFAULT;
		cd.CPUAccessFlags = 0;
		cd.MiscFlags = 0;
		cd.MipLevels = 1;
		cd.ArraySize = 1;
		cd.SampleDesc = { 1, 0 };
		if (FAILED(device->CreateTexture2D(&cd, nullptr, &sceneCopy))) {
			return false;
		}
		// the game's HDR target may be typeless; view it as float
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT :
		            desc.Format == DXGI_FORMAT_R11G11B10_FLOAT        ? DXGI_FORMAT_R11G11B10_FLOAT :
		            desc.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS   ? DXGI_FORMAT_R10G10B10A2_UNORM :
		            desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS      ? DXGI_FORMAT_R8G8B8A8_UNORM :
		                                                                desc.Format;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sd.Texture2D.MipLevels = 1;
		if (FAILED(device->CreateShaderResourceView(sceneCopy.Get(), &sd, &sceneCopySRV))) {
			sceneCopy.Reset();
			return false;
		}
		sceneCopyDesc = desc;

		g_particleDepth.Reset();
		g_particleDSV.Reset();
		D3D11_TEXTURE2D_DESC dd{};
		dd.Width = desc.Width;
		dd.Height = desc.Height;
		dd.MipLevels = 1;
		dd.ArraySize = 1;
		dd.Format = DXGI_FORMAT_D32_FLOAT;
		dd.SampleDesc = { 1, 0 };
		dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		if (FAILED(device->CreateTexture2D(&dd, nullptr, &g_particleDepth)) ||
			FAILED(device->CreateDepthStencilView(g_particleDepth.Get(), nullptr, &g_particleDSV))) {
			return false;
		}
		g_depthW = desc.Width;
		g_depthH = desc.Height;
		EnsureSurfaceTargets(desc.Width, desc.Height);
		logger::info("scene target {}x{} format {}", desc.Width, desc.Height, static_cast<int>(desc.Format));
		return true;
	}

	uint32_t FluidRenderer::AllocSlots(uint32_t a_count)
	{
		uint32_t start = head;
		head = (head + a_count) % std::max(capacity, 1u);
		return start;
	}

	void FluidRenderer::QueueSpawns(std::vector<GPUSpawn>&& a_spawns, float a_maxLife)
	{
		if (a_spawns.empty()) {
			return;
		}
		std::scoped_lock l(spawnLock);
		chunks.push_back({ a_spawns.front().slot, static_cast<uint32_t>(a_spawns.size()), simTime + a_maxLife });
		{
			float fade = 60.0f;
			{
				auto cfg = Config::Get();
				std::scoped_lock cl(cfg->lock);
				fade = cfg->settings.coat.fadeTime;
			}
			coatUntil = std::max(coatUntil, simTime + a_maxLife + std::max(fade, 0.5f) * 4.0f);  // ~2% left by then
		}
		pendingSpawns.insert(pendingSpawns.end(), a_spawns.begin(), a_spawns.end());
	}

	void FluidRenderer::UpdateLiveRange(float a_now)
	{
		while (!chunks.empty() && chunks.front().deathTime < a_now) {
			chunks.erase(chunks.begin());
		}
		uint64_t total = 0;
		for (auto& c : chunks) {
			total += c.count;
		}
		approxAlive = static_cast<uint32_t>(std::min<uint64_t>(total, capacity));
	}

	void FluidRenderer::Render(uint32_t a_hdrTarget, RenderStage a_stage)
	{
		auto cfg = Config::Get();
		bool enabled;
		RenderStage wantStage;
		{
			std::scoped_lock l(cfg->lock);
			enabled = cfg->settings.enabled;
			wantStage = cfg->settings.renderStage == 1 ? RenderStage::kBeforeTonemap : RenderStage::kBeforeTAA;
		}
		if (!enabled || failed || a_stage != wantStage) {
			return;
		}
		const bool beforeTAA = a_stage == RenderStage::kBeforeTAA;
		curResX = curResY = 1.0f;
		// before anti-aliasing an upscaler (DLSS/FSR) renders into a scaled-down corner of the targets
		float resX = 1.0f, resY = 1.0f;
		if (beforeTAA) {
			auto& rs = RE::BSGraphics::State::GetSingleton()->GetRuntimeData();
			resX = std::clamp(rs.dynamicResolutionWidthRatio, 0.25f, 1.0f);
			resY = std::clamp(rs.dynamicResolutionHeightRatio, 0.25f, 1.0f);
			curResX = resX;
			curResY = resY;
		}
		if (!initialized) {
			initialized = Init();
			if (!initialized) {
				failed = true;
				logger::error("renderer init failed: {}", lastError);
				return;
			}
		}
		if (reloadShaders) {
			reloadShaders = false;
			CompileShaders();
		}

		auto renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto shadowState = RE::BSGraphics::RendererShadowState::GetSingleton();
		if (!renderer || !shadowState || a_hdrTarget >= RE::RENDER_TARGET::kTOTAL) {
			return;
		}
		auto& target = renderer->GetRuntimeData().renderTargets[a_hdrTarget];
		auto& depthData = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		if (!target.RTV || !target.texture || !depthData.depthSRV) {
			return;
		}

		// The tonemap pass can run more than once per frame (image-space effects such as scene DoF).
		// Simulate and emit only on the first call; later calls just draw, and only into a target
		// not already drawn this frame, so particles are neither double-stepped nor double-blended.
		const uint32_t frame = RE::BSGraphics::State::GetSingleton()->GetFrameCount();
		const bool     firstCall = frame != lastFrame;
		if (firstCall) {
			lastFrame = frame;
			drawnTargets.clear();
		} else {
			++diag.extraCalls;
			if (std::find(drawnTargets.begin(), drawnTargets.end(), a_hdrTarget) != drawnTargets.end()) {
				return;
			}
			++diag.extraTargets;
		}
		if (a_hdrTarget != diag.lastTarget) {
			++diag.targetChanges;
			diag.lastTarget = a_hdrTarget;
		}

		// timing
		float dt = firstCall ? RE::GetSecondsSinceLastFrame() : 0.0f;
		auto ui = RE::UI::GetSingleton();
		if (ui && ui->GameIsPaused()) {
			dt = 0.0f;
		}
		dt = std::clamp(dt, 0.0f, 0.05f);
		simTime += dt;

		// emitters run here so node reads, spawning and drawing all share this thread
		if (firstCall) {
			Emitters::Get()->Update(dt);
		}

		std::vector<GPUSpawn> spawns;
		{
			std::scoped_lock l(spawnLock);
			spawns.swap(pendingSpawns);
		}
		if (spawns.size() > spawnCapacity) {
			spawns.erase(spawns.begin(), spawns.end() - spawnCapacity);
		}
		UpdateLiveRange(simTime);

		uint32_t rangeStart = 0, rangeCount = 0;
		if (!chunks.empty()) {
			uint64_t total = 0;
			for (auto& c : chunks) {
				total += c.count;
			}
			if (total >= capacity) {
				rangeStart = head;
				rangeCount = capacity;
			} else {
				rangeStart = chunks.front().start;
				rangeCount = (head + capacity - rangeStart) % capacity;
				if (rangeCount == 0) {
					rangeCount = capacity;
				}
			}
		}
		{
			std::scoped_lock l(cfg->lock);
			classic.active = classic.ok && cfg->settings.solver == 1;
		}
		if (classic.active) {
			if (!chunks.empty() || !spawns.empty()) {
				classic.activeUntil = simTime + 125.0f;  // longest residue life + margin
			}
			if (simTime < classic.activeUntil) {
				rangeStart = 0;
				rangeCount = capacity;
			}
		}
		const bool coatLive = simTime < coatUntil;
		if (rangeCount == 0 && !clearRequested && !coatLive) {
			return;
		}

		// camera. Preferred source: the main world camera's entry in the renderer's camera cache,
		// where its matrices and its posAdjust (the origin of camera-relative space) were stored
		// together when the frame was set up. Reading the two from the live shadow state instead
		// can pair a matrix with a posAdjust from a different moment, which shows up as fluid
		// drifting with camera motion and sinking into skin when zooming.
		auto cam = shadowState->GetRuntimeData().cameraData.getEye();
		auto eye = shadowState->GetRuntimeData().posAdjust.getEye();
		int  cameraSource;
		{
			std::scoped_lock l(cfg->lock);
			cameraSource = cfg->settings.cameraSource;
		}
		bool fromCache = false;
		if (cameraSource == 0) {
			auto state = RE::BSGraphics::State::GetSingleton();
			auto worldCam = RE::Main::WorldRootCamera();
			if (state && worldCam) {
				// members read directly: CommonLib's GetCameraStateRuntimeData() offset ignores the
				// 16-byte alignment padding before camViewData (and FindCameraDataCache uses it)
				RE::BSGraphics::CameraStateData* jittered = nullptr;
				RE::BSGraphics::CameraStateData* any = nullptr;
				auto& cache = state->GetRuntimeData().cameraDataCacheA;
				for (uint32_t i = 0; i < cache.size(); ++i) {
					auto& e = cache[i];
					if (e.referenceCamera != worldCam) {
						continue;
					}
					any = &e;
					if (std::memcmp(&e.camViewData.viewProjMat, &e.camViewData.viewProjMatrixUnjittered, sizeof(Matrix)) != 0) {
						jittered = &e;  // the main pass renders (and writes depth) jittered
					}
				}
				if (auto e = jittered ? jittered : any) {
					const auto& p = e->posAdjust;
					float dx = p.x - eye.x, dy = p.y - eye.y, dz = p.z - eye.z;
					diag.maxEyeDelta = std::max(diag.maxEyeDelta, std::sqrt(dx * dx + dy * dy + dz * dz));
					if (std::memcmp(&e->camViewData.viewProjMat, &cam.viewProjMat, sizeof(Matrix)) != 0) {
						++diag.matrixMismatch;
					}
					cam = e->camViewData;
					eye = e->posAdjust;
					fromCache = true;
				}
			}
			if (!fromCache) {
				++diag.cacheMisses;
			}
		}
		if (!fromCache) {
			auto pc = RE::PlayerCamera::GetSingleton();
			bool camOk = true;
			if (pc && pc->cameraRoot) {
				const auto& p = pc->cameraRoot->world.translate;
				float dx = p.x - eye.x, dy = p.y - eye.y, dz = p.z - eye.z;
				camOk = dx * dx + dy * dy + dz * dz < 150.0f * 150.0f;
			}
			// a sustained mismatch means our reference is what's off (e.g. OStim's free camera),
			// not the render state — only one-off mismatches are treated as a foreign camera
			if (!camOk && ++camMismatchRun > 8) {
				camOk = true;
			} else if (camOk) {
				camMismatchRun = 0;
			}
			if (camOk) {
				lastGoodCam = cam;
				lastGoodEye = eye;
				hasGoodCam = true;
			} else {
				++diag.cameraRejects;
				if (hasGoodCam) {
					cam = lastGoodCam;
					eye = lastGoodEye;
				}
			}
		}
		Matrix viewProj = cam.viewProjMat;
		Matrix invViewProj = viewProj.Invert();
		Vector3 fwd(cam.viewForward.x, cam.viewForward.y, cam.viewForward.z);
		Vector3 right(cam.viewRight.x, cam.viewRight.y, cam.viewRight.z);
		Vector3 up(cam.viewUp.x, cam.viewUp.y, cam.viewUp.z);

		Settings s;
		std::vector<GPUProfile> gpuProfiles;
		{
			std::scoped_lock l(cfg->lock);
			s = cfg->settings;
			for (auto& p : cfg->profiles) {
				if (gpuProfiles.size() >= kMaxProfiles) {
					break;
				}
				GPUProfile g{};
				g.color[0] = p.color[0];
				g.color[1] = p.color[1];
				g.color[2] = p.color[2];
				g.opacity = p.opacity;
				g.refraction = p.refraction;
				g.specular = p.specular;
				g.gloss = p.gloss;
				g.absorbRate = p.absorbRate;
				g.stringiness = p.stringiness;
				g.stringLength = p.stringLength;
				g.gravity = p.gravity;
				g.drag = p.drag;
				g.viscosity = p.viscosity;
				g.adhesion = p.adhesion;
				g.airLifetime = p.airLifetime;
				g.smoothing = p.smoothing;
				g.thicknessScale = p.thicknessScale;
				g.cohesion = p.cohesion;
				g.toon = p.shading == 1 ? 1.0f : 0.0f;
				g.toonBands = static_cast<float>(std::clamp(p.toonBands, 2, 6));
				g.outline = p.outline;
				g.highlightSize = p.highlightSize;
				g.rim = p.rim;
				g.membrane = p.strands > 1 ? p.membrane : 0.0f;
				g.ribbonThickness = p.ribbonThickness;
				g.fanDelay = std::max(p.fanDelay, 0.0f);
				g.fanTime = std::max(p.fanTime, 0.05f);
				g.airMilkiness = std::max(p.airMilkiness, 0.0f);
				g.airThickness = std::max(p.airThickness, 0.0f);
				g.surfaceMilkiness = std::max(p.surfaceMilkiness, 0.0f);
				g.spreadiness = std::clamp(p.spreadiness, 0.0f, 1.0f);
				g.leveling = std::max(p.leveling, 0.0f);
				g.buildup = std::max(p.buildup, 0.3f);
				g.webStrength = std::clamp(p.webStrength, 0.0f, 1.0f);
				g.webMaxLength = std::max(p.webMaxLength, 0.5f);
				g.webPlasticity = std::max(p.webPlasticity, 0.0f);
				g.webThickness = std::max(p.webThickness, 0.05f);
				g.webSag = std::max(p.webSag, 0.0f);
				g.dripRate = std::max(p.dripRate, 0.0f);
				g.beadSize = std::max(p.beadSize, 0.0f);
				g.actorBrightness = std::max(p.actorBrightness, 0.0f);
				g.dripStretch = std::max(p.dripStretch, 0.05f);
				g.dripLife = std::max(p.dripLife, 0.5f);
				g.beadWeight = std::max(p.beadWeight, 0.0f);
				g.stringStiffness = std::clamp(p.stringStiffness, 0.0f, 1.0f);
				g.surfaceTension = std::max(p.surfaceTension, 0.0f);
				g.stiffness = std::clamp(p.stiffness, 0.0f, 1.0f);
				g.filmStability = std::clamp(p.filmStability, 0.0f, 1.0f);
				g.flingSensitivity = std::max(p.flingSensitivity, 0.0f);
				g.transferRate = std::max(p.transferRate, 0.0f);
				g.dripLoad = std::clamp(p.dripLoad, 0.0f, 1.0f);
				g.brightness = std::max(p.brightness, 0.0f);
				g.discSize = std::max(p.discSize, 0.05f);
				g.streamProtect = std::max(p.stream.protectTime, 0.0f);
				gpuProfiles.push_back(g);
			}
		}

		// reverse-Z: compare projected depth of a near and a far point straight ahead
		{
			auto depthAt = [&](float d) {
				Vector4 c = Vector4::Transform(Vector4(fwd.x * d, fwd.y * d, fwd.z * d, 1.0f), viewProj);
				return c.w != 0.0f ? c.z / c.w : 0.0f;
			};
			// latched: only flip after a sustained run of disagreeing frames, never per frame
			const bool now = depthAt(20.0f) > depthAt(5000.0f);
			if (!reverseZLatched) {
				reverseZDetected = now;
				reverseZLatched = true;
			} else if (now != reverseZDetected) {
				if (++reverseZDisagree > 120) {
					reverseZDetected = now;
					reverseZDisagree = 0;
					++diag.reverseZFlips;
				}
			} else {
				reverseZDisagree = 0;
			}
		}
		bool reverseZ = s.reverseZ < 0 ? reverseZDetected : s.reverseZ != 0;

		ComPtr<ID3D11Texture2D> depthTex;
		{
			ComPtr<ID3D11Resource> res;
			reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV)->GetResource(&res);
			res.As(&depthTex);
		}
		D3D11_TEXTURE2D_DESC depthDesc{};
		if (depthTex) {
			depthTex->GetDesc(&depthDesc);
		}

		auto hdrTex = reinterpret_cast<ID3D11Texture2D*>(target.texture);
		if (!EnsureSceneCopy(hdrTex)) {
			return;
		}

		StateBackup backup;
		backup.Save(context);

		// constants
		{
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(frameCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				FrameCB cb{};
				cb.viewProj = viewProj;
				cb.invViewProj = invViewProj;
				cb.eyePos[0] = eye.x;
				cb.eyePos[1] = eye.y;
				cb.eyePos[2] = eye.z;
				cb.deltaTime = dt;
				cb.viewForward[0] = fwd.x;
				cb.viewForward[1] = fwd.y;
				cb.viewForward[2] = fwd.z;
				cb.time = simTime;
				float w = static_cast<float>(depthDesc.Width ? depthDesc.Width : sceneCopyDesc.Width) * resX;
				float h = static_cast<float>(depthDesc.Height ? depthDesc.Height : sceneCopyDesc.Height) * resY;
				cb.screen[0] = w;
				cb.screen[1] = h;
				cb.screen[2] = 1.0f / w;
				cb.screen[3] = 1.0f / h;
				Vector3 L(s.lightDir[0], s.lightDir[1], s.lightDir[2]);
				L.Normalize();
				cb.lightDir[0] = L.x;
				cb.lightDir[1] = L.y;
				cb.lightDir[2] = L.z;
				cb.ambient = s.ambient;
				cb.spawnCount = static_cast<uint32_t>(spawns.size());
				cb.rangeStart = rangeStart;
				cb.rangeCount = rangeCount;
				cb.capacity = capacity;
				cb.gravity = s.worldGravity;
				cb.collisionThickness = s.collisionThickness;
				cb.reverseZ = reverseZ ? 1 : 0;
				cb.depthCollision = s.depthCollision ? 1 : 0;
				cb.bodyAttach = s.bodyAttach ? 1 : 0;
				{
					// the game keeps an un-jittered copy; fall back if it's empty on some runtime
					Matrix dvp = (s.drawUnjittered && !beforeTAA) ? cam.viewProjMatrixUnjittered : viewProj;
					if (std::abs(dvp.Determinant()) < 1e-20f) {
						dvp = viewProj;
					}
					cb.drawViewProj = dvp;
					cb.invDrawViewProj = dvp.Invert();
					curDrawVP = dvp;
					cb.curUnjittered = std::abs(cam.viewProjMatrixUnjittered.Determinant()) > 1e-20f ? cam.viewProjMatrixUnjittered : viewProj;
					cb.prevUnjittered = std::abs(cam.previousViewProjMatrixUnjittered.Determinant()) > 1e-20f ? cam.previousViewProjMatrixUnjittered : cb.curUnjittered;
					curEye = Vector3(eye.x, eye.y, eye.z);
					curFwd = fwd;
				}
				cb.attachReach = s.attachReachScale;
				std::memcpy(m.pData, &cb, sizeof(cb));
				context->Unmap(frameCB.Get(), 0);
			}
			if (SUCCEEDED(context->Map(g_drawCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				DrawCB cb{};
				cb.viewRight[0] = right.x;
				cb.viewRight[1] = right.y;
				cb.viewRight[2] = right.z;
				cb.projScaleY = std::abs(cam.projMat._22) > 1e-4f ? std::abs(cam.projMat._22) : 1.0f;
				cb.viewUp[0] = up.x;
				cb.viewUp[1] = up.y;
				cb.viewUp[2] = up.z;
				cb.minPixelRadius = 1.5f;
				cb.depthBias = s.depthBias;
				cb.filmSlack = s.filmDepthSlack;
				cb.specularAA = s.specularAA ? 1.0f : 0.0f;
				cb.ropeTubes = s.ropeTubes ? 1.0f : 0.0f;
				if (s.trail.enabled && surface.vsTrail) {
					cb.trail[0] = std::clamp(s.trail.time, 0.0f, 1.0f);
					cb.trail[1] = std::max(s.trail.maxLength, 0.1f);
					cb.trail[2] = std::clamp(s.trail.taper, 0.0f, 1.0f);
					cb.trail[3] = std::max(s.trail.minSpeed, 1.0f);
				}
				cb.coatActive = (s.coat.enabled && coat.shadersOk && meshes.active && coat.uv) ? 1.0f : 0.0f;  // coating draws fluid on skin
				cb.resScale[0] = curResX;
				cb.resScale[1] = curResY;
				std::memcpy(m.pData, &cb, sizeof(cb));
				context->Unmap(g_drawCB.Get(), 0);
			}
			if (!gpuProfiles.empty() && SUCCEEDED(context->Map(profileBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				std::memcpy(m.pData, gpuProfiles.data(), gpuProfiles.size() * sizeof(GPUProfile));
				context->Unmap(profileBuffer.Get(), 0);
			}
			if (firstCall) {
				BoneTracker::Get()->Update(RE::NiPoint3(eye.x, eye.y, eye.z));
				if (SUCCEEDED(context->Map(boneBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
					std::memcpy(m.pData, BoneTracker::Get()->Bones().data(), sizeof(GPUBone) * BoneTracker::kMaxBones);
					context->Unmap(boneBuffer.Get(), 0);
				}
				UpdateMeshes(s);
				if (classic.active) {
					classic.colliderCount = Colliders::Build(BoneTracker::Get()->TrackedActorIDs(), dt);
					if (SUCCEEDED(context->Map(classic.colliders.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
						std::memcpy(m.pData, Colliders::Table().data(), sizeof(Colliders::GPUCollider) * Colliders::kMaxColliders);
						context->Unmap(classic.colliders.Get(), 0);
					}
					if (SUCCEEDED(context->Map(classic.bodies.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
						BodyMesh::BodyInfo table[BodyMesh::kMaxBodies]{};
						const auto&        bodies = BodyMesh::Bodies();
						for (size_t i = 0; i < bodies.size() && i < BodyMesh::kMaxBodies; ++i) {
							table[i] = bodies[i];
						}
						std::memcpy(m.pData, table, sizeof(table));
						context->Unmap(classic.bodies.Get(), 0);
					}
				}
				classic.eye[0] = eye.x, classic.eye[1] = eye.y, classic.eye[2] = eye.z;
				classic.camRight[0] = right.x, classic.camRight[1] = right.y, classic.camRight[2] = right.z;
				classic.camUp[0] = up.x, classic.camUp[1] = up.y, classic.camUp[2] = up.z;
				classic.camFwd[0] = fwd.x, classic.camFwd[1] = fwd.y, classic.camFwd[2] = fwd.z;
			}
		}

		// the HDR target must not be bound as an output while compute reads the scene
		ID3D11RenderTargetView* nullRTV[1] = { nullptr };
		context->OMSetRenderTargets(1, nullRTV, nullptr);

		ID3D11Buffer* cbs[1] = { frameCB.Get() };
		context->CSSetConstantBuffers(0, 1, cbs);
		ID3D11UnorderedAccessView* uavs[7] = { particleUAV.Get(), nullptr, nullptr, nullptr, nullptr, nullptr, pbf.bondsUAV.Get() };
		context->CSSetUnorderedAccessViews(0, 7, uavs, nullptr);

		if (clearRequested.exchange(false)) {
			coat.clearWet = true;  // the coating is cleared with everything else
			coatUntil = -1.0f;
			classic.needsClear = true;
			context->CSSetShader(csClear.Get(), nullptr, 0);
			context->Dispatch((capacity + 255) / 256, 1, 1);
			chunks.clear();
			rangeCount = 0;
			spawns.clear();
		}

		if (!spawns.empty()) {
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(spawnBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				std::memcpy(m.pData, spawns.data(), spawns.size() * sizeof(GPUSpawn));
				context->Unmap(spawnBuffer.Get(), 0);
			}
		}
		if (classic.active && firstCall && rangeCount > 0) {
			RunClassic(s, dt, static_cast<uint32_t>(spawns.size()), reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV));
			// FluidFX's neighbour hash and shape pass over the exported particles
			ID3D11ShaderResourceView* srvs[4] = { spawnSRV.Get(), profileSRV.Get(),
				reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV), boneSRV.Get() };
			context->CSSetShaderResources(0, 4, srvs);
			ID3D11Buffer* frame[1] = { frameCB.Get() };
			context->CSSetConstantBuffers(0, 1, frame);
			WritePbfConstants(s);
			ID3D11Buffer* pbfCB[1] = { pbf.cb.Get() };
			context->CSSetConstantBuffers(5, 1, pbfCB);
			ID3D11UnorderedAccessView* hashUAVs[8] = { particleUAV.Get(), pbf.predUAV.Get(), pbf.lambdaUAV.Get(),
				pbf.scratchUAV.Get(), pbf.headUAV.Get(), pbf.nextUAV.Get(), pbf.splatsUAV.Get(), pbf.shapeHistUAV.Get() };
			context->CSSetUnorderedAccessViews(0, 8, hashUAVs, nullptr);
			const UINT groups = (rangeCount + 255) / 256;
			context->CSSetShader(pbf.csHashClear.Get(), nullptr, 0);
			context->Dispatch((Pbf::kHashSize + 255) / 256, 1, 1);
			context->CSSetShader(pbf.csHashBuild.Get(), nullptr, 0);
			context->Dispatch(groups, 1, 1);
			context->CSSetShader(pbf.csAniso.Get(), nullptr, 0);
			context->Dispatch(groups, 1, 1);
			spawns.clear();
		}
		if (!spawns.empty() && !classic.active) {
			{
				ID3D11ShaderResourceView* srvs[2] = { spawnSRV.Get(), profileSRV.Get() };
				context->CSSetShaderResources(0, 2, srvs);
				context->CSSetShader(csEmit.Get(), nullptr, 0);
				context->Dispatch((static_cast<UINT>(spawns.size()) + 63) / 64, 1, 1);
			}
		}

		if (rangeCount > 0 && dt > 0.0f && !classic.active) {
			ID3D11ShaderResourceView* srvs[10] = { spawnSRV.Get(), profileSRV.Get(),
				reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV), boneSRV.Get(),
				meshes.skinnedSRV.Get(), meshes.trisSRV.Get(), meshes.adjStartSRV.Get(), meshes.adjListSRV.Get(),
				meshes.triHeadSRV.Get(), meshes.triNextSRV.Get() };
			context->CSSetShaderResources(0, 10, srvs);
			ID3D11Buffer* meshCB[1] = { meshes.cb.Get() };
			context->CSSetConstantBuffers(4, 1, meshCB);
			WritePbfConstants(s);
			ID3D11Buffer* pbfCB[1] = { pbf.cb.Get() };
			context->CSSetConstantBuffers(5, 1, pbfCB);
			ID3D11UnorderedAccessView* solveUAVs[7] = { particleUAV.Get(), pbf.predUAV.Get(), pbf.lambdaUAV.Get(),
				pbf.scratchUAV.Get(), pbf.headUAV.Get(), pbf.nextUAV.Get(), pbf.bondsUAV.Get() };
			context->CSSetUnorderedAccessViews(0, 7, solveUAVs, nullptr);

			const UINT groups = (rangeCount + 255) / 256;
			auto run = [&](ID3D11ComputeShader* a_cs, UINT a_groups) {
				context->CSSetShader(a_cs, nullptr, 0);
				context->Dispatch(a_groups, 1, 1);
			};
			run(pbf.csPredict.Get(), groups);
			if (s.pbfEnabled) {
				run(pbf.csHashClear.Get(), (Pbf::kHashSize + 255) / 256);
				run(pbf.csHashBuild.Get(), groups);
				run(pbf.csBondUpdate.Get(), groups);  // webs and drips: form, stretch, snap, release
				const int iterations = std::clamp(s.pbfIterations, 1, 6);
				for (int it = 0; it < iterations; ++it) {
					run(pbf.csLambda.Get(), groups);
					run(pbf.csDelta.Get(), groups);
					run(pbf.csApply.Get(), groups);
				}
			}
			run(pbf.csVelocity.Get(), groups);
			run(pbf.csFinalize.Get(), groups);
			{
				ID3D11UnorderedAccessView* shapeUAVs[2] = { pbf.splatsUAV.Get(), pbf.shapeHistUAV.Get() };
				context->CSSetUnorderedAccessViews(6, 2, shapeUAVs, nullptr);
			}
			run(pbf.csAniso.Get(), groups);  // drawn shapes for the surface renderer
		}

		ID3D11UnorderedAccessView* nullUAV[8] = {};
		context->CSSetUnorderedAccessViews(0, 8, nullUAV, nullptr);
		ID3D11ShaderResourceView* nullSRV[10] = {};
		context->CSSetShaderResources(0, 10, nullSRV);

		if (firstCall) {
			UpdateCoat(s, dt);  // fluid that hit skin goes into the coating; nothing stays stuck as particles
		}

		if (rangeCount > 0 || coatLive) {
			context->CopyResource(sceneCopy.Get(), hdrTex);
			if (s.renderMode == 1) {
				auto mvCoat = beforeTAA ? reinterpret_cast<ID3D11RenderTargetView*>(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR].RTV) : nullptr;
				if (RenderCoat(reinterpret_cast<ID3D11RenderTargetView*>(target.RTV), mvCoat, s,
						reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV), resX, resY)) {
					context->CopyResource(sceneCopy.Get(), hdrTex);  // fluid in front refracts the coating too
				}
			}
			context->ClearDepthStencilView(g_particleDSV.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

			ID3D11RenderTargetView* rtv = reinterpret_cast<ID3D11RenderTargetView*>(target.RTV);
			context->OMSetRenderTargets(1, &rtv, g_particleDSV.Get());
			float bf[4] = {};
			context->OMSetBlendState(blendState.Get(), bf, 0xFFFFFFFF);
			context->OMSetDepthStencilState(depthState.Get(), 0);
			context->RSSetState(rasterState.Get());
			D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(sceneCopyDesc.Width) * resX, static_cast<float>(sceneCopyDesc.Height) * resY, 0, 1 };
			context->RSSetViewports(1, &vp);
			context->IASetInputLayout(nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->GSSetShader(nullptr, nullptr, 0);
			context->HSSetShader(nullptr, nullptr, 0);
			context->DSSetShader(nullptr, nullptr, 0);
			ID3D11Buffer* drawCBs[2] = { frameCB.Get(), g_drawCB.Get() };
			context->VSSetConstantBuffers(0, 2, drawCBs);
			context->PSSetConstantBuffers(0, 2, drawCBs);
			ID3D11ShaderResourceView* srvs[4] = { particleSRV.Get(), profileSRV.Get(),
				reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV), sceneCopySRV.Get() };
			context->VSSetShaderResources(0, 4, srvs);
			context->PSSetShaderResources(0, 4, srvs);
			ID3D11SamplerState* samplers[1] = { linearSampler.Get() };
			context->PSSetSamplers(0, 1, samplers);

			if (s.renderMode == 1 && surface.ready) {
				auto mv = beforeTAA ? reinterpret_cast<ID3D11RenderTargetView*>(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR].RTV) : nullptr;
				RenderSurface(rtv, rangeCount, s, reinterpret_cast<ID3D11ShaderResourceView*>(depthData.depthSRV), mv);
			} else {
				context->VSSetShader(vsDraw.Get(), nullptr, 0);
				context->PSSetShader(psDraw.Get(), nullptr, 0);
				context->Draw(rangeCount * 6, 0);
			}
			drawnTargets.push_back(a_hdrTarget);

			ID3D11ShaderResourceView* nullSRV10[16] = {};
			context->VSSetShaderResources(0, 16, nullSRV10);
			context->PSSetShaderResources(0, 16, nullSRV10);
		}

		backup.Restore(context);

		// every ~5 s, report anything unusual seen while fluid was on screen
		if (firstCall && ++diag.frames >= 300) {
			if (diag.extraCalls || diag.cameraRejects || diag.reverseZFlips || diag.targetChanges > 1 ||
				diag.maxEyeDelta > 0.01f || diag.matrixMismatch || diag.cacheMisses) {
				logger::info("diag/300f: extra tonemap calls {}, extra targets {}, target changes {} (now {}), camera rejects {}, reverse-Z flips {}, "
							 "camera cache: live-state posAdjust off by up to {:.3f}, matrix differed {} frames, cache missed {} frames",
					diag.extraCalls, diag.extraTargets, diag.targetChanges, diag.lastTarget, diag.cameraRejects, diag.reverseZFlips,
					diag.maxEyeDelta, diag.matrixMismatch, diag.cacheMisses);
			}
			auto last = diag.lastTarget;
			diag = {};
			diag.lastTarget = last;
		}
	}

	bool FluidRenderer::EnsureSurfaceTargets(UINT a_width, UINT a_height)
	{
		auto& sf = surface;
		if (sf.depthTex && sf.width == a_width && sf.height == a_height) {
			return true;
		}
		{
			Surface fresh{};
			fresh.vsSurface = sf.vsSurface;
			fresh.vsFullscreen = sf.vsFullscreen;
			fresh.psSurface = sf.psSurface;
			fresh.psComposite = sf.psComposite;
			fresh.csAtrous = sf.csAtrous;
			fresh.csTemporal = sf.csTemporal;
			fresh.csMinH = sf.csMinH;
			fresh.csMinV = sf.csMinV;
			fresh.shadersOk = sf.shadersOk;
			sf = fresh;
		}

		auto makeTex = [&](DXGI_FORMAT a_fmt, bool a_rtv, bool a_uav, ComPtr<ID3D11Texture2D>& a_tex,
						   ComPtr<ID3D11RenderTargetView>* a_rtvOut, ComPtr<ID3D11ShaderResourceView>& a_srv,
						   ComPtr<ID3D11UnorderedAccessView>* a_uavOut) -> bool {
			D3D11_TEXTURE2D_DESC d{};
			d.Width = a_width;
			d.Height = a_height;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = a_fmt;
			d.SampleDesc = { 1, 0 };
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_rtv ? D3D11_BIND_RENDER_TARGET : 0) | (a_uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
			if (FAILED(device->CreateTexture2D(&d, nullptr, &a_tex)) ||
				FAILED(device->CreateShaderResourceView(a_tex.Get(), nullptr, &a_srv))) {
				return false;
			}
			if (a_rtvOut && FAILED(device->CreateRenderTargetView(a_tex.Get(), nullptr, a_rtvOut->GetAddressOf()))) {
				return false;
			}
			if (a_uavOut && FAILED(device->CreateUnorderedAccessView(a_tex.Get(), nullptr, a_uavOut->GetAddressOf()))) {
				return false;
			}
			return true;
		};

		bool ok = makeTex(DXGI_FORMAT_R32_FLOAT, true, false, sf.depthTex, &sf.depthRTV, sf.depthSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R32_FLOAT, true, false, sf.thickTex, &sf.thickRTV, sf.thickSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R16_FLOAT, true, false, sf.weightTex, &sf.weightRTV, sf.weightSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, sf.matCTex, &sf.matCRTV, sf.matCSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, sf.velTex, &sf.velRTV, sf.velSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, sf.matATex, &sf.matARTV, sf.matASRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, false, sf.matBTex, &sf.matBRTV, sf.matBSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R32G32_FLOAT, false, true, sf.tmpTex, nullptr, sf.tmpSRV, &sf.tmpUAV) &&
		          makeTex(DXGI_FORMAT_R32G32_FLOAT, false, true, sf.smoothTex, nullptr, sf.smoothSRV, &sf.smoothUAV) &&
		          makeTex(DXGI_FORMAT_R32G32_FLOAT, false, true, sf.resolvedTex, nullptr, sf.resolvedSRV, &sf.resolvedUAV) &&
		          makeTex(DXGI_FORMAT_R32G32_FLOAT, false, false, sf.histTex, nullptr, sf.histSRV, nullptr) &&
		          makeTex(DXGI_FORMAT_R32_FLOAT, false, true, sf.stabTex, nullptr, sf.stabSRV, &sf.stabUAV) &&
		          makeTex(DXGI_FORMAT_R32_FLOAT, false, true, sf.stabTmpTex, nullptr, sf.stabTmpSRV, &sf.stabTmpUAV);

		// RT0 keeps the nearest fluid depth (MIN), the rest accumulate (ADD)
		D3D11_BLEND_DESC mrt{};
		mrt.IndependentBlendEnable = TRUE;
		for (int i = 0; i < 7; ++i) {
			auto& rt = mrt.RenderTarget[i];
			rt.BlendEnable = TRUE;
			rt.SrcBlend = rt.DestBlend = D3D11_BLEND_ONE;
			rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
			rt.BlendOp = rt.BlendOpAlpha = i == 0 ? D3D11_BLEND_OP_MIN : D3D11_BLEND_OP_ADD;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
		ok = ok && SUCCEEDED(device->CreateBlendState(&mrt, &sf.mrtBlend));

		D3D11_BLEND_DESC comp{};
		comp.RenderTarget[0].BlendEnable = TRUE;
		comp.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		comp.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		comp.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		comp.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		comp.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		comp.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		comp.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		ok = ok && SUCCEEDED(device->CreateBlendState(&comp, &sf.compositeBlend));
		{
			// RT0 colour as above; RT1 motion vectors written as-is where there is fluid
			D3D11_BLEND_DESC mvb = comp;
			mvb.IndependentBlendEnable = TRUE;
			mvb.RenderTarget[1].BlendEnable = FALSE;
			mvb.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
			ok = ok && SUCCEEDED(device->CreateBlendState(&mvb, &sf.compositeMVBlend));
		}

		D3D11_DEPTH_STENCIL_DESC nd{};
		nd.DepthEnable = FALSE;
		ok = ok && SUCCEEDED(device->CreateDepthStencilState(&nd, &sf.noDepth));

		D3D11_BUFFER_DESC cbd{};
		cbd.ByteWidth = 64;
		cbd.Usage = D3D11_USAGE_DYNAMIC;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		ok = ok && SUCCEEDED(device->CreateBuffer(&cbd, nullptr, &sf.blurCB));
		cbd.ByteWidth = 112;
		ok = ok && SUCCEEDED(device->CreateBuffer(&cbd, nullptr, &sf.temporalCB));

		if (!ok) {
			logger::error("surface mode targets failed to create; using particle mode");
			sf.depthTex.Reset();
			sf.ready = false;
			return false;
		}
		sf.width = a_width;
		sf.height = a_height;
		sf.ready = sf.shadersOk;
		return true;
	}

	void FluidRenderer::RenderSurface(ID3D11RenderTargetView* a_target, uint32_t a_count, const Settings& a_settings, ID3D11ShaderResourceView* a_sceneDepth,
		ID3D11RenderTargetView* a_motionVectors)
	{
		auto& sf = surface;
		const UINT gx = (sf.width + 7) / 8, gy = (sf.height + 7) / 8;
		ID3D11UnorderedAccessView* nullUAV[1] = {};
		ID3D11ShaderResourceView*  nullSRV[16] = {};
		const float bf[4] = {};

		// shared pass constants (b2): a-trous step, edge band, coverage, stabiliser radius
		float maxRadius = 0.1f;
		{
			auto cfg = Config::Get();
			std::scoped_lock l(cfg->lock);
			for (auto& p : cfg->profiles) {
				maxRadius = std::max(maxRadius, p.particleSize);
			}
		}
		struct PassCB
		{
			int32_t step, firstPass;
			float   edgeMu, thickSmoothing, fullCover, smoothingMul;
			int32_t stabRadius, stabDirX;
			float   resScale[2];
			float   roundness, curvStrength, edgeSoft;
			int32_t normalRadius;
			float   pad[2];
		} pc{};
		static_assert(sizeof(PassCB) == 64);
		pc.roundness = std::clamp(a_settings.strandRoundness, 0.0f, 1.0f);
		pc.curvStrength = std::clamp(a_settings.curvatureStrength, 0.0f, 1.0f);
		pc.edgeSoft = std::max(a_settings.edgeSoftness, 0.0f);
		pc.normalRadius = std::clamp(a_settings.normalRadius, 0, 4);
		pc.resScale[0] = curResX;
		pc.resScale[1] = curResY;
		pc.edgeMu = std::max(a_settings.edgeDepth, 0.25f);
		pc.thickSmoothing = std::max(a_settings.thicknessSmoothing, 0.0f);
		pc.fullCover = std::max(maxRadius * std::clamp(a_settings.renderRadiusScale, 0.5f, 4.0f) * 0.75f, 0.05f);
		pc.smoothingMul = a_settings.surfaceSmoothing;
		pc.stabRadius = std::clamp(a_settings.depthStabilize, 0, 8);
		auto writePass = [&]() {
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(sf.blurCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				std::memcpy(m.pData, &pc, sizeof(pc));
				context->Unmap(sf.blurCB.Get(), 0);
			}
		};
		writePass();
		ID3D11Buffer* csCBs[3] = { frameCB.Get(), g_drawCB.Get(), sf.blurCB.Get() };
		context->CSSetConstantBuffers(0, 3, csCBs);

		// pass 0: stabilised scene depth (nearest within N px) for occlusion tests
		ID3D11ShaderResourceView* sceneForFluid = a_sceneDepth;
		if (pc.stabRadius > 0 && a_sceneDepth) {
			ID3D11ShaderResourceView* in0[1] = { a_sceneDepth };
			context->CSSetShaderResources(4, 1, in0);
			ID3D11UnorderedAccessView* out0[1] = { sf.stabTmpUAV.Get() };
			context->CSSetUnorderedAccessViews(0, 1, out0, nullptr);
			context->CSSetShader(sf.csMinH.Get(), nullptr, 0);
			context->Dispatch(gx, gy, 1);
			context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
			ID3D11ShaderResourceView* in1[1] = { sf.stabTmpSRV.Get() };
			context->CSSetShaderResources(4, 1, in1);
			ID3D11UnorderedAccessView* out1[1] = { sf.stabUAV.Get() };
			context->CSSetUnorderedAccessViews(0, 1, out1, nullptr);
			context->CSSetShader(sf.csMinV.Get(), nullptr, 0);
			context->Dispatch(gx, gy, 1);
			context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
			context->CSSetShaderResources(4, 1, nullSRV);
			sceneForFluid = sf.stabSRV.Get();
		}

		// pass 1: ellipsoids + rope tubes into fluid depth / thickness / material
		const float clearDepth[4] = { 1e9f, 0, 0, 0 };
		const float zero[4] = {};
		context->ClearRenderTargetView(sf.depthRTV.Get(), clearDepth);
		context->ClearRenderTargetView(sf.thickRTV.Get(), zero);
		context->ClearRenderTargetView(sf.matARTV.Get(), zero);
		context->ClearRenderTargetView(sf.matBRTV.Get(), zero);
		context->ClearRenderTargetView(sf.weightRTV.Get(), zero);
		context->ClearRenderTargetView(sf.matCRTV.Get(), zero);
		context->ClearRenderTargetView(sf.velRTV.Get(), zero);
		ID3D11RenderTargetView* rts[7] = { sf.depthRTV.Get(), sf.thickRTV.Get(), sf.matARTV.Get(), sf.matBRTV.Get(), sf.weightRTV.Get(), sf.matCRTV.Get(), sf.velRTV.Get() };
		context->OMSetRenderTargets(7, rts, nullptr);
		context->OMSetBlendState(sf.mrtBlend.Get(), bf, 0xFFFFFFFF);
		context->OMSetDepthStencilState(sf.noDepth.Get(), 0);
		ID3D11ShaderResourceView* sceneSlot[1] = { sceneForFluid };
		context->VSSetShaderResources(2, 1, sceneSlot);
		context->PSSetShaderResources(2, 1, sceneSlot);
		ID3D11ShaderResourceView* splatSlot[1] = { pbf.splatsSRV.Get() };
		context->VSSetShaderResources(12, 1, splatSlot);
		context->VSSetShader(sf.vsSurface.Get(), nullptr, 0);
		context->PSSetShader(sf.psSurface.Get(), nullptr, 0);
		context->Draw(a_count * 12, 0);
		if (sf.vsTrail && a_settings.trail.enabled) {
			// tails behind fast drops (same pixel shader and targets as the drops)
			context->VSSetShader(sf.vsTrail.Get(), nullptr, 0);
			context->Draw(a_count * 12, 0);  // 2 tapered pieces x 6 vertices per drop
		}
		if (sf.vsBond && !classic.active) {
			// web strands and drip links
			ID3D11ShaderResourceView* bondSlot[1] = { pbf.bondsSRV.Get() };
			context->VSSetShaderResources(15, 1, bondSlot);
			context->VSSetShader(sf.vsBond.Get(), nullptr, 0);
			context->Draw(a_count * 4 * 24, 0);  // 4 links x 4 curve segments x 6 vertices
			context->VSSetShaderResources(15, 1, nullSRV);
		}
		context->OMSetRenderTargets(0, nullptr, nullptr);
		context->VSSetShaderResources(12, 1, nullSRV);

		// pass 2: a-trous smoothing, steps 1..16 px, ping-ponging between two targets
		ID3D11ShaderResourceView*  curSRV = nullptr;
		ID3D11UnorderedAccessView* dstUAV = sf.tmpUAV.Get();
		ID3D11ShaderResourceView*  dstSRV = sf.tmpSRV.Get();
		ID3D11UnorderedAccessView* altUAV = sf.smoothUAV.Get();
		ID3D11ShaderResourceView*  altSRV = sf.smoothSRV.Get();
		context->CSSetShader(sf.csAtrous.Get(), nullptr, 0);
		const int iterations = std::clamp(a_settings.smoothIterations, 1, 4);
		for (int it = 0; it < iterations; ++it) {
			for (int level = 0; level < 5; ++level) {
				pc.step = 1 << level;
				pc.firstPass = curSRV ? 0 : 1;
				writePass();
				ID3D11ShaderResourceView* in[7] = { sf.depthSRV.Get(), sf.thickSRV.Get(), sf.matBSRV.Get(), curSRV, nullptr, nullptr, sf.weightSRV.Get() };
				context->CSSetShaderResources(4, 7, in);
				ID3D11ShaderResourceView* velIn[1] = { sf.velSRV.Get() };
				context->CSSetShaderResources(14, 1, velIn);
				ID3D11UnorderedAccessView* out[1] = { dstUAV };
				context->CSSetUnorderedAccessViews(0, 1, out, nullptr);
				context->Dispatch(gx, gy, 1);
				context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
				context->CSSetShaderResources(4, 7, nullSRV);
				curSRV = dstSRV;
				std::swap(dstUAV, altUAV);
				std::swap(dstSRV, altSRV);
			}
		}

		// pass 2b: curvature flow (surface tension) on the smoothed depth
		if (sf.csCurvature && a_settings.curvatureIterations > 0 && a_settings.curvatureStrength > 0.0f) {
			context->CSSetShader(sf.csCurvature.Get(), nullptr, 0);
			ID3D11ShaderResourceView* curvIn[2] = { sf.weightSRV.Get(), sf.velSRV.Get() };
			context->CSSetShaderResources(10, 1, &curvIn[0]);
			context->CSSetShaderResources(14, 1, &curvIn[1]);
			const int passes = std::clamp(a_settings.curvatureIterations, 0, 40);
			for (int it = 0; it < passes; ++it) {
				ID3D11ShaderResourceView* in7[1] = { curSRV };
				context->CSSetShaderResources(7, 1, in7);
				ID3D11UnorderedAccessView* out[1] = { dstUAV };
				context->CSSetUnorderedAccessViews(0, 1, out, nullptr);
				context->Dispatch(gx, gy, 1);
				context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
				context->CSSetShaderResources(7, 1, nullSRV);
				curSRV = dstSRV;
				std::swap(dstUAV, altUAV);
				std::swap(dstSRV, altSRV);
			}
		}
		context->CSSetShaderResources(10, 1, nullSRV);
		context->CSSetShaderResources(14, 1, nullSRV);

		// pass 3: temporal accumulation against last frame's resolved surface
		ID3D11ShaderResourceView* finalSRV = curSRV;
		const uint32_t frame = RE::BSGraphics::State::GetSingleton()->GetFrameCount();
		const bool consecutive = lastSurfaceFrame + 1 == frame;
		const bool teleported = (curEye - prevEye).Length() > 300.0f;
		if (a_settings.temporalBlend > 0.0f) {
			struct TemporalCB
			{
				Matrix prevDrawViewProj;
				float  prevEyeDelta[3];
				float  histWeight;
				float  prevFwd[3];
				float  histValid;
				float  tolerance;
				float  holeFill;
				float  pad[2];
			} tc{};
			static_assert(sizeof(TemporalCB) == 112);
			tc.prevDrawViewProj = prevDrawVP;
			Vector3 d = prevEye - curEye;
			tc.prevEyeDelta[0] = d.x;
			tc.prevEyeDelta[1] = d.y;
			tc.prevEyeDelta[2] = d.z;
			tc.histWeight = std::clamp(a_settings.temporalBlend, 0.0f, 0.95f);
			tc.prevFwd[0] = prevFwd.x;
			tc.prevFwd[1] = prevFwd.y;
			tc.prevFwd[2] = prevFwd.z;
			const bool sameRes = curResX == prevResX && curResY == prevResY;
			tc.histValid = (sf.histValid && consecutive && !teleported && sameRes) ? 1.0f : 0.0f;
			tc.tolerance = std::max(a_settings.edgeDepth, 1.0f);
			tc.holeFill = 0.6f;
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(sf.temporalCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				std::memcpy(m.pData, &tc, sizeof(tc));
				context->Unmap(sf.temporalCB.Get(), 0);
			}
			ID3D11Buffer* tcb[1] = { sf.temporalCB.Get() };
			context->CSSetConstantBuffers(3, 1, tcb);
			ID3D11ShaderResourceView* in7[1] = { curSRV };
			context->CSSetShaderResources(7, 1, in7);
			ID3D11ShaderResourceView* in13[1] = { sf.histSRV.Get() };
			context->CSSetShaderResources(13, 1, in13);
			ID3D11UnorderedAccessView* out[1] = { sf.resolvedUAV.Get() };
			context->CSSetUnorderedAccessViews(0, 1, out, nullptr);
			context->CSSetShader(sf.csTemporal.Get(), nullptr, 0);
			context->Dispatch(gx, gy, 1);
			context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
			context->CSSetShaderResources(0, 16, nullSRV);
			finalSRV = sf.resolvedSRV.Get();
		}

		// pass 4: shade the surface into the HDR target
		if (a_motionVectors) {
			// before TAA: also write motion vectors so the resolve tracks moving fluid
			ID3D11RenderTargetView* outs[2] = { a_target, a_motionVectors };
			context->OMSetRenderTargets(2, outs, nullptr);
			context->OMSetBlendState(sf.compositeMVBlend.Get(), bf, 0xFFFFFFFF);
		} else {
			context->OMSetRenderTargets(1, &a_target, nullptr);
			context->OMSetBlendState(sf.compositeBlend.Get(), bf, 0xFFFFFFFF);
		}
		ID3D11Buffer* psCB[1] = { sf.blurCB.Get() };
		context->PSSetConstantBuffers(2, 1, psCB);
		ID3D11ShaderResourceView* comp[11] = { nullptr, sf.thickSRV.Get(), sf.matBSRV.Get(), nullptr, finalSRV, sf.matASRV.Get(),
			sf.weightSRV.Get(), sf.matCSRV.Get(), nullptr, nullptr, sf.velSRV.Get() };
		context->PSSetShaderResources(4, 11, comp);
		context->VSSetShader(sf.vsFullscreen.Get(), nullptr, 0);
		context->PSSetShader(sf.psComposite.Get(), nullptr, 0);
		context->Draw(3, 0);
		context->PSSetShaderResources(4, 11, nullSRV);

		// keep this frame's resolved surface as next frame's history
		if (a_settings.temporalBlend > 0.0f) {
			context->CopyResource(sf.histTex.Get(), sf.resolvedTex.Get());
			sf.histValid = true;
		} else {
			sf.histValid = false;
		}
		lastSurfaceFrame = frame;
		prevDrawVP = curDrawVP;
		prevEye = curEye;
		prevFwd = curFwd;
		prevResX = curResX;
		prevResY = curResY;
	}

	void FluidRenderer::UpdateMeshes(const Settings& a_settings)
	{
		auto& M = meshes;
		M.active = false;

		struct MeshCBData
		{
			uint32_t triCount;
			float    cell;
			uint32_t hashMask;
			uint32_t generation;
			uint32_t enabled;
			float    reach;
			uint32_t vertCount;
			uint32_t pad;
		} cb{};
		static_assert(sizeof(MeshCBData) == 32);

		if (!M.cb) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = sizeof(MeshCBData);
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &M.cb))) {
				return;
			}
		}
		auto writeCB = [&]() {
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(M.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				std::memcpy(m.pData, &cb, sizeof(cb));
				context->Unmap(M.cb.Get(), 0);
			}
		};

		if (!a_settings.meshAttach || !M.shadersOk) {
			BodyMesh::Clear();
			writeCB();
			return;
		}

		// skin every tracked actor's skin meshes on the CPU (same formula as the game's shader)
		BodyMesh::Update(BoneTracker::Get()->TrackedActorIDs());
		const auto& verts = BodyMesh::Skinned();
		const auto& tris = BodyMesh::Triangles();
		const UINT  vertCount = static_cast<UINT>(verts.size());
		const UINT  triCount = static_cast<UINT>(tris.size() / 4);
		if (vertCount == 0 || triCount == 0) {
			writeCB();
			return;
		}

		auto makeBuffer = [&](UINT a_stride, UINT a_count, const void* a_data, bool a_dynamic, bool a_uav,
							  ComPtr<ID3D11Buffer>& a_buf, ComPtr<ID3D11ShaderResourceView>& a_srv,
							  ComPtr<ID3D11UnorderedAccessView>* a_uavOut) -> bool {
			a_buf.Reset();
			a_srv.Reset();
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = a_stride * std::max(a_count, 1u);
			bd.StructureByteStride = a_stride;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
			bd.Usage = a_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
			bd.CPUAccessFlags = a_dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
			D3D11_SUBRESOURCE_DATA sd{ a_data, 0, 0 };
			if (FAILED(device->CreateBuffer(&bd, a_data ? &sd : nullptr, &a_buf))) {
				return false;
			}
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = std::max(a_count, 1u);
			if (FAILED(device->CreateShaderResourceView(a_buf.Get(), &srv, &a_srv))) {
				return false;
			}
			if (a_uavOut) {
				a_uavOut->Reset();
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
				uav.Format = DXGI_FORMAT_UNKNOWN;
				uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uav.Buffer.NumElements = std::max(a_count, 1u);
				if (FAILED(device->CreateUnorderedAccessView(a_buf.Get(), &uav, a_uavOut->GetAddressOf()))) {
					return false;
				}
			}
			return true;
		};

		// static data (triangles, adjacency) only changes with the mesh set
		if (M.generation != BodyMesh::Generation() || !M.tris) {
			const auto& adjStart = BodyMesh::AdjStart();
			const auto& adjList = BodyMesh::AdjList();
			bool ok = makeBuffer(16, triCount, tris.data(), false, false, M.tris, M.trisSRV, nullptr) &&
			          makeBuffer(4, static_cast<UINT>(adjStart.size()), adjStart.data(), false, false, M.adjStart, M.adjStartSRV, nullptr) &&
			          makeBuffer(4, static_cast<UINT>(adjList.size()), adjList.data(), false, false, M.adjList, M.adjListSRV, nullptr) &&
			          makeBuffer(4, triCount, nullptr, false, true, M.triNext, M.triNextSRV, &M.triNextUAV);
			if (!M.triHead) {
				ok = ok && makeBuffer(4, Meshes::kHashSize, nullptr, false, true, M.triHead, M.triHeadSRV, &M.triHeadUAV);
			}
			if (!ok) {
				logger::error("skin mesh buffers failed to create");
				M.tris.Reset();
				writeCB();
				return;
			}
			M.generation = BodyMesh::Generation();
			M.triCount = triCount;
			// coating: texture coordinates follow the static data; the wet trace belongs to the old layout
			const auto& uvs = BodyMesh::UVs();
			if (!uvs.empty() && !makeBuffer(8, static_cast<UINT>(uvs.size()), uvs.data(), false, false, coat.uv, coat.uvSRV, nullptr)) {
				coat.uv.Reset();
			}
			coat.prevValid = false;
			coat.clearWet = true;
		}
		if (!coat.bodies) {
			makeBuffer(sizeof(BodyMesh::BodyInfo), BodyMesh::kMaxBodies, nullptr, true, false, coat.bodies, coat.bodiesSRV, nullptr);
		}
		if (coat.bodies) {
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(coat.bodies.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				BodyMesh::BodyInfo table[BodyMesh::kMaxBodies]{};
				const auto&        bodies = BodyMesh::Bodies();
				for (size_t i = 0; i < bodies.size() && i < BodyMesh::kMaxBodies; ++i) {
					table[i] = bodies[i];
				}
				std::memcpy(m.pData, table, sizeof(table));
				context->Unmap(coat.bodies.Get(), 0);
			}
		}

		// per-frame skinned positions
		if (vertCount > M.vertCapacity || !M.skinned) {
			M.vertCapacity = vertCount + vertCount / 2;
			if (!makeBuffer(16, M.vertCapacity, nullptr, true, false, M.skinned, M.skinnedSRV, nullptr)) {
				M.vertCapacity = 0;
				writeCB();
				return;
			}
		}
		// coating motion vectors: keep last frame's skinned positions (same layout only)
		if (coat.prevCapacity != M.vertCapacity || !coat.prev) {
			coat.prev.Reset();
			coat.prevSRV.Reset();
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = 16 * M.vertCapacity;
			bd.StructureByteStride = 16;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.Usage = D3D11_USAGE_DEFAULT;
			D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
			sv.Format = DXGI_FORMAT_UNKNOWN;
			sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sv.Buffer.NumElements = M.vertCapacity;
			if (SUCCEEDED(device->CreateBuffer(&bd, nullptr, &coat.prev)) && SUCCEEDED(device->CreateShaderResourceView(coat.prev.Get(), &sv, &coat.prevSRV))) {
				coat.prevCapacity = M.vertCapacity;
			} else {
				coat.prev.Reset();
				coat.prevCapacity = 0;
			}
			coat.prevValid = false;
		}
		if (coat.prev && coat.prevValid && M.vertCount == vertCount) {
			context->CopyResource(coat.prev.Get(), M.skinned.Get());
		} else {
			coat.prevValid = false;
		}
		{
			D3D11_MAPPED_SUBRESOURCE m;
			if (FAILED(context->Map(M.skinned.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				writeCB();
				return;
			}
			std::memcpy(m.pData, verts.data(), vertCount * sizeof(BodyMesh::Float4));
			context->Unmap(M.skinned.Get(), 0);
		}
		if (coat.prev && !coat.prevValid) {
			context->CopyResource(coat.prev.Get(), M.skinned.Get());  // first frame of this layout: no motion
			coat.prevValid = true;
		}
		M.vertCount = vertCount;

		cb.triCount = M.triCount;
		cb.cell = 3.0f;
		cb.hashMask = Meshes::kHashSize - 1;
		cb.generation = static_cast<uint32_t>(M.generation & 0xFFFF);
		cb.enabled = 1;
		cb.reach = std::max(a_settings.meshReach, 0.25f);
		cb.vertCount = vertCount;
		writeCB();

		// rebuild the triangle hash from this frame's skinned positions
		ID3D11Buffer* cbs[1] = { M.cb.Get() };
		context->CSSetConstantBuffers(4, 1, cbs);
		ID3D11ShaderResourceView* in[2] = { M.skinnedSRV.Get(), M.trisSRV.Get() };
		context->CSSetShaderResources(4, 2, in);
		ID3D11UnorderedAccessView* out[2] = { M.triHeadUAV.Get(), M.triNextUAV.Get() };
		context->CSSetUnorderedAccessViews(0, 2, out, nullptr);
		context->CSSetShader(M.csTriClear.Get(), nullptr, 0);
		context->Dispatch((Meshes::kHashSize + 255) / 256, 1, 1);
		context->CSSetShader(M.csTriBin.Get(), nullptr, 0);
		context->Dispatch((M.triCount + 255) / 256, 1, 1);
		ID3D11UnorderedAccessView* nullUAV[2] = {};
		context->CSSetUnorderedAccessViews(0, 2, nullUAV, nullptr);
		ID3D11ShaderResourceView* nullSRV[2] = {};
		context->CSSetShaderResources(4, 2, nullSRV);
		M.active = true;
	}

	void FluidRenderer::WritePbfConstants(const Settings& a_settings)
	{
		struct PbfCBData
		{
			float    h, h2, poly6, spiky;
			float    rho0, invRho0, relaxation, maxCorrection;
			float    scorrK, wdq, cohesionRate, viscosityRate;
			uint32_t hashMask, enabled, pad[2];
			float    anisoAmount, maxStretch, motionStretch, filmSpread;
			float    shapeBlend, renderScale, flattenWorld, flattenActors;
		} cb{};
		static_assert(sizeof(PbfCBData) == 96);

		// one neighbour radius for everything, from the largest particle size in use
		float maxRadius = 0.1f;
		{
			auto cfg = Config::Get();
			std::scoped_lock l(cfg->lock);
			for (auto& p : cfg->profiles) {
				maxRadius = std::max(maxRadius, p.particleSize);
			}
		}
		const float h = maxRadius * std::clamp(a_settings.pbfKernelScale, 2.0f, 8.0f);
		const float pi = 3.14159265f;
		cb.h = h;
		cb.h2 = h * h;
		cb.poly6 = 315.0f / (64.0f * pi * std::pow(h, 9.0f));
		cb.spiky = -45.0f / (pi * std::pow(h, 6.0f));
		auto poly6 = [&](float r2) {
			float d = cb.h2 - r2;
			return d > 0.0f ? cb.poly6 * d * d * d : 0.0f;
		};
		// rest density: what a particle feels sitting in a lattice at its natural spacing (h / 2)
		{
			const float d = h * 0.5f;
			float rho = 0.0f;
			for (int z = -2; z <= 2; ++z)
				for (int y = -2; y <= 2; ++y)
					for (int x = -2; x <= 2; ++x) {
						rho += poly6((x * x + y * y + z * z) * d * d);
					}
			cb.rho0 = rho;
			cb.invRho0 = rho > 0.0f ? 1.0f / rho : 1.0f;
		}
		cb.relaxation = 10.0f;
		cb.maxCorrection = maxRadius * 0.5f;
		cb.scorrK = 0.001f;
		cb.wdq = std::max(poly6(0.04f * cb.h2), 1e-12f);  // Poly6 at 0.2 h
		cb.cohesionRate = 30.0f;
		cb.viscosityRate = 0.5f;
		cb.hashMask = Pbf::kHashSize - 1;
		cb.enabled = (a_settings.pbfEnabled || classic.active) ? 1 : 0;
		cb.anisoAmount = std::clamp(a_settings.stretchAmount, 0.0f, 1.0f);
		cb.maxStretch = std::max(a_settings.maxStretch, 1.0f);
		cb.motionStretch = std::max(a_settings.motionStretch, 0.0f);
		cb.filmSpread = std::max(a_settings.filmSpread, 0.0f);
		cb.shapeBlend = std::clamp(a_settings.shapeSmoothing, 0.05f, 1.0f);
		cb.renderScale = std::clamp(a_settings.renderRadiusScale, 0.5f, 4.0f);
		cb.flattenWorld = a_settings.flattenWorldFilm ? 1.0f : 0.0f;
		cb.flattenActors = a_settings.flattenActorFilm ? 1.0f : 0.0f;

		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(context->Map(pbf.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
			std::memcpy(m.pData, &cb, sizeof(cb));
			context->Unmap(pbf.cb.Get(), 0);
		}
	}

	void FluidRenderer::RunClassic(const Settings& a_settings, float a_dt, uint32_t a_spawnCount, ID3D11ShaderResourceView* a_depth)
	{
		auto& C = classic;

		// one particle size and kernel for the whole pool (the largest profile's)
		float radius = 0.05f;
		{
			auto cfg = Config::Get();
			std::scoped_lock l(cfg->lock);
			for (auto& p : cfg->profiles) {
				radius = std::max(radius, p.particleSize);
			}
		}
		const float pi = 3.14159265f;
		const float h = radius * std::clamp(a_settings.pbfKernelScale, 2.0f, 8.0f);
		const float poly6c = 315.0f / (64.0f * pi * std::pow(h, 9.0f));
		const float spikyc = -45.0f / (pi * std::pow(h, 6.0f));
		auto poly6 = [&](float r2) {
			const float d = h * h - r2;
			return d > 0 ? poly6c * d * d * d : 0.0f;
		};
		float rho = 0.0f, grad2 = 0.0f;
		{
			const float spacing = radius * 2.0f;
			const int   n = static_cast<int>(std::ceil(h / spacing));
			for (int x = -n; x <= n; ++x)
				for (int y = -n; y <= n; ++y)
					for (int z = -n; z <= n; ++z) {
						const float r2 = spacing * spacing * static_cast<float>(x * x + y * y + z * z);
						rho += poly6(r2);
						const float r = std::sqrt(r2);
						if (r > 1e-5f && r < h) {
							const float g = spikyc * (h - r) * (h - r);
							grad2 += g * g;
						}
					}
		}

		const int   sub = std::clamp(a_settings.substeps, 1, 6);
		const float dt = a_dt / static_cast<float>(sub);

		ClassicCB cb{};
		cb.step[1] = -a_settings.worldGravity;
		cb.kernel[0] = h;
		cb.kernel[1] = h * h;
		cb.kernel[2] = poly6c;
		cb.kernel[3] = spikyc;
		cb.pbf[0] = rho;
		cb.pbf[1] = rho > 0.0f ? 1.0f / rho : 1.0f;
		cb.pbf[2] = rho > 0.0f ? grad2 / (rho * rho) : 1.0f;  // scaled per profile by stiffness
		cb.pbf2[0] = std::max(poly6(0.04f * h * h), 1e-20f);
		cb.pbf2[1] = radius;
		cb.pbf2[2] = -1e9f;  // no floor plane: the world comes from scene depth
		cb.counts[0] = capacity;
		cb.counts[1] = Pbf::kHashSize - 1;
		cb.counts[2] = static_cast<uint32_t>(std::clamp(C.colliderCount, 0, Colliders::kMaxColliders));
		cb.counts[3] = a_spawnCount;
		for (int i = 0; i < 3; ++i) {
			cb.camPos[i] = C.eye[i];
			cb.camRight[i] = C.camRight[i];
			cb.camUp[i] = C.camUp[i];
			cb.camFwd[i] = C.camFwd[i];
		}
		cb.limits[0] = 1200.0f;
		cb.limits[1] = radius * 0.5f;
		cb.limits[3] = std::max(a_settings.emitClearance, 0.0f);
		cb.depth2[2] = a_settings.depthCollision && a_depth ? 1.0f : 0.0f;
		cb.depth2[3] = a_settings.collisionThickness;
		cb.film[0] = std::clamp(a_settings.capsuleScale, 0.1f, 2.0f);
		cb.film[3] = radius * a_settings.surfaceOffset;
		cb.spring[2] = 0.15f;  // yield ratio
		cb.stable[3] = std::clamp(a_settings.surfaceTracking, 0.0f, 1.0f);
		const bool meshOn = meshes.active && a_settings.meshAttach;
		const UINT bodyCount = meshOn ? static_cast<UINT>(std::min<size_t>(BodyMesh::Bodies().size(), BodyMesh::kMaxBodies)) : 0u;
		cb.mesh[0] = static_cast<float>(bodyCount);
		cb.mesh[1] = bodyCount > 0 ? 1.0f : 0.0f;
		cb.mesh[2] = std::max(a_settings.meshAttachDistance, 0.5f);
		const bool meshChanged = meshes.generation != C.meshGeneration;
		C.meshGeneration = meshes.generation;
		cb.mesh[3] = meshChanged ? 1.0f : 0.0f;
		cb.mesh2[2] = a_settings.depthWorldOnly ? 1.0f : 0.0f;
		cb.mesh2[3] = std::max(a_settings.actorMargin, 0.0f);

		auto upload = [&](float a_stepDt) {
			cb.step[0] = a_stepDt;
			cb.step[3] = static_cast<float>(C.seed++ & 0xFFFFFF);
			D3D11_MAPPED_SUBRESOURCE m;
			if (SUCCEEDED(context->Map(C.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
				std::memcpy(m.pData, &cb, sizeof(cb));
				context->Unmap(C.cb.Get(), 0);
			}
		};

		ID3D11ShaderResourceView* srvs[11] = { C.collidersSRV.Get(), profileSRV.Get(), spawnSRV.Get(), a_depth,
			meshOn ? meshes.skinnedSRV.Get() : nullptr, meshOn ? meshes.trisSRV.Get() : nullptr,
			meshOn ? meshes.adjStartSRV.Get() : nullptr, meshOn ? meshes.adjListSRV.Get() : nullptr,
			meshOn ? C.bodiesSRV.Get() : nullptr, meshOn ? meshes.triHeadSRV.Get() : nullptr, meshOn ? meshes.triNextSRV.Get() : nullptr };
		context->CSSetShaderResources(0, 11, srvs);
		ID3D11UnorderedAccessView* uavs[8] = { C.particlesUAV.Get(), pbf.headUAV.Get(), pbf.nextUAV.Get(), pbf.scratchUAV.Get(),
			C.springsUAV.Get(), particleUAV.Get(), pbf.predUAV.Get(), nullptr };
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		ID3D11Buffer* cbs[1] = { C.cb.Get() };
		context->CSSetConstantBuffers(6, 1, cbs);
		ID3D11Buffer* frame[1] = { frameCB.Get() };
		context->CSSetConstantBuffers(0, 1, frame);
		ID3D11Buffer* meshCB[1] = { meshes.cb.Get() };
		context->CSSetConstantBuffers(4, 1, meshCB);

		const UINT pool = (capacity + 255) / 256;
		auto run = [&](int a_kernel, UINT a_groups) {
			context->CSSetShader(C.cs[a_kernel].Get(), nullptr, 0);
			context->Dispatch(a_groups, 1, 1);
		};

		upload(dt);
		if (C.needsClear) {
			run(kCClear, pool);
			C.needsClear = false;
		}
		if (a_spawnCount > 0) {
			run(kCSpawn, (a_spawnCount + 63) / 64);
		}
		if (dt > 0.0f) {
			const int iterations = std::clamp(a_settings.classicIterations, 1, 6);
			for (int i = 0; i < sub; ++i) {
				if (i > 0) {
					cb.mesh[3] = 0.0f;  // stale-mesh re-placement only on the first substep
					upload(dt);
				}
				run(kCPredict, pool);
				run(kCGridClear, (Pbf::kHashSize + 255) / 256);
				run(kCGridBuild, pool);
				run(kCSpringUpdate, pool);
				for (int it = 0; it < iterations; ++it) {
					run(kCLambda, pool);
					run(kCDelta, pool);
					run(kCApply, pool);
					run(kCSpringSolve, pool);
					run(kCApply, pool);
				}
				run(kCVelocity, pool);
				run(kCMeshResolve, (capacity + 63) / 64);
				run(kCViscosity, pool);
				run(kCApplyVelocity, pool);
			}
		}
		run(kCExport, pool);

		ID3D11UnorderedAccessView* nullUAV[8] = {};
		context->CSSetUnorderedAccessViews(0, 8, nullUAV, nullptr);
		ID3D11ShaderResourceView* nullSRV[11] = {};
		context->CSSetShaderResources(0, 11, nullSRV);
	}

	bool FluidRenderer::EnsureCoat(UINT a_tileRes)
	{
		auto& C = coat;
		if (C.aTex && C.tileRes == a_tileRes) {
			return true;
		}
		C.aTex.Reset(), C.bTex.Reset(), C.aTmp.Reset(), C.bTmp.Reset(), C.aOut.Reset(), C.bOut.Reset(), C.wetTex.Reset(), C.gravTex.Reset();
		C.aRTV.Reset(), C.bRTV.Reset(), C.gravRTV.Reset();
		C.aSRV.Reset(), C.bSRV.Reset(), C.aTmpSRV.Reset(), C.bTmpSRV.Reset(), C.aOutSRV.Reset(), C.bOutSRV.Reset(), C.wetSRV.Reset(), C.gravSRV.Reset();
		C.aUAV.Reset(), C.bUAV.Reset(), C.aTmpUAV.Reset(), C.bTmpUAV.Reset(), C.aOutUAV.Reset(), C.bOutUAV.Reset(), C.wetUAV.Reset(), C.gravUAV.Reset();
		C.drawA = C.drawB = nullptr;
		C.tileRes = 0;
		const UINT size = a_tileRes * Coat::kTiles;
		auto make = [&](DXGI_FORMAT a_fmt, bool a_rt, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11RenderTargetView>* rtv,
						ComPtr<ID3D11ShaderResourceView>& srv, ComPtr<ID3D11UnorderedAccessView>& uav) -> bool {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = td.Height = size;
			td.MipLevels = td.ArraySize = 1;
			td.Format = a_fmt;
			td.SampleDesc = { 1, 0 };
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | (a_rt ? D3D11_BIND_RENDER_TARGET : 0);
			return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &t)) &&
			       (!rtv || SUCCEEDED(device->CreateRenderTargetView(t.Get(), nullptr, rtv->GetAddressOf()))) &&
			       SUCCEEDED(device->CreateShaderResourceView(t.Get(), nullptr, &srv)) &&
			       SUCCEEDED(device->CreateUnorderedAccessView(t.Get(), nullptr, &uav));
		};
		bool ok = make(DXGI_FORMAT_R16G16B16A16_FLOAT, true, C.aTex, &C.aRTV, C.aSRV, C.aUAV) &&
		          make(DXGI_FORMAT_R16G16B16A16_FLOAT, true, C.bTex, &C.bRTV, C.bSRV, C.bUAV) &&
		          make(DXGI_FORMAT_R16G16B16A16_FLOAT, false, C.aTmp, nullptr, C.aTmpSRV, C.aTmpUAV) &&
		          make(DXGI_FORMAT_R16G16B16A16_FLOAT, false, C.bTmp, nullptr, C.bTmpSRV, C.bTmpUAV) &&
		          make(DXGI_FORMAT_R16G16B16A16_FLOAT, false, C.aOut, nullptr, C.aOutSRV, C.aOutUAV) &&
		          make(DXGI_FORMAT_R16G16B16A16_FLOAT, true, C.gravTex, &C.gravRTV, C.gravSRV, C.gravUAV) &&
		          make(DXGI_FORMAT_R16G16B16A16_FLOAT, false, C.bOut, nullptr, C.bOutSRV, C.bOutUAV) &&
		          make(DXGI_FORMAT_R32_FLOAT, false, C.wetTex, nullptr, C.wetSRV, C.wetUAV);  // read-write in place: R32
		if (!C.cb) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = 144;
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			ok = ok && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &C.cb));
		}
		if (!C.addBlend) {
			D3D11_BLEND_DESC add{};
			add.RenderTarget[0].BlendEnable = TRUE;
			add.RenderTarget[0].SrcBlend = add.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
			add.RenderTarget[0].SrcBlendAlpha = add.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
			add.RenderTarget[0].BlendOp = add.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
			add.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			ok = ok && SUCCEEDED(device->CreateBlendState(&add, &C.addBlend));  // applies to both targets
			D3D11_BLEND_DESC cb{};
			cb.RenderTarget[0].BlendEnable = TRUE;
			cb.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
			cb.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			cb.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
			cb.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
			cb.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
			cb.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
			cb.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
			ok = ok && SUCCEEDED(device->CreateBlendState(&cb, &C.coatBlend));
			D3D11_BLEND_DESC mv = cb;
			mv.IndependentBlendEnable = TRUE;
			mv.RenderTarget[1].BlendEnable = FALSE;
			mv.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
			ok = ok && SUCCEEDED(device->CreateBlendState(&mv, &C.coatBlendMV));
			D3D11_BLEND_DESC fade{};  // dest * blend factor: the whole atlas fades
			fade.RenderTarget[0].BlendEnable = TRUE;
			fade.RenderTarget[0].SrcBlend = fade.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
			fade.RenderTarget[0].DestBlend = fade.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
			fade.RenderTarget[0].BlendOp = fade.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
			fade.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			ok = ok && SUCCEEDED(device->CreateBlendState(&fade, &C.fadeBlend));
		}
		if (!ok) {
			logger::error("coating atlas ({0}x{0}) failed to create", size);
			C.aTex.Reset();
			return false;
		}
		C.tileRes = a_tileRes;
		C.clearWet = true;
		{
			const float zero[4] = {};
			context->ClearRenderTargetView(C.aRTV.Get(), zero);
			context->ClearRenderTargetView(C.bRTV.Get(), zero);
		}
		logger::info("coating atlas {0}x{0} ({1} px per body)", size, a_tileRes);
		return true;
	}

	void FluidRenderer::UpdateCoat(const Settings& a_settings, float a_dt)
	{
		auto& C = coat;
		auto& M = meshes;
		C.updated = false;
		const float bf[4] = {};
		ID3D11UnorderedAccessView* nullUAV[1] = {};
		ID3D11ShaderResourceView*  nullSRV[16] = {};

		const UINT bodyCount = static_cast<UINT>(std::min<size_t>(BodyMesh::Bodies().size(), Coat::kTiles * Coat::kTiles));
		const bool coatOn = a_settings.coat.enabled && C.shadersOk && M.active && C.uv && C.bodies && C.prev && bodyCount > 0 && M.triCount > 0 &&
		                    EnsureCoat(static_cast<UINT>(std::clamp(a_settings.coat.resolution, 128, 1024)));
		if (coatOn) {
			const UINT tileRes = C.tileRes;
			const UINT size = tileRes * Coat::kTiles;

			// normals buffer follows the vertex count
			if (C.normalsCapacity < M.vertCapacity || !C.normals) {
				C.normals.Reset(), C.normalsSRV.Reset(), C.normalsUAV.Reset();
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = 16 * M.vertCapacity;
				bd.StructureByteStride = 16;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
				sv.Format = DXGI_FORMAT_UNKNOWN;
				sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sv.Buffer.NumElements = M.vertCapacity;
				D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
				uv.Format = DXGI_FORMAT_UNKNOWN;
				uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uv.Buffer.NumElements = M.vertCapacity;
				if (SUCCEEDED(device->CreateBuffer(&bd, nullptr, &C.normals)) && SUCCEEDED(device->CreateShaderResourceView(C.normals.Get(), &sv, &C.normalsSRV)) &&
					SUCCEEDED(device->CreateUnorderedAccessView(C.normals.Get(), &uv, &C.normalsUAV))) {
					C.normalsCapacity = M.vertCapacity;
				} else {
					C.normals.Reset();
				}
			}

			WriteCoatCB(a_settings, 1.0f, 1.0f, 0);
			ID3D11Buffer* cbs[6] = { frameCB.Get(), g_drawCB.Get(), nullptr, nullptr, M.cb.Get(), C.cb.Get() };
			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->CSSetConstantBuffers(0, 6, cbs);
			context->VSSetConstantBuffers(0, 6, cbs);
			context->PSSetConstantBuffers(0, 6, cbs);
			const UINT gx = (size + 7) / 8;

			// a new body layout re-deals the tiles: what was painted belongs to the old one
			if (C.clearWet) {
				const float zero[4] = {};
				context->ClearRenderTargetView(C.aRTV.Get(), zero);
				context->ClearRenderTargetView(C.bRTV.Get(), zero);
				context->ClearUnorderedAccessViewFloat(C.wetUAV.Get(), zero);
				C.clearWet = false;
			}

			// 1. smooth vertex normals from this frame's skinned positions
			if (C.normals) {
				ID3D11ShaderResourceView* in[7] = { M.skinnedSRV.Get(), M.trisSRV.Get(), nullptr, nullptr, nullptr, M.adjStartSRV.Get(), M.adjListSRV.Get() };
				context->CSSetShaderResources(4, 7, in);
				ID3D11UnorderedAccessView* out[1] = { C.normalsUAV.Get() };
				context->CSSetUnorderedAccessViews(0, 1, out, nullptr);
				context->CSSetShader(C.csNormals.Get(), nullptr, 0);
				context->Dispatch((M.vertCount + 255) / 256, 1, 1);
				context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
				context->CSSetShaderResources(4, 7, nullSRV);
			}

			ID3D11RenderTargetView* rts[2] = { C.aRTV.Get(), C.bRTV.Get() };
			context->OMSetRenderTargets(2, rts, nullptr);
			context->OMSetDepthStencilState(surface.noDepth.Get(), 0);
			context->RSSetState(rasterState.Get());
			D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1 };
			context->RSSetViewports(1, &vp);
			context->IASetInputLayout(nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->GSSetShader(nullptr, nullptr, 0);
			context->HSSetShader(nullptr, nullptr, 0);
			context->DSSetShader(nullptr, nullptr, 0);

			// 2. the coating soaks in / dries: everything fades a little
			if (a_dt > 0.0f) {
				const float k = std::exp(-a_dt / std::max(a_settings.coat.fadeTime, 0.5f));
				const float factor[4] = { k, k, k, k };
				context->OMSetBlendState(C.fadeBlend.Get(), factor, 0xFFFFFFFF);
				context->VSSetShader(C.vsFade.Get(), nullptr, 0);
				context->PSSetShader(C.psFade.Get(), nullptr, 0);
				context->Draw(3, 0);
			}

			// 3. what hit skin this frame adds its volume where it landed (once: it's removed below)
			{
				context->OMSetBlendState(C.addBlend.Get(), bf, 0xFFFFFFFF);
				ID3D11ShaderResourceView* vin[8] = { particleSRV.Get(), profileSRV.Get(), nullptr, nullptr, M.skinnedSRV.Get(), M.trisSRV.Get(), C.uvSRV.Get(), C.bodiesSRV.Get() };
				context->VSSetShaderResources(0, 8, vin);
				context->VSSetShader(C.vsDeposit.Get(), nullptr, 0);
				context->PSSetShader(C.psDeposit.Get(), nullptr, 0);
				context->Draw(capacity * 6, 0);
				context->VSSetShaderResources(0, 8, nullSRV);
			}
			context->OMSetRenderTargets(0, nullptr, nullptr);

			// 3b. running fluid: gravity map from the posed bodies, then excess fluid runs downhill
			if (a_settings.coat.flow && C.csFlow && C.vsGrav && C.psGrav && a_dt > 0.0f) {
				const float zero[4] = {};
				context->ClearRenderTargetView(C.gravRTV.Get(), zero);
				ID3D11RenderTargetView* grt[1] = { C.gravRTV.Get() };
				context->OMSetRenderTargets(1, grt, nullptr);
				context->OMSetBlendState(nullptr, bf, 0xFFFFFFFF);
				ID3D11ShaderResourceView* vin[8] = { nullptr, nullptr, nullptr, nullptr, M.skinnedSRV.Get(), M.trisSRV.Get(), C.uvSRV.Get(), C.bodiesSRV.Get() };
				context->VSSetShaderResources(0, 8, vin);
				context->VSSetShader(C.vsGrav.Get(), nullptr, 0);
				context->PSSetShader(C.psGrav.Get(), nullptr, 0);
				context->Draw(M.triCount * 3, 0);
				context->OMSetRenderTargets(0, nullptr, nullptr);
				context->VSSetShaderResources(0, 8, nullSRV);

				ID3D11ShaderResourceView* fin[3] = { C.gravSRV.Get(), C.aSRV.Get(), C.bSRV.Get() };
				context->CSSetShaderResources(16, 3, fin);
				ID3D11UnorderedAccessView* fout[2] = { C.aTmpUAV.Get(), C.bTmpUAV.Get() };
				context->CSSetUnorderedAccessViews(0, 2, fout, nullptr);
				ID3D11SamplerState* samplers[1] = { linearSampler.Get() };
				context->CSSetSamplers(0, 1, samplers);
				context->CSSetShader(C.csFlow.Get(), nullptr, 0);
				context->Dispatch(gx, gx, 1);
				ID3D11UnorderedAccessView* nullUAV2[2] = {};
				context->CSSetUnorderedAccessViews(0, 2, nullUAV2, nullptr);
				context->CSSetShaderResources(16, 3, nullSRV);
				context->CopyResource(C.aTex.Get(), C.aTmp.Get());
				context->CopyResource(C.bTex.Get(), C.bTmp.Get());
			}

			// 4. a softened copy to draw (the stored coverage itself doesn't keep spreading)
			C.drawA = C.aSRV.Get();
			C.drawB = C.bSRV.Get();
			if (a_settings.coat.blur > 0.01f) {
				context->CSSetShader(C.csBlur.Get(), nullptr, 0);
				auto pass = [&](ID3D11ShaderResourceView* a_in, ID3D11UnorderedAccessView* a_out, uint32_t a_axis) {
					WriteCoatCB(a_settings, 1.0f, 1.0f, a_axis);
					context->CSSetShaderResources(8, 1, &a_in);
					context->CSSetUnorderedAccessViews(0, 1, &a_out, nullptr);
					context->Dispatch(gx, gx, 1);
					context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
					context->CSSetShaderResources(8, 1, nullSRV);
				};
				pass(C.aSRV.Get(), C.aTmpUAV.Get(), 0);
				pass(C.aTmpSRV.Get(), C.aOutUAV.Get(), 1);
				pass(C.bSRV.Get(), C.bTmpUAV.Get(), 0);
				pass(C.bTmpSRV.Get(), C.bOutUAV.Get(), 1);
				C.drawA = C.aOutSRV.Get();
				C.drawB = C.bOutSRV.Get();
			}

			// 5. wet trace where fluid is or has been
			{
				ID3D11ShaderResourceView*  in[1] = { C.drawA };
				ID3D11UnorderedAccessView* out[1] = { C.wetUAV.Get() };
				context->CSSetShaderResources(8, 1, in);
				context->CSSetUnorderedAccessViews(0, 1, out, nullptr);
				context->CSSetShader(C.csWet.Get(), nullptr, 0);
				context->Dispatch(gx, gx, 1);
				context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
				context->CSSetShaderResources(8, 1, nullSRV);
			}
			C.updated = true;
		}

		// 6. nothing stays stuck as a particle: whatever hit a body or the world this frame is removed
		if (C.csKill) {
			ID3D11Buffer* frame[1] = { frameCB.Get() };
			context->CSSetConstantBuffers(0, 1, frame);
			ID3D11UnorderedAccessView* out[1] = { particleUAV.Get() };
			context->CSSetUnorderedAccessViews(0, 1, out, nullptr);
			context->CSSetShader(C.csKill.Get(), nullptr, 0);
			context->Dispatch((capacity + 255) / 256, 1, 1);
			context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
		}
	}

	void FluidRenderer::WriteCoatCB(const Settings& a_settings, float a_resX, float a_resY, uint32_t a_blurAxis)
	{
		struct CoatCBData
		{
			float    atlasTiles, tileRes, spread, wetTime;
			float    wetDarken, wetGloss, coatOffset, fluidOpacity;
			float    bumpScale, depthSlack, resScale[2];
			uint32_t bodyCount;
			float    specStrength, blurRadius;
			uint32_t blurAxis;
			float    fullHeight, brightness, streakTime, streakMax;
			float    camRight[4], camUp[4];
			float    parallax[4];
			float    flow[4];
		} cb{};
		static_assert(sizeof(CoatCBData) == 144);
		cb.flow[0] = std::max(a_settings.coat.flowSpeed, 0.0f);
		cb.flow[1] = std::clamp(a_settings.coat.flowHold, 0.01f, 4.0f);
		cb.flow[2] = (a_settings.coat.flow && coat.csFlow && coat.vsGrav && coat.psGrav) ? 1.0f : 0.0f;
		cb.streakTime = std::clamp(a_settings.coat.streakTime, 0.0f, 0.5f);
		cb.streakMax = std::max(a_settings.coat.streakMax, 0.1f);
		cb.parallax[0] = std::max(a_settings.coat.heightScale, 0.0f);
		cb.parallax[1] = static_cast<float>(std::clamp(a_settings.coat.parallaxSteps, 4, 32));
		cb.parallax[2] = std::clamp(a_settings.coat.selfShadow, 0.0f, 1.0f);
		cb.parallax[3] = a_settings.coat.parallax ? 1.0f : 0.0f;
		const auto& c = a_settings.coat;
		cb.atlasTiles = static_cast<float>(Coat::kTiles);
		cb.tileRes = static_cast<float>(coat.tileRes);
		cb.spread = std::max(c.spread, 0.5f);
		cb.wetTime = std::max(c.wetTime, 0.1f);
		cb.wetDarken = std::clamp(c.wetDarken, 0.0f, 1.0f);
		cb.wetGloss = std::clamp(c.wetGloss, 0.0f, 1.0f);
		cb.coatOffset = std::max(c.offset, 0.0f);
		cb.fluidOpacity = std::max(c.opacity, 0.0f);
		cb.bumpScale = std::max(c.bump, 0.0f);
		cb.depthSlack = std::max(c.depthSlack, 0.1f);
		cb.resScale[0] = a_resX;
		cb.resScale[1] = a_resY;
		cb.bodyCount = static_cast<uint32_t>(std::min<size_t>(BodyMesh::Bodies().size(), Coat::kTiles * Coat::kTiles));
		cb.specStrength = std::max(c.specular, 0.0f);
		cb.blurRadius = std::max(c.blur, 0.0f);
		cb.blurAxis = a_blurAxis;
		cb.fullHeight = std::max(c.fullHeight, 0.01f);
		cb.brightness = std::max(c.brightness, 0.0f);
		{
			// camera basis from the drawing matrix's inverse: screen right / up in world space
			Matrix inv = curDrawVP.Invert();
			auto toRel = [&](float x, float y) {
				Vector4 v = Vector4::Transform(Vector4(x, y, 0.5f, 1.0f), inv);
				return Vector3(v.x / v.w, v.y / v.w, v.z / v.w);
			};
			Vector3 o = toRel(0, 0), r = toRel(0.1f, 0) - o, u = toRel(0, 0.1f) - o;
			r.Normalize();
			u.Normalize();
			cb.camRight[0] = r.x, cb.camRight[1] = r.y, cb.camRight[2] = r.z;
			cb.camUp[0] = u.x, cb.camUp[1] = u.y, cb.camUp[2] = u.z;
		}
		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(context->Map(coat.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
			std::memcpy(m.pData, &cb, sizeof(cb));
			context->Unmap(coat.cb.Get(), 0);
		}
	}

	bool FluidRenderer::RenderCoat(ID3D11RenderTargetView* a_target, ID3D11RenderTargetView* a_motionVectors, const Settings& a_settings,
		ID3D11ShaderResourceView* a_sceneDepth, float a_resX, float a_resY)
	{
		auto& C = coat;
		auto& M = meshes;
		C.active = false;
		if (!C.updated || !C.drawA || !C.drawB || !C.normals || !M.active) {
			return false;
		}
		WriteCoatCB(a_settings, a_resX, a_resY, 0);
		ID3D11Buffer*             cbs[6] = { frameCB.Get(), g_drawCB.Get(), nullptr, nullptr, M.cb.Get(), C.cb.Get() };
		ID3D11ShaderResourceView* nullSRV[16] = {};
		const float               bf[4] = {};
		context->VSSetConstantBuffers(0, 6, cbs);
		context->PSSetConstantBuffers(0, 6, cbs);

		// the coating, over the skinned body triangles, into the scene (+ motion vectors)
		if (a_motionVectors) {
			ID3D11RenderTargetView* outs[2] = { a_target, a_motionVectors };
			context->OMSetRenderTargets(2, outs, nullptr);
			context->OMSetBlendState(C.coatBlendMV.Get(), bf, 0xFFFFFFFF);
		} else {
			context->OMSetRenderTargets(1, &a_target, nullptr);
			context->OMSetBlendState(C.coatBlend.Get(), bf, 0xFFFFFFFF);
		}
		context->OMSetDepthStencilState(surface.noDepth.Get(), 0);
		context->RSSetState(rasterState.Get());
		D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(sceneCopyDesc.Width) * a_resX, static_cast<float>(sceneCopyDesc.Height) * a_resY, 0, 1 };
		context->RSSetViewports(1, &vp);
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->GSSetShader(nullptr, nullptr, 0);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		ID3D11ShaderResourceView* srv[16] = { nullptr, profileSRV.Get(), a_sceneDepth, sceneCopySRV.Get(), M.skinnedSRV.Get(), M.trisSRV.Get(),
			C.uvSRV.Get(), C.bodiesSRV.Get(), nullptr, nullptr, nullptr, C.prevSRV.Get(), C.normalsSRV.Get(), C.drawA, C.drawB, C.wetSRV.Get() };
		context->VSSetShaderResources(0, 16, srv);
		context->PSSetShaderResources(0, 16, srv);
		ID3D11SamplerState* samplers[1] = { linearSampler.Get() };
		context->PSSetSamplers(0, 1, samplers);
		context->VSSetShader(C.vsCoat.Get(), nullptr, 0);
		context->PSSetShader(C.psCoat.Get(), nullptr, 0);
		context->Draw(M.triCount * 3, 0);
		context->OMSetRenderTargets(0, nullptr, nullptr);
		context->VSSetShaderResources(0, 16, nullSRV);
		context->PSSetShaderResources(0, 16, nullSRV);
		C.active = true;
		return true;
	}
}
