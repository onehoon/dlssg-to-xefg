#pragma once

#include "NGX.h"
#include "WaveMatrix.h"
#include "XeFG.h"

#include <wrl/client.h>

#include <memory>

using Microsoft::WRL::ComPtr;

// One DLSSG feature instance, driving one XeFG context
class FrameGenerator
{
public:
	// 6x
	static constexpr uint32_t MaxFrames = 5;

	explicit FrameGenerator(ID3D12Device* device, uint32_t featureId, bool vulkan) :
		device(device), featureId(featureId), vulkan(vulkan) {}
	~FrameGenerator();
	void OnVulkanFeatureRelease(uint64_t retireDelay);

	// Called once per generated frame, DLSSG.MultiFrameIndex 1 starts a new real frame
	NGXResult Evaluate(ID3D12GraphicsCommandList* cmdList, const NGXParameter& params);

private:
	// What the context was created for, it's recreated when any of it changes
	struct Settings
	{
		uint32_t width = 0;
		uint32_t height = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t initFlags = 0;
		uint32_t uiMode = XEFGD_UI_MODE_AUTO;
		int32_t model = 0;
		WaveMatrix::Path waveMatrix = WaveMatrix::Path::None; // int8 wave matrices for the default network

		bool operator==(const Settings&) const = default;
	};

	// Copies of a real frame's inputs, XeFG reads them after the game moved on
	struct Frame
	{
		ComPtr<ID3D12Resource> backbuffer;
		ComPtr<ID3D12Resource> hudless;
		ComPtr<ID3D12Resource> depth;
		ComPtr<ID3D12Resource> mvecs;
		xefgd_frame_t data{};
		bool valid = false;
	};

	struct Context
	{
		uint32_t featureId = 0;
		bool logLifecycle = false;
		xefgd_handle_t handle = nullptr;
		ComPtr<ID3D12Resource> outputs[MaxFrames];
		xefgd_2d_t outputBases[MaxFrames]{};

		// Ping-ponged between the previous and the current real frame
		Frame frames[2];
		uint32_t current = 0;

		// The previous and the current real frame can be interpolated
		bool pairValid = false;

		~Context();
	};

	enum class InterpolateResult
	{
		Interpolated,
		NoContext,
		MissingPair,
		Warning,
		Failed,
	};

	// Progress of the network port's kernels in the real and generated frames, see DrawProgressBar
	struct Bar
	{
		ComPtr<ID3D12Resource> strip; // the filled half on top of the empty one, in the outputs' format
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t width = 0;
		uint32_t thickness = 0;
	};

	bool CreateContext();
	void DrawProgressBar(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target, uint32_t done, uint32_t total);
	void CaptureRealFrame(ID3D12GraphicsCommandList* cmdList, const NGXParameter& params);
	InterpolateResult Interpolate(ID3D12GraphicsCommandList* cmdList, D3D12_RESOURCE_DESC outputDesc,
		uint32_t frameIndex, uint32_t frameCount, float time);
	void BeginVulkanEvaluation(const NGXParameter& params);
	void LogVulkanEvaluation(const char* outcome, bool pairValid);
	void RecordVulkanOutcome(InterpolateResult result, bool pairValid);
	void MarkVulkanTransition(const char* reason);
	void LogVulkanOutcomeSummary(const char* reason);
	void MaybeLogPeriodicVulkanOutcomeSummary();

	ComPtr<ID3D12Device> device;
	uint32_t featureId;
	bool vulkan;
	Settings settings;
	std::shared_ptr<Context> context;
	Bar bar;
	bool createFailed = false; // retried when the settings change
	uint64_t evaluationCount = 0;
	uint64_t lastEvaluationTime = 0;
	uint32_t diagnosticEvaluations = 0;
	uint32_t lastMultiFrameCount = 0;
	uint32_t currentMultiFrameIndex = 1;
	uint32_t lastEnableInterp = 1;
	uint32_t lastReset = 0;
	bool hasVulkanEvaluation = false;
	uint64_t interpolatedCount = 0;
	uint64_t noContextFallbackCount = 0;
	uint64_t missingPairFallbackCount = 0;
	uint64_t warningFallbackCount = 0;
	uint64_t failedCount = 0;
	uint64_t interpolationDisabledCount = 0;
	uint64_t invalidParameterCount = 0;
	uint32_t lastWarningResult = 0;
	uint32_t lastErrorResult = 0;
	bool hasWarningResult = false;
	bool hasErrorResult = false;
};
