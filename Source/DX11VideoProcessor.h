/*
* (C) 2018-2026 see Authors.txt
*
* This file is part of MPC-BE.
*
* MPC-BE is free software; you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation; either version 3 of the License, or
* (at your option) any later version.
*
* MPC-BE is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program.  If not, see <http://www.gnu.org/licenses/>.
*
*/

#pragma once

#include <memory>
#include <mutex>
#include "RifeSpatialPolicy.h"
#include "RifePresentationPreparation.h"
#include "RifeFrameInterpolation.h"

#include <DXGI1_2.h>
#include <dxgi1_3.h>
#include <dxva2api.h>
#include <dxgi1_5.h>
#include <strmif.h>
#include <map>
#include "IVideoRenderer.h"
#include "DX11Helper.h"
#include "D3D11VP.h"
#include "NvidiaMaxineVSR.h"
#include "NvidiaFrameInterpolation.h"
#include "D3DUtil/D3D11Font.h"
#include "D3DUtil/D3D11Geometry.h"
#include "VideoProcessor.h"
#include "RollingTimingWindow.h"
#include "GpuPassTimer.h"
#include "SubPic/DX11SubPic.h"

#include <array>
#include <atomic>
#include <mutex>

#define TEST_SHADER 0

class CVideoRendererInputPin;

class CDX11VideoProcessor
	: public CVideoProcessor
{
private:
	friend class CVideoRendererInputPin;

	// Direct3D 11
	CComPtr<ID3D11Device1>        m_pDevice;
	CComPtr<ID3D11DeviceContext1> m_pDeviceContext;
	CComPtr<ID3D11SamplerState>   m_pSamplerPoint;
	CComPtr<ID3D11SamplerState>   m_pSamplerLinear;
	CComPtr<ID3D11SamplerState>   m_pSamplerDither;
	CComPtr<ID3D11BlendState>     m_pAlphaBlendState;
	CComPtr<ID3D11VertexShader>   m_pVS_Simple;
	CComPtr<ID3D11PixelShader>    m_pPS_Simple;
	CComPtr<ID3D11PixelShader>    m_pPS_BitmapToFrame;
	CComPtr<ID3D11InputLayout>    m_pVSimpleInputLayout;
	CComPtr<ID3D11Buffer>         m_pVertexBuffer;
	CComPtr<ID3D11Buffer>         m_pResizeShaderConstantBuffer;
	CComPtr<ID3D11Buffer>         m_pHalfOUtoInterlaceConstantBuffer;
	CComPtr<ID3D11Buffer>         m_pFinalPassConstantBuffer;

	DXGI_SWAP_EFFECT              m_UsedSwapEffect = DXGI_SWAP_EFFECT_DISCARD;

#if TEST_SHADER
	CComPtr<ID3D11PixelShader>    m_pPS_TEST;
#endif

	Tex11Video_t m_TexSrcVideo; // for copy of frame
	Tex2D_t m_TexConvertOutput;
	Tex2D_t m_TexRifeConvertOutput;
	Tex2D_t m_TexMaxineInput;
	Tex2D_t m_TexMaxineVSR;
	Tex2D_t m_TexMaxineDenoise;
	Tex2D_t m_TexMaxineDeblur;
	Tex2D_t m_MaxineAmountSource, m_TexMaxineAmountEnhanced, m_TexMaxineAmountBaseline, m_TexMaxineAmountVPBaseline;
	CRect m_MaxineAmountSourceRect;
	ID3D11Texture2D* m_MaxineAmountExpectedTexture = nullptr;
	bool m_bMaxineAmountPending = false;
	bool m_bMaxineAmountBaselineOriented = false;
	CComPtr<ID3D11PixelShader> m_pPSMaxineAmount, m_pPSMaxineMix;
	CComPtr<ID3D11Buffer> m_pMaxineAmountConstants;
	// Optional SDR-to-SDR enhancement: one post-scale step, so it runs once
	// per source image (before RIFE/NvOFFRUC when interpolating) and never
	// again when an interpolated or prepared frame is presented.
	int m_iSdrEnhanceMode = SDR_ENHANCE_Off;
	int m_iSdrEnhanceContrast = SDR_ENHANCE_CONTRAST_DEF;
	int m_iSdrEnhancePivot = SDR_ENHANCE_PIVOT_DEF;
	int m_iSdrEnhanceVibrance = SDR_ENHANCE_VIBRANCE_DEF;
	int m_iSdrEnhanceSkinProtection = SDR_ENHANCE_SKIN_DEF;
	CComPtr<ID3D11PixelShader> m_pPSSdrEnhance;
	CComPtr<ID3D11Buffer> m_pSdrEnhanceConstants;
	CGpuPassTimer m_SdrEnhanceTimer;
	CSize m_SdrEnhanceSize;
	bool m_bSdrEnhanceBeforeInterpolation = false;

	// Brief message after a renderer hotkey switches a feature. Set from the
	// player's UI thread and drawn by the presenting thread.
	std::mutex m_ToggleMessageLock;
	std::wstring m_ToggleMessage;
	uint64_t m_ToggleMessageUntil = 0;
	// Regular D3D11 staging target for the fully processed source frame.
	// Maxine must finish before the NvOFFRUC keyed-mutex input transaction
	// begins, otherwise the two CUDA/D3D11 interop stacks can serialize.
	Tex2D_t m_TexFrameInterpolationInput;
	Tex2D_t m_TexResize;        // for intermediate result of two-pass resize
	CTex2DRing m_TexsPostScale;
	CTex2DRing m_TexsRifePostScale;
	Tex2D_t m_TexDither;

	// for GetAlignmentSize()
	struct Alignment_t {
		Tex11Video_t texture;
		ColorFormat_t cformat = {};
		LONG cx = {};
	} m_Alignment;

	// D3D11 Video Processor
	CD3D11VP m_D3D11VP;
	// Independent progressive presentation processors; decoder/field history
	// stays in m_D3D11VP. NVIDIA VSR receives NV12 after RIFE's RGB output.
	CD3D11VP m_RifeVsrConvertVP;
	CD3D11VP m_RifeUpscaleVP;
	D3D11_TEXTURE2D_DESC m_RifeUpscaleInputDesc = {};
	CRect m_RifeUpscaleContentRect;
	CSize m_RifeVsrContentSize;
	CSize m_RifeVsrStorageSize;
	// Local diagnostic builds only; registry selection is ignored in normal builds.
	DWORD m_RifeVsrInputProbeMode = 0;
	ULONGLONG m_RifeVsrInputProbeReadTick = 0;
	// Source preparation suppresses VSR without clearing the final-upscale request.
	bool m_bRifeVsrSourceDisabled = false;
	CSize m_RifeUpscaleOutputSize;
	int m_RifeUpscaleSuperRes = SUPERRES_Disable;
	bool m_bRifeUpscaleAttempted = false;
	bool m_bRifeUpscaleUsed = false;
	std::wstring m_strRifeUpscaleStatus;
	Tex2D_t m_TexRifeUpscaleOutput;
	Tex2D_t m_TexRifeVsrNV12;

	CComPtr<ID3D11Buffer> m_pCorrectionConstants;
	CComPtr<ID3D11PixelShader> m_pPSCorrection;

	// per-frame measurement of the content peak, for the HDR to SDR conversion and local tone mapping
	CComPtr<ID3D11ComputeShader>        m_pCSHdrHist;
	CComPtr<ID3D11ComputeShader>        m_pCSHdrResolve;
	CComPtr<ID3D11Buffer>               m_pHdrHistBuffer;
	CComPtr<ID3D11UnorderedAccessView>  m_pHdrHistUAV;
	CComPtr<ID3D11Buffer>               m_pHdrStateBuffer;
	CComPtr<ID3D11UnorderedAccessView>  m_pHdrStateUAV;
	CComPtr<ID3D11ShaderResourceView>   m_pHdrStateSRV;
	CComPtr<ID3D11Buffer>               m_pHdrMeasureConstants;
	CComPtr<ID3D11Buffer>               m_pHdrResolveConstants;
	CComPtr<ID3D11Buffer>               m_pHdrStateStaging; // for the statistics only
	bool  m_bSdrMeasureActive     = false; // the measuring variant of the correction shader is in use
	bool  m_bHdrLocalMeasureActive = false; // the measuring variant of the local tone mapping shader is in use
	bool  m_bHdrStatsCopyPending  = false;
	float m_fHdrMeasuredPeakNits  = 0.0f;
	float m_fHdrSmoothedPeakNits  = 0.0f;

	struct HdrMeasureConstants_t {
		UINT rectOrigin[2];
		UINT rectSize[2];
	};
	struct HdrResolveConstants_t { // must match cbuffer ResolveConstants in cs_hdr_resolve.hlsl
		float frameTime;
		float releaseTime;
		float sceneCutPQ;
		float peakFraction;
		float windowTime;
		float peakFloor;
		float padding[2];
	};
	const wchar_t* m_strCorrection = nullptr;

	// HDR tonemapping
	struct HDRParamsConstantBuffer_t {
		float MasteringMinLuminanceNits;
		float MasteringMaxLuminanceNits;
		float maxCLL;
		float maxFALL;
		float displayMaxNits;
		UINT selection; // 1 = ACES, 2 = Reinhard, 3 = Habel, 4 = Möbius, 5 = BT2390, 6 = ST 2094-10
		float padding[2];
	};
	struct DoViDynamicConstantsBuffer_t {
		float trim_chroma_weight;
		float trim_saturation_gain;
		float trim_slope;
		float trim_offset;
		float trim_power;
		UINT enabled;
		float padding[2];
	};
	HDRParamsConstantBuffer_t m_lastHDRParamsConstantBuffer = {};
	DoViDynamicConstantsBuffer_t m_lastDoViDynamicConstantsBuffer = {};
	CComPtr<ID3D11Buffer> m_pHDR10ToneMappingConstants;
	CComPtr<ID3D11Buffer> m_pDoViDynamicConstants;
	CComPtr<ID3D11PixelShader> m_pPSHDR10ToneMapping;

	// D3D11 Shader Video Processor
	CComPtr<ID3D11PixelShader> m_pPSConvertColor;
	CComPtr<ID3D11PixelShader> m_pPSConvertColorDeint;
	struct {
		bool bEnable = false;
		ID3D11Buffer* pVertexBuffer = nullptr;
		ID3D11Buffer* pConstants = nullptr;
		void Release() {
			bEnable = false;
			SAFE_RELEASE(pVertexBuffer);
			SAFE_RELEASE(pConstants);
		}
	} m_PSConvColorData;

	CComPtr<ID3D11Buffer> m_pDoviCurvesConstantBuffer;

	CComPtr<ID3D11PixelShader> m_pShaderUpscaleX;
	CComPtr<ID3D11PixelShader> m_pShaderUpscaleY;
	CComPtr<ID3D11PixelShader> m_pShaderDownscaleX;
	CComPtr<ID3D11PixelShader> m_pShaderDownscaleY;

	std::vector<ExternalPixelShader11_t> m_pPreScaleShaders;
	std::vector<ExternalPixelShader11_t> m_pPostScaleShaders;
	CComPtr<ID3D11Buffer> m_pPostScaleConstants;
	CComPtr<ID3D11PixelShader> m_pPSHalfOUtoInterlace;
	CComPtr<ID3D11PixelShader> m_pPSFinalPass;

	CComPtr<IDXGIFactory2>   m_pDXGIFactory2;
	CComPtr<IDXGISwapChain1> m_pDXGISwapChain1;
	CComPtr<IDXGISwapChainMedia> m_pDXGISwapChainMedia;
	CComPtr<IDXGISwapChain4> m_pDXGISwapChain4;
	CComPtr<IDXGIOutput>    m_pDXGIOutput;
	DXGI_COLOR_SPACE_TYPE m_currentSwapChainColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

	// Input parameters
	DXGI_FORMAT m_srcDXGIFormat = DXGI_FORMAT_UNKNOWN;

	// D3D11 VP texture format
	DXGI_FORMAT m_D3D11OutputFmt = DXGI_FORMAT_UNKNOWN;

	// intermediate texture format
	DXGI_FORMAT m_InternalTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;

	// swap chain format
	DXGI_FORMAT m_SwapChainFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
	UINT32 m_DisplayBitsPerChannel = 8;

	D3D11_VIDEO_FRAME_FORMAT m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;

	CComPtr<IDXGIFactory1> m_pDXGIFactory1;

	bool m_bSubPicWasRendered = false;

	// AlphaBitmap
	Tex2D_t m_TexAlphaBitmap;
	CComPtr<ID3D11Buffer> m_pAlphaBitmapVertex;

	// Statistics
	CD3D11Rectangle m_StatsBackground;
	CD3D11Font      m_Font3D;
	CD3D11Rectangle m_Rect3D;
	CD3D11Rectangle m_Underlay;
	CD3D11Lines     m_Lines;
	CD3D11Polyline  m_SyncLine;
	CRollingTimingWindow<256> m_DxgiPresentCallTiming;
	std::atomic_int m_DxgiPresentationMode = -1;
	std::atomic_long m_DxgiMediaStatsHr = E_PENDING;
	std::atomic_uint64_t m_DxgiPresentationModeChanges = 0;
	UINT m_DxgiMediaStatsPollCountdown = 0;

	bool m_bExclusiveScreen = false;
	bool m_bFullScreen = false;

	int m_iVPSuperRes = SUPERRES_Disable;
	bool m_bVPUseSuperRes = false; // but it is not exactly

	int m_iMaxineOperation = MAXINE_OPERATION_Disabled;
	int m_iMaxineSourceMode = MAXINE_SOURCE_Auto;
	int m_iMaxineQuality = MAXINE_QUALITY_High;
	int m_iMaxineScale = MAXINE_SCALE_MatchOutput;
	int m_iMaxineOversample = MAXINE_OVERSAMPLE_Off;
	int m_iMaxineSourceLimit = SUPERRES_1080p;
	int m_iMaxineDenoise = MAXINE_FILTER_Off;
	int m_iMaxineDeblur = MAXINE_FILTER_Off;
	int m_iMaxinePipeline = MAXINE_PIPELINE_UpscaleDenoiseDeblur;
	int m_iMaxineGPU = MAXINE_GPU_Auto;
	int m_iMaxineAutoBitrate = MAXINE_AUTO_BITRATE_DEF;
	int m_iMaxineStrength = 100;
	int m_iMaxineAmount = 100;
	int m_iMaxineBlend = MAXINE_BLEND_Maxine;
	DWORD m_dwSourceBitRate = 0;
	bool m_bMaxineVSRUsed = false;
	CSize m_MaxineVSRInputSize;
	CSize m_MaxineVSRSize;
	int m_iMaxineResolvedMode = -1;
	bool m_bMaxineOversampleClamped = false;
	bool m_bMaxineOversampleGuarded = false;
	bool m_bMaxineNativeStrengthUsed = false;
	std::wstring m_strMaxineVSRStatus = L"Disabled";
	std::wstring m_strMaxinePipeline;
	std::wstring m_strMaxineRuntimeInfo;
	CNvidiaMaxineVSR m_MaxineVSR;
	CNvidiaMaxineVSR m_MaxineDenoise;
	CNvidiaMaxineVSR m_MaxineDeblur;

	int m_iFrameInterpolationMode = FRUC_MODE_Disabled;
	int m_iFrameInterpolationSourceLimit = FRUC_SOURCE_LIMIT_1080p;
	int m_iFrameInterpolationMaxOutput = FRUC_MAX_OUTPUT_60;
	int m_iFrameInterpolationGPU = FRUC_GPU_Auto;
	bool m_bFrameInterpolationFallback = true;
	bool m_bFrameInterpolationPrepared = false;
	bool m_bFrameInterpolationOutputReady = false;
	bool m_bFrameInterpolationRepeated = false;
	REFERENCE_TIME m_rtFrameInterpolationPrepared = INVALID_TIME;
	REFERENCE_TIME m_rtFrameInterpolationMidpoint = INVALID_TIME;
	REFERENCE_TIME m_rtFrameInterpolationLastInput = INVALID_TIME;
	ID3D11Texture2D* m_pFrameInterpolationTexture = nullptr;
	ID3D11ShaderResourceView* m_pFrameInterpolationView = nullptr;
	enum RifeD3DFailureStage : UINT {
		RIFE_D3D_FAILURE_NONE = 0,
		RIFE_D3D_FAILURE_PREPARE_COPY_SAMPLE,
		RIFE_D3D_FAILURE_PREPARE_CREATE_RTV,
		RIFE_D3D_FAILURE_PREPARE_PROCESS,
		RIFE_D3D_FAILURE_PRESENT_CREATE_TEXTURE,
		RIFE_D3D_FAILURE_PRESENT_CREATE_QUERY,
		RIFE_D3D_FAILURE_PRESENT_RETIRE_QUERY,
		RIFE_D3D_FAILURE_RENDER_GET_BUFFER,
		RIFE_D3D_FAILURE_RENDER_CREATE_RTV,
		RIFE_D3D_FAILURE_RENDER_PROCESS,
		RIFE_D3D_FAILURE_RENDER_PRESENT,
		RIFE_D3D_FAILURE_RENDER_SOURCE,
	};
	struct FrameInterpolationPresentationSurface {
		Tex2D_t texture;
		CSize rifeContentSize = CSize(0, 0); // Logical crop captured with the queued frame.
		std::shared_ptr<RifeCudaOutputLease> cudaOutput;
		CComPtr<ID3D11Query> retireQuery;
		bool inUse = false;
		bool retirePending = false;
		int64_t retireStartTick = 0;
	};
	static constexpr UINT FrameInterpolationSurfaceCount = 8;
	std::array<FrameInterpolationPresentationSurface, FrameInterpolationSurfaceCount> m_FrameInterpolationPresentationSurfaces;
	std::atomic_uint64_t m_RifePresentationRetireLastUs = 0;
	std::atomic_uint64_t m_RifePresentationRetireMaxUs = 0;
	struct RifeCopyFence;
	std::shared_ptr<RifeCopyFence> GetRifeCopyFence();
	std::mutex m_RifeCopyFenceMutex;
	std::shared_ptr<RifeCopyFence> m_RifeCopyFence;
	std::atomic_uint64_t m_RifePresentationRetireCount = 0;
	std::atomic_uint64_t m_RifePresentationRetireBusyChecks = 0;
	CRollingTimingWindow<256> m_RifePresentationRetireTiming;
	std::atomic_uint m_RifeD3DFailureStage = RIFE_D3D_FAILURE_NONE;
	std::atomic_long m_RifeD3DFailureHr = S_OK;
	std::atomic_long m_RifeDeviceRemovedReason = S_OK;
	void RecordRifeD3DFailure(UINT stage, HRESULT hr);
	const wchar_t* RifeD3DFailureStageName(UINT stage) const;
	std::atomic_uint64_t m_FrameInterpolationGeneration = 0;
	uint64_t m_FrameInterpolationPendingGeneration = 0;
	std::wstring m_strFrameInterpolationStatus = L"Disabled";
	CNvidiaFrameInterpolation m_FrameInterpolation;

	bool m_bVPRTXVideoHDR = false;
	bool m_bVPUseRTXVideoHDR = false;

	bool m_bHdrPassthroughSupport             = false;
	std::atomic_bool m_bHdrDisplaySwitching   = false; // switching HDR display in progress
	bool m_bHdrDisplayModeEnabled             = false;
	bool m_bHdrAllowSwitchDisplay             = true;
	bool m_bACMEnabled                        = false;
	CSize m_DisplaySize                       = CSize(0, 0);

	UINT m_srcVideoTransferFunction = 0; // need a description or rename

	std::map<std::wstring, bool> m_hdrModeSavedState;
	std::map<std::wstring, bool, std::less<>> m_hdrModeStartState;

	struct HDRMetadata {
		DXGI_HDR_METADATA_HDR10 hdr10 = {};
		bool bValid = false;
	};
	HDRMetadata m_hdr10 = {};
	HDRMetadata m_lastHdr10 = {};

	UINT m_DoviMaxMasteringLuminance = 0;
	UINT m_DoviMinMasteringLuminance = 0;
	UINT m_DoviMaxContentLightLevel = 0;
	UINT m_DoviMaxFrameAverageLightLevel = 0;

	struct DoviExtensionMetadata_t {
		struct L1_t {
			uint16_t min_pq = 0;
			uint16_t max_pq = 0;
			uint16_t avg_pq = 0;
			bool present = false;

			bool operator==(const L1_t& other) const {
				return min_pq == other.min_pq && max_pq == other.max_pq && avg_pq == other.avg_pq;
			}
			bool operator!=(const L1_t& other) const {
				return !(*this == other);
			}
		};
		L1_t L1;
		L1_t L1Cached;

		struct L2_t {
			float trim_slope = 0.f;
			float trim_offset = 0.f;
			float trim_power = 0.f;
			float trim_saturation_gain = 0.f;
			float trim_chroma_weight = 0.f;
			bool present = false;
		};
		L2_t L2;
	} m_DoviExtensionMetadata;

	HMONITOR m_lastFullscreenHMonitor = nullptr;

	D3DCOLOR m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);

	// SubPic
	CComPtr<CDX11SubPicAllocator> m_pSubPicAllocator;
	bool m_bCallbackDeviceIsSet = false;
	void SetCallbackDevice();
	void UpdateSubPic();

	std::atomic_bool m_bDisplayModeChangeAfterHDRToggle = false;
	CCritSec m_HDRToggleLock;

	bool m_bHDRModeChangeOutside = false;

	void FillDisplayParams();

public:
	CDX11VideoProcessor(CMpcVideoRenderer* pFilter, const Settings_t& config, HRESULT& hr);
	~CDX11VideoProcessor() override;

	int Type() override { return VP_DX11; }

	HRESULT Init(const HWND hwnd, const bool displayHdrChanged, bool* pChangeDevice = nullptr) override;
	bool Initialized() const;

private:
	void ReleaseVP();
	void ReleaseDevice();
	void ReleaseSwapChain();

	UINT GetPostScaleSteps();
	// HDR sources, RTX Video HDR and HDR-to-SDR conversion never use it.
	bool SdrEnhanceActive() const { return m_pPSSdrEnhance && !SourceIsHDR() && !m_bVPUseRTXVideoHDR; }
	// The enhancement needs a float input and dithered output to avoid banding.
	DXGI_FORMAT GetPostScaleTexFormat(DXGI_FORMAT format) const {
		return SdrEnhanceActive() ? DXGI_FORMAT_R16G16B16A16_FLOAT : format;
	}
	void UpdateSdrEnhanceShader();
	HRESULT SdrEnhancePass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& rect, bool rifeSourcePreparation);

	HRESULT CreatePShaderFromResource(ID3D11PixelShader** ppPixelShader, UINT resid);
	void SetShaderConvertColorParams();
	float GetSdrToneMappingPeak() const;
	bool HdrMeasureSupported() const;
	HRESULT InitHdrMeasure();
	void ReleaseHdrMeasure();
	HRESULT MeasureHdrPeak(const Tex2D_t& tex, const CRect& rect);
	void ReadHdrMeasureStats();
	void SetShaderLuminanceParams();

	int HdrLocalToneMappingType() const;
	HRESULT CreateHDR10ToneMappingShader();
	void SetHDR10ShaderParams(float, float, float, float, float, int);
	void SetDolbyVisionDynamicParams();

	HRESULT SetShaderDoviCurvesPoly();
	HRESULT SetShaderDoviCurves();

	void UpdateTexParams(int cdepth);
	void UpdateRenderRect();
	void UpdateScalingStrings();

	void CalcStatsParams() override;

	HRESULT MemCopyToTexSrcVideo(const BYTE* srcData, const int srcPitch);

	bool Preferred10BitOutput() const {
		return m_DisplayBitsPerChannel >= 10 && (m_InternalTexFmt == DXGI_FORMAT_R10G10B10A2_UNORM || m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
	}

	bool HandleHDRToggle();
	bool ToggleHDR(const DisplayConfig_t& displayConfig, const bool bEnableAdvancedColor);

public:
	HRESULT SetDevice(ID3D11Device *pDevice, ID3D11DeviceContext *pContext);
	HRESULT InitSwapChain(bool bWindowChanged);

	BOOL VerifyMediaType(const CMediaType* pmt) override;
	BOOL InitMediaType(const CMediaType* pmt) override;

	HRESULT InitializeD3D11VP(const FmtConvParams_t& params, const UINT width, const UINT height, const CMediaType* pmt);
	HRESULT InitializeTexVP(const FmtConvParams_t& params, const UINT width, const UINT height);
	void UpdatFrameProperties(); // use this after receiving modified frame from hardware decoder

	BOOL GetAlignmentSize(const CMediaType& mt, SIZE& Size) override;

	HRESULT ProcessSample(IMediaSample* pSample) override;
	bool PrepareFrameInterpolation(IMediaSample* pSample, REFERENCE_TIME& sourceTime,
		REFERENCE_TIME& requestedMidpoint, UINT& sourceSurface) override;
	bool SubmitFrameInterpolation(REFERENCE_TIME sourceTime, REFERENCE_TIME requestedMidpoint,
		REFERENCE_TIME& midpointTime) override;
	void CancelFrameInterpolationSubmission() override;
	HRESULT RenderFrameInterpolation(const REFERENCE_TIME frameStartTime) override;
	HRESULT RenderFrameInterpolationSource(UINT sourceSurface, const REFERENCE_TIME frameStartTime) override;
	void ReleaseFrameInterpolationSource(UINT sourceSurface) override;
	HRESULT CopySample(IMediaSample* pSample);
	// Render: 1 - render first fied or progressive frame, 2 - render second fied, 0 or other - forced repeat of render.
	HRESULT Render(int field, const REFERENCE_TIME frameStartTime) override;
	HRESULT FillBlack() override;

	void SetVideoRect(const CRect& videoRect)      override;
	HRESULT SetWindowRect(const CRect& windowRect) override;
	HRESULT Reset(bool bDisplayModeChange) override;
	bool IsInit() const override { return m_bHdrDisplaySwitching; }

	HRESULT GetCurentImage(long *pDIBImage) override;
	HRESULT GetDisplayedImage(BYTE **ppDib, unsigned* pSize) override;
	HRESULT GetVPInfo(std::wstring& str) override;

	// Settings
	void Configure(const Settings_t& config) override;

	void SetRotation(int value) override;
	void SetStereo3dTransform(int value) override;

	void Flush() override;

	void ClearPreScaleShaders() override;
	void ClearPostScaleShaders() override;

	HRESULT AddPreScaleShader(const std::wstring& name, const std::string& srcCode) override;
	HRESULT AddPostScaleShader(const std::wstring& name, const std::string& srcCode) override;

	ISubPicAllocator* GetSubPicAllocator() override;

	void SwitchFullScreen(bool set) override;

	void SetPGSSubtitles(bool bPGSSubtitles) override;

private:
	bool IsFrameInterpolationEligible(REFERENCE_TIME frameDuration);
	HRESULT RenderPreparedFrame(const bool interpolated, const REFERENCE_TIME frameStartTime);
	void ResetFrameInterpolation();
	bool GetMaxineVSRTargetSize(const CRect& dstRect, CSize& targetSize, bool& upscaleNeeded);
	bool GetMaxineVSRTargetSizeForInput(const CRect& dstRect, const CSize& sourceSize,
		bool sourceAlreadyOriented, CSize& targetSize, bool& upscaleNeeded);
	bool ApplyMaxine(Tex2D_t*& pInputTexture, CRect& srcRect, const CSize& sourceSize,
		const CSize& targetSize, bool upscaleNeeded, bool forceInputStaging,
		const MpcvrRifeCudaOutput* cudaInput = nullptr,
		std::shared_ptr<const void> cudaInputKeepAlive = {},
		bool allowShaderAmountFallback = true);
	DWORD GetSourceBitRate() const;
	unsigned ResolveMaxineUpscaleMode() const;
	bool CanUseNativeMaxineStrength(bool upscaleNeeded) const;
	void GetMaxineGpuCapability(int& computeCapability, uint64_t& totalVramBytes) const;
	void UpdateTexures();
public:
	bool PrepareRifeSource(IMediaSample* pSample, ID3D11Texture2D* target, REFERENCE_TIME& sourceTime, UINT alignment = 32u);
	bool AcquireRifePresentationSurface(UINT width, UINT height, ID3D11Texture2D** target, UINT& sourceSurface);
	bool ReserveRifePresentationSurface(ID3D11Texture2D* source, UINT& sourceSurface, CSize contentSize);
	// Surfaces shared with CUDA stay imported, so nothing between D3D11 copies and CUDA work
	// takes the device lock. Each copy signals this fence and a worker reads it without the lock.
	bool EnsureRifeCopyFence();
	uint64_t SignalRifeCopyFence();
	void FlushRifeCopies();
	uint64_t LastRifeCopyFence();
	uint64_t CompletedRifeCopyFence();
	void WaitRifeCopyFence(uint64_t value);
	bool ReserveRifeCudaPresentationSurface(const std::shared_ptr<RifeCudaOutputLease>& source, UINT& sourceSurface, CSize contentSize);
	bool CanUseRifeCudaOutput();
	REFERENCE_TIME RifePresentationPreparationLeadTime(REFERENCE_TIME frameInterval) override;
	bool PrepareRifePresentationSource(UINT sourceSurface, REFERENCE_TIME frameTime) override;
	ID3D11Device* GetRifeDevice() const { return m_pDevice; }
	static UINT RifeAlignedDimension(int value, UINT alignment = 32u) { return value > 0 ? AlignRifeDimension(static_cast<UINT>(value), alignment) : 0u; }
	DXGI_FORMAT GetRifeSurfaceFormat() const;
	CSize GetRifeContentSize() const;
	CSize GetRifePresentationContentSize(UINT sourceSurface) const;
	CSize GetRifeSourceContentSize() const {
		const auto size = ResolveRifeContentSize(m_srcRectWidth, m_srcRectHeight,
			m_srcAnamorphic, m_srcAspectRatioX, m_srcAspectRatioY, m_iRotation);
		return CSize(static_cast<int>(size.width), static_cast<int>(size.height));
	}
	CSize GetRifeFrameSize(UINT alignment = 32u) const {
		const auto content = GetRifeContentSize();
		const auto size = AlignRifeSize({static_cast<uint32_t>(content.cx), static_cast<uint32_t>(content.cy)}, alignment);
		return CSize(static_cast<int>(size.width), static_cast<int>(size.height));
	}
private:
	bool TryRifeVideoProcessorUpscale(Tex2D_t& input, ID3D11Texture2D* target, const CRect& contentRect, const CRect& dstRect);
	HRESULT ResizeRifePresentation(const Tex2D_t& input, ID3D11Texture2D* target, const CRect& contentRect, const CRect& dstRect);
	Tex2D_t m_TexRifeSharpenInput;
	CComPtr<ID3D11PixelShader> m_pPSRifeSharpen;
	CComPtr<ID3D11Buffer> m_pRifeSharpenBounds;
	bool m_bRifeOutputSharpenApplied = false;
	Tex2D_t m_TexRifePreparedMaxine;
	RifePreparedPresentationKey m_RifePreparedMaxineKey;
	CRect m_RifePreparedMaxineInputRect, m_RifePreparedMaxineDestRect;
	CSize m_RifePreparedMaxineSize;
	int m_RifePreparedMaxineMode = -1;
	bool m_RifePreparedMaxineOversampleClamped = false;
	bool m_RifePreparedMaxineOversampleGuarded = false;
	bool m_RifePreparedMaxineNativeStrengthUsed = false;
	std::wstring m_RifePreparedMaxinePipeline, m_RifePreparedMaxineStatus;
	UINT m_RifeRenderingSurface = UINT_MAX;
	void UpdatePostScaleTexures();
	void UpdateUpscalingShaders();
	void UpdateDownscalingShaders();
	HRESULT UpdateConvertColorShader();
	void UpdateBitmapShader();

	HRESULT D3D11VPPass(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second);
	HRESULT ConvertColorPass(ID3D11Texture2D* pRenderTarget);
	HRESULT ResizeShaderPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const int rotation, const bool flip);
	HRESULT FinalPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect);

	void DrawSubtitles(ID3D11Texture2D* pRenderTarget);
	HRESULT Process(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second,
		const bool rifeSourcePreparation = false);
	DWORD GetRifeVsrInputProbeMode();
	void UpdateRifeVsrSourceRequest(bool rifeSourcePreparation);
	bool GetRifeVsrProbeDecoderInput(CComPtr<ID3D11Texture2D>& texture,
		CComPtr<IMediaSample>& sample, UINT& arraySlice);

	HRESULT AlphaBlt(ID3D11ShaderResourceView* pShaderResource, ID3D11Texture2D* pRenderTarget,
					 ID3D11Buffer* pVertexBuffer, D3D11_VIEWPORT* pViewPort,
					 ID3D11SamplerState* pSampler);
	HRESULT TextureCopyRect(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
							const CRect& srcRect, const CRect& destRect,
							ID3D11PixelShader* pPixelShader, ID3D11Buffer* pConstantBuffer,
							const int iRotation, const bool bFlip);

	HRESULT TextureResizeShader(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
								const CRect& srcRect, const CRect& destRect,
								ID3D11PixelShader* pPixelShader,
								const int iRotation, const bool bFlip);

	void UpdateStatsPresent();
	void UpdateStatsStatic() override;
	//void UpdateStatsPostProc();
	HRESULT DrawStats(ID3D11Texture2D* pRenderTarget);
	HRESULT DrawToggleMessage(ID3D11Texture2D* pRenderTarget);

public:
	void ShowToggleMessage(const std::wstring& message, UINT durationMs);

	// IMFVideoProcessor
	STDMETHODIMP SetProcAmpValues(DWORD dwFlags, DXVA2_ProcAmpValues *pValues) override;

	// IMFVideoMixerBitmap
	STDMETHODIMP SetAlphaBitmap(const MFVideoAlphaBitmap *pBmpParms) override;
	STDMETHODIMP UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams *pBmpParms) override;
};
