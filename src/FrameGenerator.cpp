#include "FrameGenerator.h"
#include "RealVendor.h"
#include "WaveMatrix.h"
#include "D3D12OnVk.h"
#include "Log.h"
#include "NetworkPort.h"
#include "Plugin.h"
#include "Util.h"

#include <DirectXMath.h>

#include <cmath>
#include <numbers>
#include <string>
#include <utility>

using namespace DirectX;

// States of the DLSSG resources when EvaluateFeature is called (same as dlssg-to-fsr3 assumes)
constexpr auto BackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto InputState = D3D12_RESOURCE_STATE_COPY_DEST; // depth, mvecs, hudless
constexpr auto OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

// What XeFG wants for its inputs, our copies always rest in this state
constexpr auto XeFGInputState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// XeFG's default network. libxess_fg.dll doesn't ship its multi frame variant (16), which Init would switch to
constexpr int32_t XeFGModel = 18;

// XeFG's XMX network, which it only picks itself on Intel GPUs with XMX
constexpr int32_t XeFGXmxModel = 17;

FrameGenerator::Context::~Context()
{
	if (handle)
	{
		const auto result = XeFG::Destroy(handle);
		if (logLifecycle && result == XEFGD_RESULT_SUCCESS)
			Log::Info("Vulkan feature {} XeFG context destroyed", featureId);
		if (result != XEFGD_RESULT_SUCCESS)
		{
			if (logLifecycle)
				Log::Warn("Vulkan feature {} XeFG Destroy returned {}", featureId, result);
			else
				Log::Warn("XeFG Destroy error: {}", result);
		}
	}
}

FrameGenerator::~FrameGenerator()
{
	if (vulkan)
	{
		context.reset();
		Log::Info("Vulkan feature {} generator destroyed after {} evaluations (interpolated {}, fallbacks: no context {}, "
			"no pair {}, XeFG warning {}, failed {}, interpolation disabled {})", featureId, evaluationCount,
			interpolatedCount, noContextFallbackCount, missingPairFallbackCount, warningFallbackCount, failedCount,
			interpolationDisabledCount);
	}
}

void FrameGenerator::OnVulkanFeatureRelease(uint64_t retireDelay)
{
	if (!vulkan)
		return;

	if (lastEvaluationTime)
		Log::Info("Vulkan feature {} released after {} evaluations; last Evaluate was {} ms ago; retiring generator for "
			"{} evaluations", featureId, evaluationCount, GetTickCount64() - lastEvaluationTime, retireDelay);
	else
		Log::Info("Vulkan feature {} released without an Evaluate call; retiring generator for {} evaluations", featureId,
			retireDelay);
}

void FrameGenerator::MarkVulkanTransition(const char* reason)
{
	if (!vulkan)
		return;

	diagnosticEvaluations = 3;
	Log::Info("Vulkan feature {} diagnostic window: {}", featureId, reason);
}

void FrameGenerator::BeginVulkanEvaluation(const NGXParameter& params)
{
	if (!vulkan)
		return;

	const auto now = GetTickCount64();
	if (lastEvaluationTime && now - lastEvaluationTime >= 1000)
		Log::Info("Vulkan feature {} Evaluate resumed after {} ms without evaluations", featureId,
			now - lastEvaluationTime);
	lastEvaluationTime = now;
	++evaluationCount;

	const auto multiFrameCount = params.GetOr<uint32_t>("DLSSG.MultiFrameCount", 1);
	currentMultiFrameIndex = params.GetOr<uint32_t>("DLSSG.MultiFrameIndex", 1);
	const auto enableInterp = params.GetOr<uint32_t>("DLSSG.EnableInterp", 1);
	const auto reset = params.GetOr<uint32_t>("DLSSG.Reset", 0);
	if (!hasVulkanEvaluation)
		MarkVulkanTransition("first Evaluate after feature creation");
	else if (multiFrameCount != lastMultiFrameCount || enableInterp != lastEnableInterp || (reset && !lastReset))
		MarkVulkanTransition("multiplier, interpolation, or reset transition");

	lastMultiFrameCount = multiFrameCount;
	lastEnableInterp = enableInterp;
	lastReset = reset;
	hasVulkanEvaluation = true;
}

void FrameGenerator::LogVulkanEvaluation(const char* outcome, bool pairValid)
{
	if (!vulkan || !diagnosticEvaluations)
		return;

	const auto count = std::clamp(lastMultiFrameCount, 1u, MaxFrames);
	Log::Info("Vulkan feature {} eval {}: raw MultiFrameCount={}, MultiFrameIndex={}, multiplier={}x, "
		"EnableInterp={}, Reset={}, capturedPairValid={}, outcome={}", featureId, evaluationCount,
		lastMultiFrameCount, currentMultiFrameIndex, count + 1, lastEnableInterp, lastReset, pairValid, outcome);
	--diagnosticEvaluations;
}

void FrameGenerator::RecordVulkanOutcome(InterpolateResult result, bool pairValid)
{
	if (!vulkan)
		return;

	const char* outcome = "real-frame copy fallback: unknown";
	switch (result)
	{
	case InterpolateResult::Interpolated:
		++interpolatedCount;
		outcome = "XeFG Execute returned success; interpolation command recording accepted (GPU completion/presentation unverified)";
		break;
	case InterpolateResult::NoContext:
		++noContextFallbackCount;
		outcome = "real-frame copy fallback: no context";
		break;
	case InterpolateResult::MissingPair:
		++missingPairFallbackCount;
		outcome = "real-frame copy fallback: no valid captured pair";
		break;
	case InterpolateResult::Warning:
		++warningFallbackCount;
		outcome = "real-frame copy fallback: XeFG warning";
		break;
	case InterpolateResult::Failed:
		++failedCount;
		outcome = "real-frame copy fallback: XeFG failure";
		break;
	}

	LogVulkanEvaluation(outcome, pairValid);
	if (evaluationCount % 300 == 0)
		Log::Info("Vulkan feature {} aggregate at eval {}: Execute-recorded {}, real-frame fallbacks [no context {}, "
			"missing pair {}, XeFG warning {}, failed {}], interpolation-disabled {}", featureId, evaluationCount,
			interpolatedCount, noContextFallbackCount, missingPairFallbackCount, warningFallbackCount, failedCount,
			interpolationDisabledCount);
}

static void XeFGLogCallback(const char* message, xefgd_logging_level_t level, void*)
{
	switch (level)
	{
	case XEFGD_LOGGING_LEVEL_ERROR:
		Log::Error("XeFG: {}", message);
		break;
	case XEFGD_LOGGING_LEVEL_WARNING:
		Log::Warn("XeFG: {}", message);
		break;
	default:
		Log::Info("XeFG: {}", message);
		break;
	}
}

static ComPtr<ID3D12Resource> CreateTexture(ID3D12Device* device, D3D12_RESOURCE_DESC desc,
	D3D12_RESOURCE_STATES state, const wchar_t* name)
{
	ComPtr<ID3D12Resource> texture;
	D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };

	if (HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
		IID_PPV_ARGS(&texture));
		FAILED(hr))
	{
		Log::Error("CreateCommittedResource error: {:X}", (uint32_t)hr);
		return nullptr;
	}

	texture->SetName(name);
	return texture;
}

// Depth copies become plain color textures where the format allows, anything can read those through SRVs
static void MakeReadableDepth(D3D12_RESOURCE_DESC& desc)
{
	switch (desc.Format)
	{
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_D16_UNORM:
		desc.Format = TypedFormat(desc.Format);
		desc.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		break;
	default:
		break;
	}
}

// Copies source into copy, (re)created when the source changes, the copy is left in XeFGInputState
static bool Capture(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, ID3D12Resource* source,
	D3D12_RESOURCE_STATES sourceState, ComPtr<ID3D12Resource>& copy, bool isDepth = false)
{
	if (!source)
	{
		copy.Reset();
		return false;
	}

	auto desc = source->GetDesc();
	desc.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

	if (isDepth)
		MakeReadableDepth(desc);

	if (copy)
	{
		auto copyDesc = copy->GetDesc();

		// The old one can still be in use by the GPU
		if (copyDesc.Width != desc.Width || copyDesc.Height != desc.Height || copyDesc.Format != desc.Format ||
			copyDesc.Flags != desc.Flags)
		{
			DeferredDestroy::Add(std::make_shared<ComPtr<ID3D12Resource>>(std::move(copy)));
		}
	}

	if (!copy)
		copy = CreateTexture(device, desc, XeFGInputState, L"dlssg-to-xefg input copy");

	if (!copy)
		return false;

	Copy(cmdList, copy.Get(), XeFGInputState, source, sourceState);
	return true;
}

// Pixels of the progress bar's filled and empty parts in a format, false for the ones it isn't drawn in. The grays
// are the same in any channel order
static bool BarPixels(DXGI_FORMAT format, uint32_t& size, uint64_t& filled, uint64_t& empty)
{
	switch (TypedFormat(format))
	{
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
		size = 4, filled = 0xFFEBEBEB, empty = 0xFF282828;
		return true;
	case DXGI_FORMAT_R10G10B10A2_UNORM:
		size = 4, filled = 3u << 30 | 0x300u << 20 | 0x300u << 10 | 0x300u, empty = 3u << 30 | 0xC0u << 20 | 0xC0u << 10 | 0xC0u;
		return true;
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		// Halves: 0.9, 0.15, alpha 1
		size = 8, filled = 0x3C00ull << 48 | 0x3B33ull << 32 | 0x3B33ull << 16 | 0x3B33, empty = 0x3C00ull << 48 | 0x30CDull << 32 | 0x30CDull << 16 | 0x30CD;
		return true;
	default:
		return false;
	}
}

// A strip at the bottom left of target, a fifth of its width, done / total of it filled. It's copied from a small texture
// that has both parts: copies work on any output format and state the outputs are in
void FrameGenerator::DrawProgressBar(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target, uint32_t done, uint32_t total)
{
	const auto desc = target->GetDesc();
	uint32_t pixelSize;
	uint64_t filled, empty;
	if (!total || !BarPixels(desc.Format, pixelSize, filled, empty))
		return;

	const uint32_t thickness = std::max(4u, desc.Height / 180), width = std::max(16u, uint32_t(desc.Width / 5));
	const uint32_t margin = thickness * 2;
	if (width + margin > desc.Width || 2 * thickness + margin > desc.Height)
		return;

	if (!bar.strip || bar.format != desc.Format || bar.width != width || bar.thickness != thickness)
	{
		if (bar.strip)
			DeferredDestroy::Add(std::make_shared<ComPtr<ID3D12Resource>>(std::move(bar.strip)));

		D3D12_RESOURCE_DESC stripDesc{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, 2 * thickness, 1, 1, desc.Format, { 1, 0 },
			D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE };
		auto strip = CreateTexture(device.Get(), stripDesc, D3D12_RESOURCE_STATE_COPY_DEST, L"dlssg-to-xefg progress bar");
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
		UINT64 bytes = 0;
		device->GetCopyableFootprints(&stripDesc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);

		ComPtr<ID3D12Resource> upload;
		D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_UPLOAD };
		D3D12_RESOURCE_DESC bufferDesc{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
			D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
		uint8_t* data = nullptr;
		if (!strip || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) || FAILED(upload->Map(0, nullptr, (void**)&data)))
			return;

		for (uint32_t y = 0; y < 2 * thickness; y++)
			for (uint32_t x = 0; x < width; x++)
				memcpy(data + footprint.Footprint.RowPitch * y + x * pixelSize, y < thickness ? &filled : &empty, pixelSize);
		upload->Unmap(0, nullptr);

		D3D12_TEXTURE_COPY_LOCATION destination{ strip.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
		D3D12_TEXTURE_COPY_LOCATION source{ upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
		source.PlacedFootprint = footprint;
		cmdList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
		Barrier(cmdList, strip.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		DeferredDestroy::Add(std::make_shared<ComPtr<ID3D12Resource>>(std::move(upload)));

		bar = { std::move(strip), desc.Format, width, thickness };
	}

	const uint32_t filledWidth = uint32_t(uint64_t(width) * std::min(done, total) / total);
	const uint32_t x = margin, y = uint32_t(desc.Height) - margin - thickness;
	D3D12_TEXTURE_COPY_LOCATION destination{ target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	D3D12_TEXTURE_COPY_LOCATION source{ bar.strip.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	Barrier(cmdList, target, OutputState, D3D12_RESOURCE_STATE_COPY_DEST);

	if (filledWidth)
	{
		D3D12_BOX box{ 0, 0, 0, filledWidth, thickness, 1 };
		cmdList->CopyTextureRegion(&destination, x, y, 0, &source, &box);
	}

	if (filledWidth < width)
	{
		D3D12_BOX box{ filledWidth, thickness, 0, width, 2 * thickness, 1 };
		cmdList->CopyTextureRegion(&destination, x + filledWidth, y, 0, &source, &box);
	}

	Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_DEST, OutputState);
}

static xefgd_resource_t Subrect(const NGXParameter& params, const char* name, ID3D12Resource* resource)
{
	auto key = [name](const char* field) { return std::format("DLSSG.{}Subrect{}", name, field); };

	xefgd_resource_t subrect{};
	subrect.base = { params.GetOr<uint32_t>(key("BaseX").c_str(), 0), params.GetOr<uint32_t>(key("BaseY").c_str(), 0) };
	subrect.size = { params.GetOr<uint32_t>(key("Width").c_str(), 0), params.GetOr<uint32_t>(key("Height").c_str(), 0) };

	if (subrect.size.x == 0 || subrect.size.y == 0)
	{
		auto desc = resource->GetDesc();
		subrect.base = {};
		subrect.size = { (uint32_t)desc.Width, desc.Height };
	}

	return subrect;
}

static XMFLOAT3 GetVector(const NGXParameter& params, const char* name)
{
	auto key = [name](const char* axis) { return std::format("DLSSG.{}{}", name, axis); };
	return { params.GetOr(key("X").c_str(), 0.0f), params.GetOr(key("Y").c_str(), 0.0f),
			 params.GetOr(key("Z").c_str(), 0.0f) };
}

// XeFG's scene change detection uses the forward axis
static void GetViewMatrix(const NGXParameter& params, float* out)
{
	const XMFLOAT3 pos = GetVector(params, "CameraPos");
	const XMFLOAT3 right = GetVector(params, "CameraRight");
	const XMFLOAT3 up = GetVector(params, "CameraUp");
	const XMFLOAT3 forward = GetVector(params, "CameraFwd");

	// All zero disables XeFG's scene change detection
	if (forward.x == 0.0f && forward.y == 0.0f && forward.z == 0.0f)
		return;

	XMVECTOR p = XMLoadFloat3(&pos);
	XMMATRIX view = { XMVectorSet(right.x, up.x, forward.x, 0.0f), XMVectorSet(right.y, up.y, forward.y, 0.0f),
					  XMVectorSet(right.z, up.z, forward.z, 0.0f),
					  XMVectorSet(-XMVectorGetX(XMVector3Dot(p, XMLoadFloat3(&right))),
								  -XMVectorGetX(XMVector3Dot(p, XMLoadFloat3(&up))),
								  -XMVectorGetX(XMVector3Dot(p, XMLoadFloat3(&forward))), 1.0f) };

	memcpy(out, view.r, sizeof(view));
}

// Near/far/fov from a perspective view to clip matrix, dlssg-to-fsr3's approach. Near and far come out in depth
// buffer order
static bool CameraFromViewToClip(const NGXParameter& params, float& cameraNear, float& cameraFar, float& fov)
{
	float(*viewToClip)[4] = nullptr;
	params.Get("DLSSG.CameraViewToClip", reinterpret_cast<void**>(&viewToClip));

	if (params.GetOr<uint32_t>("DLSSG.OrthoProjection", 0) || !viewToClip)
		return false;

	// Some games (RTX Remix ones) pass zero or identity
	float m[4][4] = {};
	if (memcmp(viewToClip, m, sizeof(m)) == 0)
		return false;

	m[0][0] = m[1][1] = m[2][2] = m[3][3] = 1.0f;
	if (memcmp(viewToClip, m, sizeof(m)) == 0)
		return false;

	const double b = viewToClip[1][1];
	const double c = viewToClip[2][2];
	const double d = viewToClip[3][2];
	const double e = viewToClip[2][3];

	if (e < 0.0)
	{
		cameraNear = (float)(c == 0.0 ? 0.0 : d / c);
		cameraFar = (float)(d / (c + 1.0));
	}
	else
	{
		cameraNear = (float)(c == 0.0 ? 0.0 : -d / c);
		cameraFar = (float)(-d / (c - 1.0));
	}

	fov = (float)(2.0 * std::atan(1.0 / b));

	return cameraNear >= 0.0f && cameraFar >= 0.0f;
}

// Unreal's executables live in Binaries\<platform> and end with -Shipping
static bool IsUnrealEngine()
{
	static const bool isUnreal = []
		{
			wchar_t path[MAX_PATH]{};
			GetModuleFileNameW(nullptr, path, MAX_PATH);
			_wcslwr_s(path);

			std::wstring_view exe = path;
			return exe.find(L"\\binaries\\win64\\") != exe.npos || exe.find(L"\\binaries\\wingdk\\") != exe.npos ||
				exe.ends_with(L"-shipping.exe");
		}();

	return isUnreal;
}

// Left handed perspective matrix (row vectors) matching the depth buffer: inverted depth swaps near and far,
// cameraFar == 0 means an infinite far plane
static void GetProjectionMatrix(const NGXParameter& params, bool depthInverted, float aspectRatio, float* out)
{
	float cameraNear = 0.0f;
	float cameraFar = 0.0f;
	float fov = 0.0f;

	// Unreal doesn't pass a correct CameraViewToClip, its separate camera values are fine
	if (!IsUnrealEngine() && CameraFromViewToClip(params, cameraNear, cameraFar, fov))
	{
		if (depthInverted)
			std::swap(cameraNear, cameraFar);
	}
	else
	{
		cameraNear = params.GetOr("DLSSG.CameraNear", 0.0f);
		cameraFar = params.GetOr("DLSSG.CameraFar", 0.0f);
		fov = params.GetOr("DLSSG.CameraFOV", 0.0f);

		// Some games pass degrees, some radians
		if (fov > 10.0f)
			fov *= std::numbers::pi_v<float> / 180.0f;
	}

	if (float paramAspectRatio = params.GetOr("DLSSG.CameraAspectRatio", 0.0f); paramAspectRatio > 0.0f)
		aspectRatio = paramAspectRatio;

	if (cameraNear <= 0.0f || cameraFar < 0.0f || fov <= 0.0f || aspectRatio <= 0.0f)
		return;

	const bool infinite = cameraFar == 0.0f;
	const float h = 1.0f / std::tan(fov * 0.5f);
	const float w = h / aspectRatio;

	// z_ndc = (a * z + b) / z
	float a;
	float b;

	if (infinite)
	{
		a = depthInverted ? 0.0f : 1.0f;
		b = depthInverted ? cameraNear : -cameraNear;
	}
	else
	{
		if (XMScalarNearEqual(cameraNear, cameraFar, 0.00001f))
			cameraFar++;

		const float range = cameraFar - cameraNear;
		a = depthInverted ? -cameraNear / range : cameraFar / range;
		b = depthInverted ? cameraNear * cameraFar / range : -cameraNear * cameraFar / range;
	}

	const float projection[16] = { w, 0, 0, 0, 0, h, 0, 0, 0, 0, a, 1, 0, 0, b, 0 };
	memcpy(out, projection, sizeof(projection));
}

// XeFG's own XMX check decides whether the XMX network can be used, every other GPU gets the default network.
static int32_t PickModel(ID3D12Device* device)
{
	// The XMX network needs Intel's D3D12 driver extension, which Vulkan doesn't have
	if (D3D12OnVk::IsDevice(device))
	{
		Plugin::xmx = Plugin::Xmx::Unsupported;
		return XeFGModel;
	}

	static const bool xmx = [device]
		{
			const bool supported = XeFG::AutoModel(device) == XeFGXmxModel;
			Log::Info("XMX network supported: {}", supported);
			Plugin::xmx = supported ? Plugin::Xmx::Supported : Plugin::Xmx::Unsupported;
			return supported;
		}();

	return xmx && Plugin::options.xmxNetwork ? XeFGXmxModel : XeFGModel;
}

// int8 wave matrices only run the default network: on native D3D12 AMD's intrinsics or LinAlg, on Vulkan the network
// port's cooperative matrix kernels
static WaveMatrix::Path PickWaveMatrix(ID3D12Device* device, int32_t model)
{
	using Plugin::Xmx;
	using enum WaveMatrix::Path;

	const bool cooperative = model == XeFGModel && D3D12OnVk::CooperativeMatrices(device);
	const auto picked = Plugin::ForApi(Plugin::options.waveMatrices, D3D12OnVk::IsDevice(device));
	Plugin::vulkan = D3D12OnVk::IsDevice(device);
	Plugin::cooperativeMatrices = cooperative ? Xmx::Supported : Xmx::Unsupported;

	if (model != XeFGModel || D3D12OnVk::IsDevice(device))
	{
		Plugin::amdIntrinsics = Xmx::Unsupported;
		Plugin::linAlg = Xmx::Unsupported;
		return cooperative && picked != Plugin::WaveMatrices::Off ? CooperativeMatrix : None;
	}

	const auto support = WaveMatrix::Prepare(device);
	Plugin::amdIntrinsics = support.amdIntrinsics ? Xmx::Supported : Xmx::Unsupported;
	Plugin::linAlg = support.linAlg ? Xmx::Supported : Xmx::Unsupported;

	switch (picked)
	{
	case Plugin::WaveMatrices::Auto:
		return support.amdIntrinsics ? AmdIntrinsics : support.linAlg ? LinAlg : None;
	case Plugin::WaveMatrices::AmdIntrinsics:
		return support.amdIntrinsics ? AmdIntrinsics : None;
	case Plugin::WaveMatrices::LinAlg:
		return support.linAlg ? LinAlg : None;
	default:
		return None;
	}
}

bool FrameGenerator::CreateContext()
{
	auto newContext = std::make_shared<Context>();
	newContext->featureId = featureId;
	newContext->logLifecycle = vulkan;

	// XeFG reads the adapter's vendor while creating its context and pipelines
	RealVendor::Scope realVendor(device.Get());

	// Process wide, they also affect other XeFG contexts. Must happen before the context picks its model
	XeFG::SetMaxInterpolatedFrames(MaxFrames);
	XeFG::OverrideModel(settings.model);

	if (auto result = XeFG::CreateContext(device.Get(), &newContext->handle); result != XEFGD_RESULT_SUCCESS)
	{
		if (vulkan)
			Log::Error("Vulkan feature {} XeFG CreateContext returned {}", featureId, result);
		else
			Log::Error("XeFG CreateContext error: {}", result);
		return false;
	}

	XeFG::SetLoggingCallback(newContext->handle, XEFGD_LOGGING_LEVEL_INFO, XeFGLogCallback);

	xefgd_init_params_t initParams{};
	initParams.outputResolution = { settings.width, settings.height };
	initParams.backBufferFormat = settings.format;
	initParams.initFlags = settings.initFlags;
	initParams.maxInterpolatedFrames = MaxFrames;
	initParams.uiMode = settings.uiMode;

	if (vulkan)
		Log::Info("Vulkan feature {} creating XeFG context: {}x{}, format: {}, flags: {:X}, ui mode: {}, model: {}",
			featureId, settings.width, settings.height, (uint32_t)settings.format, settings.initFlags, settings.uiMode,
			settings.model);
	else
		Log::Info("Creating XeFG context: {}x{}, format: {}, flags: {:X}, ui mode: {}, model: {}", settings.width,
			settings.height, (uint32_t)settings.format, settings.initFlags, settings.uiMode, settings.model);

	// Init creates the network's pipelines
	WaveMatrix::Use(settings.waveMatrix, settings.width, settings.height);

	if (auto result = XeFG::Init(newContext->handle, initParams); result != XEFGD_RESULT_SUCCESS)
	{
		if (vulkan)
			Log::Error("Vulkan feature {} XeFG Init returned {}", featureId, result);
		else
			Log::Error("XeFG Init error: {}", result);
		return false;
	}

	context = std::move(newContext);
	if (vulkan)
	{
		Log::Info("Vulkan feature {} XeFG context initialized", featureId);
		MarkVulkanTransition("XeFG context initialized");
	}
	return true;
}

void FrameGenerator::CaptureRealFrame(ID3D12GraphicsCommandList* cmdList, const NGXParameter& params)
{
	static bool warnedCameraMotion = false;
	if (params.GetOr<uint32_t>("DLSSG.CameraMotionIncluded", 1) == 0 && !std::exchange(warnedCameraMotion, true))
		Log::Warn("DLSSG.CameraMotionIncluded is 0, the camera's motion is missing from the motion vectors");

	auto backbuffer = params.GetOr<ID3D12Resource*>("DLSSG.Backbuffer", nullptr);
	auto hudless = Plugin::options.hudlessUi ? params.GetOr<ID3D12Resource*>("DLSSG.HUDLess", nullptr) : nullptr;
	auto depth = params.GetOr<ID3D12Resource*>("DLSSG.Depth", nullptr);
	auto mvecs = params.GetOr<ID3D12Resource*>("DLSSG.MVecs", nullptr);
	auto output = params.GetOr<ID3D12Resource*>("DLSSG.OutputInterpolated", nullptr);

	const bool depthInverted = params.GetOr<uint32_t>("DLSSG.DepthInverted", 0) != 0;

	Settings wanted;
	auto outputDesc = output->GetDesc();
	wanted.width = (uint32_t)outputDesc.Width;
	wanted.height = outputDesc.Height;
	wanted.format = TypedFormat(outputDesc.Format);
	wanted.initFlags = (depthInverted ? XEFGD_INIT_FLAG_INVERTED_DEPTH : 0) |
		(params.GetOr<uint32_t>("DLSSG.MvecJittered", 0) ? XEFGD_INIT_FLAG_JITTERED_MV : 0);
	wanted.uiMode = hudless ? XEFGD_UI_MODE_BACKBUFFER_HUDLESS : XEFGD_UI_MODE_AUTO;
	wanted.model = PickModel(device.Get());
	wanted.waveMatrix = PickWaveMatrix(device.Get(), wanted.model);

	if (wanted != settings)
	{
		settings = wanted;
		createFailed = false;

		if (context)
		{
			if (vulkan)
				Log::Info("Vulkan feature {} settings changed; retiring prior XeFG context", featureId);
			DeferredDestroy::Add(std::move(context));
			MarkVulkanTransition("context settings changed");
		}
	}

	if (!context && !createFailed)
		createFailed = !CreateContext();

	if (!context)
		return;

	XeFG::SetDebugLines(Plugin::options.debugLines);

	context->current ^= 1;
	auto& frame = context->frames[context->current];
	auto& previous = context->frames[context->current ^ 1];

	bool captured = Capture(device.Get(), cmdList, backbuffer, BackbufferState, frame.backbuffer);
	captured &= Capture(device.Get(), cmdList, depth, InputState, frame.depth, true);
	captured &= Capture(device.Get(), cmdList, mvecs, InputState, frame.mvecs);
	Capture(device.Get(), cmdList, hudless, InputState, frame.hudless);

	auto& data = frame.data;
	data = {};

	if (captured)
	{
		data.backBuffer = Subrect(params, "Backbuffer", backbuffer);
		data.depth = Subrect(params, "Depth", depth);
		data.motionVectors = Subrect(params, "MVecs", mvecs);

		if (hudless)
			data.hudlessColor = Subrect(params, "HUDLess", hudless);
	}

	// The outputs are full size, XeFG writes its region at the back buffer's offset to keep letterboxing aligned
	std::ranges::fill(context->outputBases, data.backBuffer.base);

	GetViewMatrix(params, data.viewMatrix);
	GetProjectionMatrix(params, depthInverted, (float)settings.width / (float)settings.height,
		data.projectionMatrix);

	data.outputResolution[0] = (float)settings.width;
	data.outputResolution[1] = (float)settings.height;
	data.jitterOffset[0] = params.GetOr("DLSSG.JitterOffsetX", 0.0f);
	data.jitterOffset[1] = params.GetOr("DLSSG.JitterOffsetY", 0.0f);

	// Unlike Streamline's constant, the NGX parameter already converts to pixels
	data.motionVectorScale[0] = params.GetOr("DLSSG.MvecScaleX", 1.0f);
	data.motionVectorScale[1] = params.GetOr("DLSSG.MvecScaleY", 1.0f);

	if (data.motionVectorScale[0] == 0.0f || data.motionVectorScale[1] == 0.0f)
		data.motionVectorScale[0] = data.motionVectorScale[1] = 1.0f;

	const bool reset = params.GetOr<uint32_t>("DLSSG.Reset", 0) != 0;
	data.resetHistory = reset;

	// XeFG needs both frames to have hudless or neither
	context->pairValid = captured && previous.valid && !reset && (frame.hudless != nullptr) == (previous.hudless != nullptr);
	frame.valid = captured;
}

FrameGenerator::InterpolateResult FrameGenerator::Interpolate(ID3D12GraphicsCommandList* cmdList, D3D12_RESOURCE_DESC outputDesc,
	uint32_t frameIndex, uint32_t frameCount, float time)
{
	if (!context)
		return InterpolateResult::NoContext;
	if (!context->pairValid)
		return InterpolateResult::MissingPair;

	outputDesc.Format = settings.format;
	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	for (uint32_t i = 0; i < frameCount; i++)
	{
		if (!context->outputs[i])
			context->outputs[i] = CreateTexture(device.Get(), outputDesc, OutputState, L"dlssg-to-xefg output");

		if (!context->outputs[i])
			return InterpolateResult::Failed;
	}

	auto fill = [this](const Frame& frame, xefgd_frame_t& out)
		{
			out = frame.data;
			out.backBuffer.pResource = frame.backbuffer.Get();
			out.depth.pResource = frame.depth.Get();
			out.motionVectors.pResource = frame.mvecs.Get();
			out.hudlessColor.pResource = frame.hudless.Get();
		};

	xefgd_exec_params_t params{};
	fill(context->frames[context->current ^ 1], params.prev);
	fill(context->frames[context->current], params.next);

	// XeFG wants the same array for every frame of a pair
	static_assert(sizeof(ComPtr<ID3D12Resource>) == sizeof(ID3D12Resource*));
	params.ppOutputs = reinterpret_cast<ID3D12Resource* const*>(context->outputs);
	params.pOutputBases = context->outputBases;
	params.numInterpolatedFrames = (uint8_t)frameCount;
	params.uiCompositionEnabled = settings.uiMode != XEFGD_UI_MODE_AUTO;

	// Frame 1 runs the per pair work and generates its frame, the rest only generate theirs
	params.firstFrameIndex = frameIndex - 1;
	params.frameCount = 1;

	// The network port records its own kernels for the parts of XeFG's network it has, and scales the flows of the
	// default network on native D3D12 to a chosen time
	const bool scaleFlows = settings.model == XeFGModel && !D3D12OnVk::IsDevice(device.Get());

	// XeFG's own times above 4X (fifths and sixths) are as much outside what its flow nets place well as a chosen one,
	// computed the way XeFG does. 2X to 4X stay XeFG's
	constexpr uint32_t XeFGOwnFrames = 3;
	const float flowTime = time > 0.0f ? time :
		frameCount > XeFGOwnFrames ? (float)frameIndex * (1.0f / (float)(frameCount + 1)) : 0.0f;

	NetworkPort::Begin(cmdList, Plugin::options.networkPort ? settings.waveMatrix : WaveMatrix::Path::None,
		scaleFlows ? flowTime : 0.0f);
	auto result = XeFG::Execute(context->handle, cmdList, params, time);
	NetworkPort::End();

	if (result == XEFGD_RESULT_SUCCESS)
		return InterpolateResult::Interpolated;

	if (result > 0)
	{
		// Warnings, like prev and next areas differing after a dynamic resolution change
		const auto resultCode = static_cast<uint32_t>(result);
		const bool logResult = !vulkan || diagnosticEvaluations || !hasWarningResult || lastWarningResult != resultCode;
		if (vulkan)
		{
			hasWarningResult = true;
			lastWarningResult = resultCode;
		}
		if (logResult && vulkan)
			Log::Debug("Vulkan feature {} XeFG Execute warning: {}, frame {}/{}", featureId, result, frameIndex,
				frameCount);
		else if (logResult)
			Log::Debug("XeFG Execute warning: {}, frame {}/{}", result, frameIndex, frameCount);
		return InterpolateResult::Warning;
	}

	const auto resultCode = static_cast<uint32_t>(result);
	const bool logResult = !vulkan || diagnosticEvaluations || !hasErrorResult || lastErrorResult != resultCode;
	if (vulkan)
	{
		hasErrorResult = true;
		lastErrorResult = resultCode;
	}
	if (logResult && vulkan)
		Log::Error("Vulkan feature {} XeFG Execute returned error: {}, frame {}/{}", featureId, result, frameIndex,
			frameCount);
	else if (logResult)
		Log::Error("XeFG Execute error: {}, frame {}/{}", result, frameIndex, frameCount);
	context->pairValid = false;
	return InterpolateResult::Failed;
}

NGXResult FrameGenerator::Evaluate(ID3D12GraphicsCommandList* cmdList, const NGXParameter& params)
{
	BeginVulkanEvaluation(params);

	auto backbuffer = params.GetOr<ID3D12Resource*>("DLSSG.Backbuffer", nullptr);
	auto output = params.GetOr<ID3D12Resource*>("DLSSG.OutputInterpolated", nullptr);
	auto outputReal = params.GetOr<ID3D12Resource*>("DLSSG.OutputReal", nullptr);

	// FrameInterpolation.InterpolationTime in (0, 1) places the generated frame instead of
	// MultiFrameIndex / (MultiFrameCount + 1), like DLSS Enabler. 0 or nothing is the default without a word
	float time = params.GetOr("FrameInterpolation.InterpolationTime", 0.0f);
	static bool loggedTime = false;
	static bool loggedOutside = false;

	if (time > 0.0f && time < 1.0f && XeFG::SupportsTime())
	{
		if (!std::exchange(loggedTime, true))
			Log::Info("FrameInterpolation.InterpolationTime override active (first value {})", time);
	}
	else
	{
		if (time != 0.0f && !std::exchange(loggedOutside, true))
		{
			Log::Warn("FrameInterpolation.InterpolationTime = {} {}, using the default MultiFrameIndex / "
				"(MultiFrameCount + 1)", time, XeFG::SupportsTime() ? "is outside (0;1)" : "isn't supported");
		}

		time = 0.0f;
	}

	if (!backbuffer || !output)
	{
		Log::Error("Missing backbuffer or output");
		LogVulkanEvaluation("evaluation returned invalid parameter: missing backbuffer or output", context && context->pairValid);
		return NGX_FAIL_INVALID_PARAMETER;
	}

	// While the network port's kernels are being created: a bar in the real and the generated frames, only where the
	// game gets both, else it would blink with every other frame. Never in the back buffer
	const auto progress = NetworkPort::Progress();

	if (outputReal)
	{
		Copy(cmdList, outputReal, OutputState, backbuffer, BackbufferState);
		DrawProgressBar(cmdList, outputReal, progress.done, progress.total);
	}

	if (!params.GetOr<uint32_t>("DLSSG.EnableInterp", 1))
	{
		if (vulkan)
			++interpolationDisabledCount;
		if (context)
			context->pairValid = false;
		LogVulkanEvaluation("interpolation disabled: early return; no interpolated-output copy", false);
		if (vulkan && evaluationCount % 300 == 0)
			Log::Info("Vulkan feature {} aggregate at eval {}: Execute-recorded {}, real-frame fallbacks [no context {}, "
				"missing pair {}, XeFG warning {}, failed {}], interpolation-disabled {}", featureId, evaluationCount,
				interpolatedCount, noContextFallbackCount, missingPairFallbackCount, warningFallbackCount, failedCount,
				interpolationDisabledCount);

		return NGX_SUCCESS;
	}

	if (!params.GetOr<ID3D12Resource*>("DLSSG.Depth", nullptr) ||
		!params.GetOr<ID3D12Resource*>("DLSSG.MVecs", nullptr))
	{
		Log::Error("Missing depth or motion vectors");
		LogVulkanEvaluation("evaluation returned invalid parameter: missing depth or motion vectors",
			context && context->pairValid);
		return NGX_FAIL_INVALID_PARAMETER;
	}

	// 1 based index of the generated frame and the number of generated frames between two real frames
	const uint32_t frameCount = std::clamp(params.GetOr<uint32_t>("DLSSG.MultiFrameCount", 1), 1u, MaxFrames);
	const uint32_t frameIndex = std::clamp(params.GetOr<uint32_t>("DLSSG.MultiFrameIndex", 1), 1u, frameCount);

	if (frameIndex == 1)
	{
		CaptureRealFrame(cmdList, params);

		Plugin::Report({ settings.width, settings.height, frameCount,
			settings.uiMode != XEFGD_UI_MODE_AUTO, settings.model == XeFGXmxModel, settings.waveMatrix, context == nullptr,
			settings.format == DXGI_FORMAT_R16G16B16A16_FLOAT });
	}
	const bool pairValid = context && context->pairValid;
	const auto result = Interpolate(cmdList, output->GetDesc(), frameIndex, frameCount, time);

	// Without a usable pair (first frame, reset) the real frame is shown again, that's not an error
	if (result == InterpolateResult::Interpolated)
		Copy(cmdList, output, OutputState, context->outputs[frameIndex - 1].Get(), OutputState);
	else
		Copy(cmdList, output, OutputState, backbuffer, BackbufferState);
	RecordVulkanOutcome(result, pairValid);

	if (outputReal)
		DrawProgressBar(cmdList, output, progress.done, progress.total);

	return result == InterpolateResult::Failed ? NGX_FAIL : NGX_SUCCESS;
}
