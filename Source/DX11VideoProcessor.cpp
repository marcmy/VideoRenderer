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

#include "stdafx.h"

// The verified D3D input path waits during playback and paused seeks. A/B
// builds can override playback waiting; paused waits remain mandatory.
// Direct CUDA input bypasses this D3D ownership transition.
#ifndef MPCVR_TEST_MAXINE_PLAYBACK_WAIT
#define MPCVR_TEST_MAXINE_PLAYBACK_WAIT 1
#endif
static constexpr bool MaxinePlaybackInputWait = MPCVR_TEST_MAXINE_PLAYBACK_WAIT != 0;
#include <uuids.h>
#include <Mferror.h>
#include <Mfidl.h>
#include <optional>
#include <limits>
#include <algorithm>
#include <array>
#include <cmath>
#include "Helper.h"
#include "Times.h"
#include "resource.h"
#include "VideoRenderer.h"
#include "MaxineInteropPolicy.h"
#include "MaxineInputStaging.h"
#include "MaxineSpatialPolicy.h"
#include "RifePlaybackPipeline.h"
#include "Version.h"
#include "DX11VideoProcessor.h"
#include <ID3DVideoMemoryConfiguration.h>
#include "Shaders.h"
#include "Utils/CPUInfo.h"

#include <dxgi1_6.h>

#include "../external/minhook/include/MinHook.h"

bool g_bPresent = false;
bool g_bCreateSwapChain = false;
HWND g_hWnd = nullptr;

typedef BOOL(WINAPI* pSetWindowPos)(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags);

pSetWindowPos pOrigSetWindowPosDX11 = nullptr;
static BOOL WINAPI pNewSetWindowPosDX11(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags)
{
	if (g_bPresent && g_hWnd == hWnd) {
		DLog(L"call SetWindowPos() function during Present()");
		uFlags |= SWP_ASYNCWINDOWPOS;
	}
	return pOrigSetWindowPosDX11(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

typedef LONG(WINAPI* pSetWindowLongA)(
	_In_ HWND hWnd,
	_In_ int nIndex,
	_In_ LONG dwNewLong);

pSetWindowLongA pOrigSetWindowLongADX11 = nullptr;
static LONG WINAPI pNewSetWindowLongADX11(
	_In_ HWND hWnd,
	_In_ int nIndex,
	_In_ LONG dwNewLong)
{
	if (g_bCreateSwapChain && g_hWnd == hWnd) {
		DLog(L"Blocking call SetWindowLongA() function during create fullscreen swap chain");
		return 0L;
	}
	return pOrigSetWindowLongADX11(hWnd, nIndex, dwNewLong);
}

template <typename T>
inline bool HookFunc(T** ppSystemFunction, PVOID pHookFunction)
{
	return MH_CreateHook(*ppSystemFunction, pHookFunction, reinterpret_cast<LPVOID*>(ppSystemFunction)) == MH_OK;
}

static const ScalingShaderResId s_Upscaling11ResIDs[UPSCALE_COUNT] = {
	{0,                            0,                            L"Nearest-neighbor"  },
	{IDF_PS_11_INTERP_MITCHELL4_X, IDF_PS_11_INTERP_MITCHELL4_Y, L"Mitchell-Netravali"},
	{IDF_PS_11_INTERP_CATMULL4_X,  IDF_PS_11_INTERP_CATMULL4_Y,  L"Catmull-Rom"       },
	{IDF_PS_11_INTERP_LANCZOS2_X,  IDF_PS_11_INTERP_LANCZOS2_Y,  L"Lanczos2"          },
	{IDF_PS_11_INTERP_LANCZOS3_X,  IDF_PS_11_INTERP_LANCZOS3_Y,  L"Lanczos3"          },
	{IDF_PS_11_INTERP_JINC2,       IDF_PS_11_INTERP_JINC2,       L"Jinc2m"            },
};

static const ScalingShaderResId s_Downscaling11ResIDs[DOWNSCALE_COUNT] = {
	{IDF_PS_11_CONVOL_BOX_X,       IDF_PS_11_CONVOL_BOX_Y,       L"Box"          },
	{IDF_PS_11_CONVOL_BILINEAR_X,  IDF_PS_11_CONVOL_BILINEAR_Y,  L"Bilinear"     },
	{IDF_PS_11_CONVOL_HAMMING_X,   IDF_PS_11_CONVOL_HAMMING_Y,   L"Hamming"      },
	{IDF_PS_11_CONVOL_BICUBIC05_X, IDF_PS_11_CONVOL_BICUBIC05_Y, L"Bicubic"      },
	{IDF_PS_11_CONVOL_BICUBIC15_X, IDF_PS_11_CONVOL_BICUBIC15_Y, L"Bicubic sharp"},
	{IDF_PS_11_CONVOL_LANCZOS_X,   IDF_PS_11_CONVOL_LANCZOS_Y,   L"Lanczos"      }
};

enum class MaxinePass {
	Upscale,
	Denoise,
	Deblur,
};

static const wchar_t* MaxineQualityToString(const int quality)
{
	switch (quality) {
	case MAXINE_QUALITY_Low:    return L"Low";
	case MAXINE_QUALITY_Medium: return L"Medium";
	case MAXINE_QUALITY_High:   return L"High";
	case MAXINE_QUALITY_Ultra:  return L"Ultra";
	default:                    return L"Unknown";
	}
}

static const wchar_t* MaxineFilterToString(const int quality)
{
	return quality == MAXINE_FILTER_Off ? L"Off" : MaxineQualityToString(quality);
}

static const wchar_t* MaxineOperationToString(const int operation)
{
	switch (operation) {
	case MAXINE_OPERATION_Upscale: return L"Upscale";
	case MAXINE_OPERATION_Denoise: return L"Denoise only";
	case MAXINE_OPERATION_Deblur:  return L"Deblur only";
	default:                       return L"Disabled";
	}
}

static int NormalizeMaxineOversample(const int oversample)
{
	switch (oversample) {
	case MAXINE_OVERSAMPLE_4_3X:
	case MAXINE_OVERSAMPLE_1_5X:
	case MAXINE_OVERSAMPLE_2X:
		return oversample;
	default:
		return MAXINE_OVERSAMPLE_Off;
	}
}

static const wchar_t* MaxineOversampleToString(const int oversample)
{
	switch (NormalizeMaxineOversample(oversample)) {
	case MAXINE_OVERSAMPLE_4_3X: return L"1.33x";
	case MAXINE_OVERSAMPLE_1_5X: return L"1.5x";
	case MAXINE_OVERSAMPLE_2X:   return L"2x";
	default:                     return L"Off";
	}
}

static const wchar_t* MaxineModeToString(const int mode)
{
	switch (mode) {
	case 0:  return L"Bicubic";
	case 1:  return L"Standard Low";
	case 2:  return L"Standard Medium";
	case 3:  return L"Standard High";
	case 4:  return L"Standard Ultra";
	case 8:  return L"Denoise Low";
	case 9:  return L"Denoise Medium";
	case 10: return L"Denoise High";
	case 11: return L"Denoise Ultra";
	case 12: return L"Deblur Low";
	case 13: return L"Deblur Medium";
	case 14: return L"Deblur High";
	case 15: return L"Deblur Ultra";
	case 16: return L"High bitrate Low";
	case 17: return L"High bitrate Medium";
	case 18: return L"High bitrate High";
	case 19: return L"High bitrate Ultra";
	default: return L"None";
	}
}

static std::array<MaxinePass, 3> GetMaxinePassOrder(const int pipeline)
{
	switch (pipeline) {
	case MAXINE_PIPELINE_UpscaleDeblurDenoise:
		return {MaxinePass::Upscale, MaxinePass::Deblur, MaxinePass::Denoise};
	case MAXINE_PIPELINE_DenoiseDeblurUpscale:
		return {MaxinePass::Denoise, MaxinePass::Deblur, MaxinePass::Upscale};
	case MAXINE_PIPELINE_DeblurDenoiseUpscale:
		return {MaxinePass::Deblur, MaxinePass::Denoise, MaxinePass::Upscale};
	case MAXINE_PIPELINE_DenoiseUpscaleDeblur:
		return {MaxinePass::Denoise, MaxinePass::Upscale, MaxinePass::Deblur};
	case MAXINE_PIPELINE_DeblurUpscaleDenoise:
		return {MaxinePass::Deblur, MaxinePass::Upscale, MaxinePass::Denoise};
	default:
		return {MaxinePass::Upscale, MaxinePass::Denoise, MaxinePass::Deblur};
	}
}

static bool SourceMatchesSuperResLimit(const UINT width, const UINT height, const int limit)
{
	auto CheckDimension = [width, height](const UINT maxWidth, const UINT maxHeight) {
		return width >= height
			? width <= maxWidth && height <= maxHeight
			: height <= maxWidth && width <= maxHeight;
	};

	switch (limit) {
	case SUPERRES_SD:    return CheckDimension(1024u, 576u);
	case SUPERRES_720p:  return CheckDimension(1280u, 720u);
	case SUPERRES_1080p: return CheckDimension(2048u, 1088u);
	case SUPERRES_1440p: return CheckDimension(2560u, 1440u);
	default:             return false;
	}
}

const UINT dither_size = 32;

struct VERTEX {
	DirectX::XMFLOAT3 Pos;
	DirectX::XMFLOAT2 TexCoord;
};

struct PS_EXTSHADER_CONSTANTS {
	DirectX::XMFLOAT2 pxy; // pixel size in normalized coordinates
	DirectX::XMFLOAT2 wh;  // width and height of texture
	uint32_t counter;      // rendered frame counter
	float clock;           // some time in seconds
	float reserved1;
	float reserved2;
};

static_assert(sizeof(PS_EXTSHADER_CONSTANTS) % 16 == 0);

static void FillVertices(VERTEX (&Vertices)[4], const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	const float src_dx = 1.0f / srcW;
	const float src_dy = 1.0f / srcH;
	float src_l = src_dx * srcRect.left;
	float src_r = src_dx * srcRect.right;
	const float src_t = src_dy * srcRect.top;
	const float src_b = src_dy * srcRect.bottom;

	POINT points[4];
	switch (iRotation) {
	case 90:
		points[0] = { -1, +1 };
		points[1] = { +1, +1 };
		points[2] = { -1, -1 };
		points[3] = { +1, -1 };
		break;
	case 180:
		points[0] = { +1, +1 };
		points[1] = { +1, -1 };
		points[2] = { -1, +1 };
		points[3] = { -1, -1 };
		break;
	case 270:
		points[0] = { +1, -1 };
		points[1] = { -1, -1 };
		points[2] = { +1, +1 };
		points[3] = { -1, +1 };
		break;
	default:
		points[0] = { -1, -1 };
		points[1] = { -1, +1 };
		points[2] = { +1, -1 };
		points[3] = { +1, +1 };
	}

	if (bFlip) {
		std::swap(src_l, src_r);
	}

	// Vertices for drawing whole texture
	// 2 ___4
	//  |\ |
	// 1|_\|3
	Vertices[0] = { {(float)points[0].x, (float)points[0].y, 0}, {src_l, src_b} };
	Vertices[1] = { {(float)points[1].x, (float)points[1].y, 0}, {src_l, src_t} };
	Vertices[2] = { {(float)points[2].x, (float)points[2].y, 0}, {src_r, src_b} };
	Vertices[3] = { {(float)points[3].x, (float)points[3].y, 0}, {src_r, src_t} };
}

static HRESULT CreateVertexBuffer(ID3D11Device* pDevice, ID3D11Buffer** ppVertexBuffer,
	const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	ASSERT(ppVertexBuffer);
	ASSERT(*ppVertexBuffer == nullptr);

	VERTEX Vertices[4];
	FillVertices(Vertices, srcW, srcH, srcRect, iRotation, bFlip);

	D3D11_BUFFER_DESC BufferDesc = { sizeof(Vertices), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
	D3D11_SUBRESOURCE_DATA InitData = { Vertices, 0, 0 };

	HRESULT hr = pDevice->CreateBuffer(&BufferDesc, &InitData, ppVertexBuffer);
	DLogIf(FAILED(hr), L"CreateVertexBuffer() : CreateBuffer() failed with error {}", HR2Str(hr));

	return hr;
}

static HRESULT FillVertexBuffer(ID3D11DeviceContext* pDeviceContext, ID3D11Buffer* pVertexBuffer,
	const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	ASSERT(pVertexBuffer);

	VERTEX Vertices[4];
	FillVertices(Vertices, srcW, srcH, srcRect, iRotation, bFlip);

	D3D11_MAPPED_SUBRESOURCE mr;
	HRESULT hr = pDeviceContext->Map(pVertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"FillVertexBuffer() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &Vertices, sizeof(Vertices));
	pDeviceContext->Unmap(pVertexBuffer, 0);

	return hr;
}

static void TextureBlt11(
	ID3D11DeviceContext* pDeviceContext,
	ID3D11RenderTargetView* pRenderTargetView, D3D11_VIEWPORT& viewport,
	ID3D11InputLayout* pInputLayout,
	ID3D11VertexShader* pVertexShader,
	ID3D11PixelShader* pPixelShader,
	ID3D11ShaderResourceView* pShaderResourceViews,
	ID3D11SamplerState* pSampler,
	ID3D11Buffer* pConstantBuffer,
	ID3D11Buffer* pVertexBuffer)
{
	ASSERT(pDeviceContext);
	ASSERT(pRenderTargetView);
	ASSERT(pShaderResourceViews);

	const UINT Stride = sizeof(VERTEX);
	const UINT Offset = 0;

	// Set resources
	pDeviceContext->IASetInputLayout(pInputLayout);
	pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
	pDeviceContext->RSSetViewports(1, &viewport);
	pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
	pDeviceContext->VSSetShader(pVertexShader, nullptr, 0);
	pDeviceContext->PSSetShader(pPixelShader, nullptr, 0);
	pDeviceContext->PSSetShaderResources(0, 1, &pShaderResourceViews);
	pDeviceContext->PSSetSamplers(0, 1, &pSampler);
	pDeviceContext->PSSetConstantBuffers(0, 1, &pConstantBuffer);
	pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	pDeviceContext->IASetVertexBuffers(0, 1, &pVertexBuffer, &Stride, &Offset);

	// Draw textured quad onto render target
	pDeviceContext->Draw(4, 0);

	ID3D11ShaderResourceView* views[1] = {};
	pDeviceContext->PSSetShaderResources(0, 1, views);
}

//
// CDX11VideoProcessor
//

HRESULT CDX11VideoProcessor::AlphaBlt(
	ID3D11ShaderResourceView* pShaderResource,
	ID3D11Texture2D* pRenderTarget,
	ID3D11Buffer* pVertexBuffer,
	D3D11_VIEWPORT* pViewPort,
	ID3D11SamplerState* pSampler)
{
	ID3D11RenderTargetView* pRenderTargetView;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);

	if (S_OK == hr) {
		UINT Stride = sizeof(VERTEX);
		UINT Offset = 0;

		// Set resources
		m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
		m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
		m_pDeviceContext->RSSetViewports(1, pViewPort);
		m_pDeviceContext->OMSetBlendState(m_pAlphaBlendState, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
		m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
		m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
		m_pDeviceContext->PSSetShaderResources(0, 1, &pShaderResource);
		m_pDeviceContext->PSSetSamplers(0, 1, &pSampler);
		m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		m_pDeviceContext->IASetVertexBuffers(0, 1, &pVertexBuffer, &Stride, &Offset);

		// Draw textured quad onto render target
		m_pDeviceContext->Draw(4, 0);

		pRenderTargetView->Release();
	}
	DLogIf(FAILED(hr), L"AlphaBlt() : CreateRenderTargetView() failed with error {}", HR2Str(hr));

	return hr;
}

HRESULT CDX11VideoProcessor::TextureCopyRect(
	const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
	const CRect& srcRect, const CRect& destRect,
	ID3D11PixelShader* pPixelShader, ID3D11Buffer* pConstantBuffer,
	const int iRotation, const bool bFlip)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"TextureCopyRect() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, iRotation, bFlip);
	if (FAILED(hr)) {
		return hr;
	}

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)destRect.left;
	VP.TopLeftY = (FLOAT)destRect.top;
	VP.Width    = (FLOAT)destRect.Width();
	VP.Height   = (FLOAT)destRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, pPixelShader, Tex.pShaderResource, m_pSamplerPoint, pConstantBuffer, m_pVertexBuffer);

	return hr;
}

HRESULT CDX11VideoProcessor::TextureResizeShader(
	const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
	const CRect& srcRect, const CRect& dstRect,
	ID3D11PixelShader* pPixelShader,
	const int iRotation, const bool bFlip)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::TextureResizeShader() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, iRotation, bFlip);
	if (FAILED(hr)) {
		return hr;
	}

	const FLOAT constants[][4] = {
		{(float)Tex.desc.Width, (float)Tex.desc.Height, 1.0f / Tex.desc.Width, 1.0f / Tex.desc.Height},
		{(float)srcRect.Width() / dstRect.Width(), (float)srcRect.Height() / dstRect.Height(), 0, 0}
	};

	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pResizeShaderConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::TextureResizeShader() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pResizeShaderConstantBuffer, 0);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)dstRect.left;
	VP.TopLeftY = (FLOAT)dstRect.top;
	VP.Width = (FLOAT)dstRect.Width();
	VP.Height = (FLOAT)dstRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, pPixelShader, Tex.pShaderResource, m_pSamplerPoint, m_pResizeShaderConstantBuffer, m_pVertexBuffer);

	return hr;
}

// CDX11VideoProcessor

CDX11VideoProcessor::CDX11VideoProcessor(CMpcVideoRenderer* pFilter, const Settings_t& config, HRESULT& hr)
	: CVideoProcessor(pFilter)
{
	m_bShowStats           = config.bShowStats;
	m_iResizeStats         = config.iResizeStats;
	m_iTexFormat           = config.iTexFormat;
	m_VPFormats            = config.VPFmts;
	m_iVPDeinterlacing     = config.iVPDeinterlacing;
	m_bDeintDouble         = config.bDeintDouble;
	m_bVPScaling           = config.bVPScaling;
	m_iVPSuperRes          = config.iVPSuperRes;
	m_iMaxineOperation     = config.iMaxineOperation;
	m_iMaxineSourceMode    = config.iMaxineSourceMode;
	m_iMaxineQuality       = config.iMaxineQuality;
	m_iMaxineScale         = config.iMaxineScale;
	m_iMaxineOversample    = config.iMaxineOversample;
	m_iMaxineSourceLimit   = config.iMaxineSourceLimit;
	m_iMaxineDenoise       = config.iMaxineDenoise;
	m_iMaxineDeblur        = config.iMaxineDeblur;
	m_iMaxinePipeline      = config.iMaxinePipeline;
	m_iMaxineGPU           = config.iMaxineGPU;
	m_iMaxineAutoBitrate   = config.iMaxineAutoBitrate;
	m_iMaxineStrength     = 100;
	m_iMaxineAmount       = std::clamp(config.iMaxineAmount, 0, 100);
	m_iMaxineBlend        = config.iMaxineBlend;
	m_iFrameInterpolationMode = config.iFrameInterpolationMode;
	m_iFrameInterpolationSourceLimit = config.iFrameInterpolationSourceLimit;
	m_iFrameInterpolationMaxOutput = config.iFrameInterpolationMaxOutput;
	m_iFrameInterpolationGPU = config.iFrameInterpolationGPU;
	m_bFrameInterpolationFallback = config.bFrameInterpolationFallback;
	m_bVPRTXVideoHDR       = config.bVPRTXVideoHDR;
	m_iChromaScaling       = config.iChromaScaling;
	m_iUpscaling           = config.iUpscaling;
	m_iDownscaling         = config.iDownscaling;
	m_bInterpolateAt50pct  = config.bInterpolateAt50pct;
	m_bUseDither           = config.bUseDither;
	m_bDeintBlend          = config.bDeintBlend;
	m_iSwapEffect          = config.iSwapEffect;
	m_bVBlankBeforePresent = config.bVBlankBeforePresent;
	m_bAdjustPresentTime   = config.bAdjustPresentTime;
	m_bHdrPreferDoVi       = config.bHdrPreferDoVi;
	m_bHdrPassthrough      = config.bHdrPassthrough;
	m_bHdrLocalToneMapping = config.bHdrLocalToneMapping;
	m_iHdrLocalToneMappingType = config.iHdrLocalToneMappingType;
	m_bHdrLocalMeasurePeak = config.bHdrLocalMeasurePeak;
	m_iHdrDoviToneMappingType = config.iHdrDoviToneMappingType;
	m_iHdrDisplayMaxNits   = config.iHdrDisplayMaxNits;
	m_iHdrToggleDisplay    = config.iHdrToggleDisplay;
	m_iHdrOsdBrightness    = config.iHdrOsdBrightness;
	m_bConvertToSdr        = config.bConvertToSdr;
	m_bSdrToneMapping      = config.iSdrToneMappingType != SDRTM_Fixed;
	m_bSdrMeasurePeak      = config.iSdrToneMappingType == SDRTM_Measured;
	m_iSdrPeakWindowMs     = config.iSdrPeakWindowMs;
	m_iSdrPeakFloorNits    = config.iSdrPeakFloorNits;
	m_bSdrPeakSceneCuts    = config.bSdrPeakSceneCuts;
	m_iSDRDisplayNits      = config.iSDRDisplayNits;
	m_iSdrEnhanceMode      = config.iSdrEnhanceMode;
	m_iSdrEnhanceContrast  = config.iSdrEnhanceContrast;
	m_iSdrEnhancePivot     = config.iSdrEnhancePivot;
	m_iSdrEnhanceVibrance  = config.iSdrEnhanceVibrance;
	m_iSdrEnhanceSkinProtection = config.iSdrEnhanceSkinProtection;

	m_nCurrentAdapter = -1;

	hr = CreateDXGIFactory1(IID_IDXGIFactory1, (void**)&m_pDXGIFactory1);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CDX11VideoProcessor() : CreateDXGIFactory1() failed with error {}", HR2Str(hr));
		return;
	}

	// set default ProcAmp ranges and values
	SetDefaultDXVA2ProcAmpRanges(m_DXVA2ProcAmpRanges);
	SetDefaultDXVA2ProcAmpValues(m_DXVA2ProcAmpValues);

	pOrigSetWindowPosDX11 = SetWindowPos;
	auto ret = HookFunc(&pOrigSetWindowPosDX11, pNewSetWindowPosDX11);
	DLogIf(!ret, L"CDX11VideoProcessor::CDX11VideoProcessor() : hook for SetWindowPos() fail");

	pOrigSetWindowLongADX11 = SetWindowLongA;
	ret = HookFunc(&pOrigSetWindowLongADX11, pNewSetWindowLongADX11);
	DLogIf(!ret, L"CDX11VideoProcessor::CDX11VideoProcessor() : hook for SetWindowLongA() fail");

	MH_EnableHook(MH_ALL_HOOKS);

	CComPtr<IDXGIAdapter> pDXGIAdapter;
	for (UINT adapter = 0; m_pDXGIFactory1->EnumAdapters(adapter, &pDXGIAdapter) != DXGI_ERROR_NOT_FOUND; ++adapter) {
		CComPtr<IDXGIOutput> pDXGIOutput;
		for (UINT output = 0; pDXGIAdapter->EnumOutputs(output, &pDXGIOutput) != DXGI_ERROR_NOT_FOUND; ++output) {
			DXGI_OUTPUT_DESC desc{};
			if (SUCCEEDED(pDXGIOutput->GetDesc(&desc))) {
				DisplayConfig_t displayConfig = {};
				if (GetDisplayConfig(desc.DeviceName, displayConfig)) {
					m_hdrModeStartState[desc.DeviceName] = displayConfig.HDREnabled();
				}
			}

			pDXGIOutput.Release();
		}

		pDXGIAdapter.Release();
	}
}

CDX11VideoProcessor::~CDX11VideoProcessor()
{
	for (const auto& [displayName, state] : m_hdrModeSavedState) {
		DisplayConfig_t displayConfig = {};
		if (GetDisplayConfig(displayName.c_str(), displayConfig)) {
			if (displayConfig.HDRSupported() && displayConfig.HDREnabled() != state) {
				const auto ret = ToggleHDR(displayConfig, state);
				DLogIf(!ret, L"CDX11VideoProcessor::~CDX11VideoProcessor() : Toggle HDR {} for '{}' failed", state ? L"ON" : L"OFF", displayName);
			}
		}
	}

	m_pFilter->m_pSubPicQueue.Release();
	m_pSubPicAllocator.Release();

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();

	ReleaseDevice();

	m_pDXGIFactory1.Release();

	MH_RemoveHook(SetWindowPos);
	MH_RemoveHook(SetWindowLongA);
}

void CDX11VideoProcessor::FillDisplayParams()
{
	m_bHdrPassthroughSupport = false;
	m_bHdrDisplayModeEnabled = false;
	m_DisplayBitsPerChannel = 8;
	m_DisplaySize = CSize(0, 0);

	m_bACMEnabled = false;

	MONITORINFOEXW mi = { sizeof(mi) };
	if (GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), reinterpret_cast<LPMONITORINFO>(&mi))) {
		m_DisplaySize = CSize(
			std::max<LONG>(0, mi.rcMonitor.right - mi.rcMonitor.left),
			std::max<LONG>(0, mi.rcMonitor.bottom - mi.rcMonitor.top));
	}
	DisplayConfig_t displayConfig = {};

	if (GetDisplayConfig(mi.szDevice, displayConfig)) {
		if (displayConfig.width && displayConfig.height) {
			m_DisplaySize = CSize(displayConfig.width, displayConfig.height);
		}
		m_bHdrDisplayModeEnabled = displayConfig.HDREnabled();
		m_bHdrPassthroughSupport = displayConfig.HDRSupported() && m_bHdrDisplayModeEnabled;
		m_DisplayBitsPerChannel = displayConfig.bitsPerChannel;

		m_bACMEnabled = !m_bHdrDisplayModeEnabled && displayConfig.ACMEnabled();

#ifdef _DEBUG
		auto displayDesc = std::format(L"\nDisplay: {} {}", mi.szDevice, DisplayConfigToString(displayConfig));
		if (displayConfig.bitsPerChannel) {
			auto colenc = ColorEncodingToString(displayConfig.colorEncoding);
			if (colenc) {
				displayDesc.append(std::format(L"\n  Color: {} {}-bit", colenc, displayConfig.bitsPerChannel));
				if (displayConfig.HDRSupported()) {
					displayDesc.append(L", HDR10: ");
					displayDesc.append(displayConfig.HDREnabled() ? L"on" : L"off");

					if (IsWindows11_24H2OrGreater()) {
						auto ColorModeToStr = [](DISPLAYCONFIG_ADVANCED_COLOR_MODE ColorMode) {
							std::wstring str;
#define UNPACK_VALUE(VALUE) case VALUE: str = L"" #VALUE; break;
							switch (ColorMode) {
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_SDR);
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG);
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR);
								default:
									str = std::to_wstring(static_cast<int>(ColorMode));
							};
#undef UNPACK_VALUE

							return str;
						};

						const auto& colors = displayConfig.windows1124H2Colors;
						displayDesc.append(std::format(L"\n         Advanced Color: Supported: {}, Active: {}, Limited by OS policy: {}, HDR is supported: {}",
													   colors.advancedColorSupported, colors.advancedColorActive,
													   colors.advancedColorLimitedByPolicy, colors.highDynamicRangeSupported));
						displayDesc.append(std::format(L"\n                         HDR enabled: {}, Wide supported: {}, Wide enabled: {}",
													   colors.highDynamicRangeUserEnabled, colors.wideColorSupported,
													   colors.wideColorUserEnabled));
						displayDesc.append(std::format(L"\n                         Display color mode: {}", ColorModeToStr(colors.activeColorMode)));
					} else {
						const auto& colors = displayConfig.advancedColor;
						displayDesc.append(std::format(L"\n         Advanced Color: Supported: {}, Enabled: {}, Wide forced: {}, Force disabled: {}",
													   colors.advancedColorSupported, colors.advancedColorEnabled,
													   colors.wideColorEnforced, colors.advancedColorForceDisabled));
					}
				}
			}
		}

		DLog(L"CDX11VideoProcessor::FillDisplayParams():{}", displayDesc);
#endif
	}
}

HRESULT CDX11VideoProcessor::Init(const HWND hwnd, const bool displayHdrChanged, bool* pChangeDevice/* = nullptr*/)
{
	DLog(L"CDX11VideoProcessor::Init()");

	const bool bWindowChanged = displayHdrChanged || (m_hWnd != hwnd);
	g_hWnd = m_hWnd = hwnd;

	FillDisplayParams();

	if (m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen) {
		m_srcVideoTransferFunction = 0;
	}

	if (!m_pDXGIFactory1->IsCurrent()) {
		m_pDXGIFactory1.Release();

		auto hr = CreateDXGIFactory1(IID_IDXGIFactory1, (void**)&m_pDXGIFactory1);
		if (FAILED(hr)) {
			DLog(L"CDX11VideoProcessor::Init() : CreateDXGIFactory1() failed with error {}", HR2Str(hr));
			return E_FAIL;
		}
	}

	IDXGIAdapter* pDXGIAdapter = nullptr;
	const UINT currentAdapter = GetAdapter(hwnd, m_pDXGIFactory1, &pDXGIAdapter);
	CheckPointer(pDXGIAdapter, E_FAIL);
	if (m_nCurrentAdapter == currentAdapter) {
		SAFE_RELEASE(pDXGIAdapter);

		SetCallbackDevice();

		if (m_hWnd &&
				(!m_pDXGISwapChain1 || m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen || bWindowChanged)) {
			InitSwapChain(bWindowChanged);
			UpdateStatsStatic();
			m_pFilter->OnDisplayModeChange();
		}

		return S_OK;
	}
	m_nCurrentAdapter = currentAdapter;

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();
	ReleaseDevice();

	D3D_FEATURE_LEVEL featureLevels[] = {
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
	};
	D3D_FEATURE_LEVEL featurelevel;

	ID3D11Device *pDevice = nullptr;

	HRESULT hr = D3D11CreateDevice(
		pDXGIAdapter,
		D3D_DRIVER_TYPE_UNKNOWN,
		nullptr,
#ifdef _DEBUG
		D3D11_CREATE_DEVICE_DEBUG,
#else
		0,
#endif
		featureLevels,
		std::size(featureLevels),
		D3D11_SDK_VERSION,
		&pDevice,
		&featurelevel,
		nullptr);
#ifdef _DEBUG
	if (hr == DXGI_ERROR_SDK_COMPONENT_MISSING || (hr == E_FAIL && !IsWindows8OrGreater())) {
		DLog(L"WARNING: D3D11 debugging messages will not be displayed");
		hr = D3D11CreateDevice(
			pDXGIAdapter,
			D3D_DRIVER_TYPE_UNKNOWN,
			nullptr,
			0,
			featureLevels,
			std::size(featureLevels),
			D3D11_SDK_VERSION,
			&pDevice,
			&featurelevel,
			nullptr);
	}
#endif
	SAFE_RELEASE(pDXGIAdapter);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::Init() : D3D11CreateDevice() failed with error {}", HR2Str(hr));
		return hr;
	}

	DLog(L"CDX11VideoProcessor::Init() : D3D11CreateDevice() successfully with feature level {}.{}", (featurelevel >> 12), (featurelevel >> 8) & 0xF);

	hr = SetDevice(pDevice, nullptr);
	pDevice->Release();

	if (S_OK == hr) {
		if (pChangeDevice) {
			*pChangeDevice = true;
		}
	}

	if (m_VendorId == PCIV_INTEL && CPUInfo::HaveSSE41()) {
		m_pCopyGpuFn = CopyGpuFrame_SSE41;
	} else {
		m_pCopyGpuFn = CopyPlaneAsIs;
	}

	return hr;
}

bool CDX11VideoProcessor::Initialized() const
{
	return (m_pDevice.p != nullptr && m_pDeviceContext.p != nullptr);
}

void CDX11VideoProcessor::ReleaseVP()
{
	DLog(L"CDX11VideoProcessor::ReleaseVP()");

	m_pFilter->ResetStreamingTimes2();
	m_RenderStats.Reset();

	if (m_pDeviceContext) {
		m_pDeviceContext->ClearState();
	}

	ResetFrameInterpolation();
	m_MaxineVSR.Reset();
	m_MaxineDenoise.Reset();
	m_MaxineDeblur.Reset();
	m_bMaxineVSRUsed = false;
	m_MaxineVSRInputSize = CSize(0, 0);
	m_MaxineVSRSize = CSize(0, 0);
	m_iMaxineResolvedMode = -1;
	m_bMaxineOversampleClamped = false;
	m_bMaxineOversampleGuarded = false;
	m_bMaxineNativeStrengthUsed = false;
	m_strMaxinePipeline.clear();
	m_strMaxineRuntimeInfo.clear();
	m_TexMaxineInput.Release();
	m_TexMaxineVSR.Release();
	m_TexMaxineDenoise.Release();
	m_TexMaxineDeblur.Release();
	m_MaxineAmountSource.Release();
	m_TexMaxineAmountEnhanced.Release();
	m_TexMaxineAmountBaseline.Release();
	m_TexMaxineAmountVPBaseline.Release();
	m_MaxineAmountExpectedTexture = nullptr;
	m_bMaxineAmountPending = false;
	m_bMaxineAmountBaselineOriented = false;
	m_pPSMaxineAmount.Release();
	m_pPSMaxineMix.Release();
	m_pMaxineAmountConstants.Release();
	m_TexFrameInterpolationInput.Release();
	m_TexSrcVideo.Release();
	m_TexConvertOutput.Release();
	m_TexRifeConvertOutput.Release();
	m_TexResize.Release();
	m_TexsPostScale.Release();
	m_TexsRifePostScale.Release();
	m_TexRifeSharpenInput.Release();

	m_PSConvColorData.Release();
	m_pDoviCurvesConstantBuffer.Release();

	m_D3D11VP.ReleaseVideoProcessor();
	m_RifeVsrConvertVP.ReleaseVideoProcessor();
	m_RifeUpscaleVP.ReleaseVideoProcessor();
	m_TexRifeVsrNV12.Release();
	m_TexRifeUpscaleOutput.Release();
	m_bRifeUpscaleAttempted = m_bRifeUpscaleUsed = false;
	m_strRifeUpscaleStatus.clear();
	m_strCorrection = nullptr;

	m_srcParams      = {};
	m_srcDXGIFormat  = DXGI_FORMAT_UNKNOWN;
	m_pCopyPlaneFn   = CopyPlaneAsIs;
	m_srcWidth       = 0;
	m_srcHeight      = 0;
}

void CDX11VideoProcessor::ReleaseDevice()
{
	DLog(L"CDX11VideoProcessor::ReleaseDevice()");

	{
		std::lock_guard lock(m_RifeCopyFenceMutex);
		m_RifeCopyFence.reset();
	}
	ReleaseVP();
	m_D3D11VP.ReleaseVideoDevice();
	m_RifeVsrConvertVP.ReleaseVideoDevice();
	m_RifeUpscaleVP.ReleaseVideoDevice();

	m_StatsBackground.InvalidateDeviceObjects();
	m_Font3D.InvalidateDeviceObjects();
	m_Rect3D.InvalidateDeviceObjects();

	m_Underlay.InvalidateDeviceObjects();
	m_Lines.InvalidateDeviceObjects();
	m_SyncLine.InvalidateDeviceObjects();

	m_TexDither.Release();
	m_bAlphaBitmapEnable = false;
	m_pAlphaBitmapVertex.Release();
	m_TexAlphaBitmap.Release();

	ClearPreScaleShaders();
	ClearPostScaleShaders();
	m_pPSCorrection.Release();
	ReleaseHdrMeasure();
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();

	m_pPSHDR10ToneMapping.Release();
	m_pPSSdrEnhance.Release();
	m_pSdrEnhanceConstants.Release();
	m_pPSRifeSharpen.Release();
	m_pRifeSharpenBounds.Release();
	m_SdrEnhanceTimer.Release();

	m_pShaderUpscaleX.Release();
	m_pShaderUpscaleY.Release();
	m_pShaderDownscaleX.Release();
	m_pShaderDownscaleY.Release();
	m_strShaderX = nullptr;
	m_strShaderY = nullptr;
	m_pPSFinalPass.Release();

	m_pCorrectionConstants.Release();
	m_pPostScaleConstants.Release();

	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();

#if TEST_SHADER
	m_pPS_TEST.Release();
#endif

	m_pVSimpleInputLayout.Release();
	m_pVS_Simple.Release();
	m_pPS_Simple.Release();
	m_pPS_BitmapToFrame.Release();
	m_pSamplerPoint.Release();
	m_pSamplerLinear.Release();
	m_pSamplerDither.Release();
	m_pAlphaBlendState.Release();

	m_Alignment.texture.Release();
	m_Alignment.cformat = {};
	m_Alignment.cx = {};

	m_pVertexBuffer.Release();
	m_pResizeShaderConstantBuffer.Release();
	m_pHalfOUtoInterlaceConstantBuffer.Release();
	m_pFinalPassConstantBuffer.Release();

	if (m_pDeviceContext) {
		// need ClearState() (see ReleaseVP()) and Flush() for ID3D11DeviceContext when using DXGI_SWAP_EFFECT_DISCARD in Windows 8/8.1
		m_pDeviceContext->Flush();
	}
	m_pDeviceContext.Release();
	m_bCallbackDeviceIsSet = false;

#if (1 && _DEBUG)
	if (m_pDevice) {
		ID3D11Debug* pDebugDevice = nullptr;
		HRESULT hr2 = m_pDevice->QueryInterface(IID_PPV_ARGS(&pDebugDevice));
		if (S_OK == hr2) {
			hr2 = pDebugDevice->ReportLiveDeviceObjects(D3D11_RLDO_DETAIL | D3D11_RLDO_IGNORE_INTERNAL);
			ASSERT(S_OK == hr2);
		}
		SAFE_RELEASE(pDebugDevice);
	}
#endif

	m_pDevice.Release();
}

void CDX11VideoProcessor::ReleaseSwapChain()
{
	m_TexRifeSharpenInput.Release();
	if (m_pDXGISwapChain1) {
		m_pDXGISwapChain1->SetFullscreenState(FALSE, nullptr);
	}
	m_pDXGIOutput.Release();
	m_pDXGISwapChain4.Release();
	m_pDXGISwapChainMedia.Release();
	m_pDXGISwapChain1.Release();
	m_DxgiPresentCallTiming.Clear();
	m_DxgiPresentationMode.store(-1, std::memory_order_relaxed);
	m_DxgiMediaStatsHr.store(E_PENDING, std::memory_order_relaxed);
	m_DxgiPresentationModeChanges.store(0, std::memory_order_relaxed);
	m_DxgiMediaStatsPollCountdown = 0;

	m_MaxDisplayLuminance = 0;
}

UINT CDX11VideoProcessor::GetPostScaleSteps()
{
	UINT nSteps = m_pPostScaleShaders.size();
	if (m_pPSCorrection) {
		nSteps++;
	}
	if (m_pPSHDR10ToneMapping) {
		nSteps++;
	}
	if (SdrEnhanceActive()) {
		nSteps++;
	}
	if (m_pPSHalfOUtoInterlace) {
		nSteps++;
	}
	if (m_bFinalPass) {
		nSteps++;
	}
	return nSteps;
}

HRESULT CDX11VideoProcessor::CreatePShaderFromResource(ID3D11PixelShader** ppPixelShader, UINT resid)
{
	if (!m_pDevice || !ppPixelShader) {
		return E_POINTER;
	}

	LPVOID data;
	DWORD size;
	HRESULT hr = GetDataFromResource(data, size, resid);
	if (FAILED(hr)) {
		return hr;
	}

	return m_pDevice->CreatePixelShader(data, size, nullptr, ppPixelShader);
}

void CDX11VideoProcessor::SetShaderConvertColorParams()
{
	mp_cmat cmatrix;

	if (m_Dovi.bValid) {
		const float brightness = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Brightness) / 255;
		const float contrast   = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Contrast);

		for (int i = 0; i < 3; i++) {
			cmatrix.m[i][0] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 0] * contrast;
			cmatrix.m[i][1] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 1] * contrast;
			cmatrix.m[i][2] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 2] * contrast;
		}

		for (int i = 0; i < 3; i++) {
			cmatrix.c[i] = brightness;
			for (int j = 0; j < 3; j++) {
				cmatrix.c[i] -= cmatrix.m[i][j] * m_Dovi.msd.ColorMetadata.ycc_to_rgb_offset[j];
			}
		}

		m_PSConvColorData.bEnable = true;
	}
	else {
		mp_csp_params csp_params;
		set_colorspace(m_srcExFmt, csp_params.color);
		csp_params.brightness = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Brightness) / 255;
		csp_params.contrast   = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Contrast);
		csp_params.hue        = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Hue) / 180 * acos(-1);
		csp_params.saturation = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation);
		csp_params.gray       = m_srcParams.CSType == CS_GRAY;

		csp_params.input_bits = csp_params.texture_bits = m_srcParams.CDepth;

		mp_get_csp_matrix(&csp_params, &cmatrix);

		m_PSConvColorData.bEnable =
			m_srcParams.CSType == CS_YUV ||
			m_srcParams.cformat == CF_GBRP8 || m_srcParams.cformat == CF_GBRP10 || m_srcParams.cformat == CF_GBRP16 ||
			csp_params.gray ||
			fabs(csp_params.brightness) > 1e-4f || fabs(csp_params.contrast - 1.0f) > 1e-4f;
	}

	PS_COLOR_TRANSFORM cbuffer = {
		{cmatrix.m[0][0], cmatrix.m[0][1], cmatrix.m[0][2], 0},
		{cmatrix.m[1][0], cmatrix.m[1][1], cmatrix.m[1][2], 0},
		{cmatrix.m[2][0], cmatrix.m[2][1], cmatrix.m[2][2], 0},
		{cmatrix.c[0],    cmatrix.c[1],    cmatrix.c[2],    0},
	};

	if (m_srcParams.cformat == CF_GBRP8 || m_srcParams.cformat == CF_GBRP10 || m_srcParams.cformat == CF_GBRP16) {
		std::swap(cbuffer.cm_r.x, cbuffer.cm_r.y); std::swap(cbuffer.cm_r.y, cbuffer.cm_r.z);
		std::swap(cbuffer.cm_g.x, cbuffer.cm_g.y); std::swap(cbuffer.cm_g.y, cbuffer.cm_g.z);
		std::swap(cbuffer.cm_b.x, cbuffer.cm_b.y); std::swap(cbuffer.cm_b.y, cbuffer.cm_b.z);
	}
	else if (m_srcParams.CSType == CS_GRAY) {
		cbuffer.cm_g.x = cbuffer.cm_g.y;
		cbuffer.cm_g.y = 0;
		cbuffer.cm_b.x = cbuffer.cm_b.z;
		cbuffer.cm_b.z = 0;
	}

	if (m_PSConvColorData.pConstants) {
		m_pDeviceContext->UpdateSubresource(m_PSConvColorData.pConstants, 0, nullptr, &cbuffer, 0, 0);
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_PSConvColorData.pConstants));
	}
}

// The peak that the HDR to SDR conversion maps onto the display's white: what the file claims,
// clamped to something usable.  0 means the Fixed method, which leaves the fixed curve in place.
float CDX11VideoProcessor::GetSdrToneMappingPeak() const
{
	if (!m_bSdrToneMapping) {
		return 0.0f;
	}
	const auto& meta = m_hdr10.bValid ? m_hdr10 : m_lastHdr10;
	return SdrToneMappingPeakNits(
		meta.bValid ? static_cast<float>(meta.hdr10.MaxContentLightLevel) : 0.0f,
		meta.bValid ? static_cast<float>(meta.hdr10.MaxMasteringLuminance) : 0.0f, // in nits, as CopySample stores it
		m_Dovi.bValid ? &m_Dovi.msd : nullptr,
		m_iSDRDisplayNits);
}

// Tuning of the per-frame peak measurement
constexpr UINT  kHdrHistBins       = 1024;    // must match HIST_BINS in cs_hdr_hist.hlsl and cs_hdr_resolve.hlsl
constexpr float kHdrPeakFraction   = 1.0e-4f; // share of pixels that may be brighter than the reported peak
constexpr float kHdrReleaseSeconds = 1.0f;    // time for the peak to relax towards a lower measurement, with no window
constexpr float kHdrSceneCutPQ     = 0.10f;   // a change larger than this (in PQ) is taken as a scene change
constexpr float kHdrNoSceneCutPQ   = 2.0f;    // more than any change in mean PQ can be: the window never restarts
constexpr UINT  kHdrStateHead      = 5;       // must match STATE_HEAD in cs_hdr_resolve.hlsl
constexpr UINT  kHdrWindowFrames   = 512;     // must match WINDOW_SIZE in cs_hdr_resolve.hlsl

bool CDX11VideoProcessor::HdrMeasureSupported() const
{
	return m_pDevice && m_pDevice->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
}

HRESULT CDX11VideoProcessor::InitHdrMeasure()
{
	if (m_pHdrStateBuffer) {
		return S_OK;
	}
	if (!HdrMeasureSupported()) {
		return E_NOTIMPL;
	}

	auto CreateCS = [this](CComPtr<ID3D11ComputeShader>& pShader, UINT resid) {
		LPVOID data;
		DWORD size;
		HRESULT hr = GetDataFromResource(data, size, resid);
		if (SUCCEEDED(hr)) {
			hr = m_pDevice->CreateComputeShader(data, size, nullptr, &pShader);
		}
		return hr;
	};

	HRESULT hr = CreateCS(m_pCSHdrHist, IDF_CS_11_HDR_HIST);
	if (SUCCEEDED(hr)) {
		hr = CreateCS(m_pCSHdrResolve, IDF_CS_11_HDR_RESOLVE);
	}

	// the histogram, one counter per bin
	if (SUCCEEDED(hr)) {
		const UINT zeros[kHdrHistBins] = {};
		const D3D11_BUFFER_DESC desc = {
			.ByteWidth = sizeof(zeros),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_UNORDERED_ACCESS,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = sizeof(UINT),
		};
		const D3D11_SUBRESOURCE_DATA init = { zeros, 0, 0 };
		hr = m_pDevice->CreateBuffer(&desc, &init, &m_pHdrHistBuffer);
	}
	if (SUCCEEDED(hr)) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = kHdrHistBins;
		hr = m_pDevice->CreateUnorderedAccessView(m_pHdrHistBuffer, &uavDesc, &m_pHdrHistUAV);
	}

	// the smoothed result and the window of frame peaks (see the layout in cs_hdr_resolve.hlsl)
	if (SUCCEEDED(hr)) {
		const float zeros[(kHdrStateHead + kHdrWindowFrames) * 4] = {};
		const D3D11_BUFFER_DESC desc = {
			.ByteWidth = sizeof(zeros),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = 4 * sizeof(float),
		};
		const D3D11_SUBRESOURCE_DATA init = { zeros, 0, 0 };
		hr = m_pDevice->CreateBuffer(&desc, &init, &m_pHdrStateBuffer);
	}
	if (SUCCEEDED(hr)) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = kHdrStateHead + kHdrWindowFrames;
		hr = m_pDevice->CreateUnorderedAccessView(m_pHdrStateBuffer, &uavDesc, &m_pHdrStateUAV);
	}
	if (SUCCEEDED(hr)) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.NumElements = 4;
		hr = m_pDevice->CreateShaderResourceView(m_pHdrStateBuffer, &srvDesc, &m_pHdrStateSRV);
	}

	// constants for the two passes
	if (SUCCEEDED(hr)) {
		D3D11_BUFFER_DESC desc = {
			.ByteWidth = sizeof(HdrMeasureConstants_t),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		hr = m_pDevice->CreateBuffer(&desc, nullptr, &m_pHdrMeasureConstants);
		if (SUCCEEDED(hr)) {
			desc.ByteWidth = sizeof(HdrResolveConstants_t);
			hr = m_pDevice->CreateBuffer(&desc, nullptr, &m_pHdrResolveConstants);
		}
	}

	// for the statistics only, so that a failure here is not fatal
	{
		const D3D11_BUFFER_DESC desc = {
			.ByteWidth = 64,
			.Usage = D3D11_USAGE_STAGING,
			.CPUAccessFlags = D3D11_CPU_ACCESS_READ,
		};
		m_pDevice->CreateBuffer(&desc, nullptr, &m_pHdrStateStaging);
	}

	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitHdrMeasure() : failed with error {}", HR2Str(hr));
		ReleaseHdrMeasure();
		return hr;
	}

	DLog(L"CDX11VideoProcessor::InitHdrMeasure() : ready");
	return S_OK;
}

void CDX11VideoProcessor::ReleaseHdrMeasure()
{
	m_bSdrMeasureActive = false;
	m_bHdrLocalMeasureActive = false;
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
	m_fHdrSmoothedPeakNits = 0.0f;

	m_pHdrStateStaging.Release();
	m_pHdrResolveConstants.Release();
	m_pHdrMeasureConstants.Release();
	m_pHdrStateSRV.Release();
	m_pHdrStateUAV.Release();
	m_pHdrStateBuffer.Release();
	m_pHdrHistUAV.Release();
	m_pHdrHistBuffer.Release();
	m_pCSHdrResolve.Release();
	m_pCSHdrHist.Release();
}

// Measures the frame the conversion is about to process and leaves the smoothed peak in
// m_pHdrStateBuffer, where the measuring variant of the conversion shader picks it up.
HRESULT CDX11VideoProcessor::MeasureHdrPeak(const Tex2D_t& tex, const CRect& rect)
{
	if (!(m_bSdrMeasureActive || m_bHdrLocalMeasureActive) || !m_pHdrStateBuffer || !tex.pShaderResource) {
		return E_ABORT;
	}

	CRect r;
	r.IntersectRect(rect, CRect(0, 0, tex.desc.Width, tex.desc.Height));
	if (r.IsRectEmpty()) {
		return S_FALSE;
	}

	float frameTime = m_rtAvgTimePerFrame > 0 ? static_cast<float>(m_rtAvgTimePerFrame) / 10000000.0f : 1.0f / 24.0f;
	if (m_bDoubleFrames) {
		frameTime *= 0.5f; // two Render() calls per source frame
	}
	frameTime = std::clamp(frameTime, 1.0f / 120.0f, 0.1f);

	const HdrMeasureConstants_t measureConstants = {
		{ static_cast<UINT>(r.left), static_cast<UINT>(r.top) },
		{ static_cast<UINT>(r.Width()), static_cast<UINT>(r.Height()) }
	};
	// the peak is the mean of the frame peaks over the window, restarted at a scene change if
	// that is wanted.  madVR never restarts it, so off is what matches madVR.
	const HdrResolveConstants_t resolveConstants = {
		frameTime, kHdrReleaseSeconds, m_bSdrPeakSceneCuts ? kHdrSceneCutPQ : kHdrNoSceneCutPQ, kHdrPeakFraction,
		m_iSdrPeakWindowMs / 1000.0f, static_cast<float>(m_iSdrPeakFloorNits)
	};
	m_pDeviceContext->UpdateSubresource(m_pHdrMeasureConstants, 0, nullptr, &measureConstants, 0, 0);
	m_pDeviceContext->UpdateSubresource(m_pHdrResolveConstants, 0, nullptr, &resolveConstants, 0, 0);

	// the previous pass may have left this texture bound as the render target
	m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);

	// pass 1: histogram of the frame
	ID3D11ShaderResourceView* pSRV = tex.pShaderResource;
	ID3D11UnorderedAccessView* pUAVs[2] = { m_pHdrHistUAV, m_pHdrStateUAV };
	m_pDeviceContext->CSSetShader(m_pCSHdrHist, nullptr, 0);
	m_pDeviceContext->CSSetShaderResources(0, 1, &pSRV);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, &m_pHdrMeasureConstants.p);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, pUAVs, nullptr);
	m_pDeviceContext->Dispatch((r.Width() + 31) / 32, (r.Height() + 31) / 32, 1);

	// pass 2: the peak from the histogram, smoothed over time
	pSRV = nullptr;
	m_pDeviceContext->CSSetShaderResources(0, 1, &pSRV);
	m_pDeviceContext->CSSetShader(m_pCSHdrResolve, nullptr, 0);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, &m_pHdrResolveConstants.p);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 2, pUAVs, nullptr);
	m_pDeviceContext->Dispatch(1, 1, 1);

	// leave nothing bound: the state buffer is read as a shader resource next
	ID3D11UnorderedAccessView* pNullUAVs[2] = {};
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 2, pNullUAVs, nullptr);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);

	return S_OK;
}

// Picks up the result of an earlier frame for the statistics. Never waits.
void CDX11VideoProcessor::ReadHdrMeasureStats()
{
	if (!m_bShowStats || !m_pHdrStateStaging || !m_pHdrStateBuffer) {
		m_bHdrStatsCopyPending = false;
		return;
	}

	if (m_bHdrStatsCopyPending) {
		D3D11_MAPPED_SUBRESOURCE mr;
		const HRESULT hr = m_pDeviceContext->Map(m_pHdrStateStaging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mr);
		if (SUCCEEDED(hr)) {
			const float* p = static_cast<const float*>(mr.pData); // see the layout in cs_hdr_resolve.hlsl
			m_fHdrMeasuredPeakNits = p[4];
			m_fHdrSmoothedPeakNits = p[6];
			m_pDeviceContext->Unmap(m_pHdrStateStaging, 0);
			m_bHdrStatsCopyPending = false;
		} else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
			m_bHdrStatsCopyPending = false;
		}
	}

	if (!m_bHdrStatsCopyPending) {
		const D3D11_BOX box = { 0, 0, 0, 64, 1, 1 }; // the head of the state, not the window behind it
		m_pDeviceContext->CopySubresourceRegion(m_pHdrStateStaging, 0, 0, 0, 0, m_pHdrStateBuffer, 0, &box);
		m_bHdrStatsCopyPending = true;
	}
}

void CDX11VideoProcessor::SetShaderLuminanceParams()
{
	FLOAT cbuffer[4] = { 10000.0f / m_iSDRDisplayNits, GetSdrToneMappingPeak(), 0, 0 };

	if (m_pCorrectionConstants) {
		m_pDeviceContext->UpdateSubresource(m_pCorrectionConstants, 0, nullptr, &cbuffer, 0, 0);
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pCorrectionConstants));
	}
}

// Dolby Vision with L1 metadata takes ST 2094-10, unless it is set to the HDR method.
int CDX11VideoProcessor::HdrLocalToneMappingType() const
{
	if (m_DoviExtensionMetadata.L1.present && m_iHdrDoviToneMappingType == 6) {
		return 6;
	}
	return m_iHdrLocalToneMappingType;
}

// With the measured peak on, every method gets the measuring variant, which needs shader model 5.0.
// Without it the plain shader tone maps from the metadata.
HRESULT CDX11VideoProcessor::CreateHDR10ToneMappingShader()
{
	m_bHdrLocalMeasureActive = m_bHdrLocalMeasurePeak && HdrMeasureSupported() && SUCCEEDED(InitHdrMeasure());
	return CreatePShaderFromResource(&m_pPSHDR10ToneMapping,
		m_bHdrLocalMeasureActive ? IDF_PS_11_HDR10_TONEMAP_MEASURED : IDF_PS_11_HDR10_TONEMAP);
}

void CDX11VideoProcessor::SetHDR10ShaderParams(float masteringMinLuminanceNits, float masteringMaxLuminanceNits,
											   float maxCLL, float maxFALL,
											   float displayMaxNits, int toneMappingType)
{
	if (masteringMinLuminanceNits <= 0.f) masteringMinLuminanceNits = 0.f;
	if (masteringMaxLuminanceNits <= 10.f) masteringMaxLuminanceNits = 1000.f;
	if (maxCLL <= 10.f) maxCLL = masteringMaxLuminanceNits;
	if (maxFALL <= 1.f) maxFALL = maxCLL;
	if (displayMaxNits < 100.f || displayMaxNits > 10000.f) displayMaxNits = 1000.f;
	if (toneMappingType < 1 || toneMappingType > 7) toneMappingType = 1;

	const HDRParamsConstantBuffer_t cbuffer = {
		masteringMinLuminanceNits, masteringMaxLuminanceNits,
		maxCLL, maxFALL,
		displayMaxNits, static_cast<UINT>(toneMappingType)
	};

	if (!m_pPSHDR10ToneMapping) {
		EXECUTE_ASSERT(S_OK == CreateHDR10ToneMappingShader());
		DLogIf(m_pPSHDR10ToneMapping, L"CDX11VideoProcessor::SetHDR10ShaderParams() : m_pPSHDR10ToneMapping({}) created", m_iHdrLocalToneMappingType);

		UpdatePostScaleTexures();
		UpdateStatsStatic(); // whether the peak is measured is only known now
	}

	if (m_pHDR10ToneMappingConstants) {
		if (memcmp(&m_lastHDRParamsConstantBuffer, &cbuffer, sizeof(cbuffer)) == 0) {
			return;
		}

		m_pDeviceContext->UpdateSubresource(m_pHDR10ToneMappingConstants, 0, nullptr, &cbuffer, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pHDR10ToneMappingConstants);
		if (FAILED(result)) {
			DLog(L"SetHDR10ShaderLuminanceParams() failed to create m_pHDR10ToneMappingConstants. Error: {}", result);
		}
		EXECUTE_ASSERT(S_OK == result);
	}

	m_lastHDRParamsConstantBuffer = cbuffer;
}

void CDX11VideoProcessor::SetDolbyVisionDynamicParams()
{
	const DoViDynamicConstantsBuffer_t cbuffer = {
		m_DoviExtensionMetadata.L2.trim_chroma_weight - 0.5f, m_DoviExtensionMetadata.L2.trim_saturation_gain - 0.5f,
		m_DoviExtensionMetadata.L2.trim_slope + 0.5f, m_DoviExtensionMetadata.L2.trim_offset - 0.5f, m_DoviExtensionMetadata.L2.trim_power + 0.5f,
		static_cast<UINT>(m_DoviExtensionMetadata.L2.present)
	};

	if (m_pDoViDynamicConstants) {
		if (memcmp(&m_lastDoViDynamicConstantsBuffer, &cbuffer, sizeof(cbuffer)) == 0) {
			return;
		}

		m_pDeviceContext->UpdateSubresource(m_pDoViDynamicConstants, 0, nullptr, &cbuffer, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoViDynamicConstants);
		if (FAILED(result))
		{
			DLog(L"SetDolbyVisionDynamicParams() failed to create m_pDoViDynamicConstants. Error: {}", result);
		}
		EXECUTE_ASSERT(S_OK == result);
	}

	m_lastDoViDynamicConstantsBuffer = cbuffer;

#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

HRESULT CDX11VideoProcessor::SetShaderDoviCurvesPoly()
{
	ASSERT(m_Dovi.bValid);

	PS_DOVI_POLY_CURVE polyCurves[3] = {};

	const float scale = 1.0f / ((1 << m_Dovi.msd.Header.bl_bit_depth) - 1);
	const float scale_coef = 1.0f / (1u << m_Dovi.msd.Header.coef_log2_denom);

	for (int c = 0; c < 3; c++) {
		const auto& curve = m_Dovi.msd.Mapping.curves[c];
		auto& out = polyCurves[c];

		const int num_coef = curve.num_pivots - 1;
		bool has_poly = false;
		bool has_mmr = false;

		for (int i = 0; i < num_coef; i++) {
			switch (curve.mapping_idc[i]) {
			case 0: // polynomial
				has_poly = true;
				out.coeffs_data[i].x = scale_coef * curve.poly_coef[i][0];
				out.coeffs_data[i].y = (curve.poly_order[i] >= 1) ? scale_coef * curve.poly_coef[i][1] : 0.0f;
				out.coeffs_data[i].z = (curve.poly_order[i] >= 2) ? scale_coef * curve.poly_coef[i][2] : 0.0f;
				out.coeffs_data[i].w = 0.0f; // order=0 signals polynomial
				break;
			case 1: // mmr
				has_mmr = true;
				// not supported, leave as is
				out.coeffs_data[i].x = 0.0f;
				out.coeffs_data[i].y = 1.0f;
				out.coeffs_data[i].z = 0.0f;
				out.coeffs_data[i].w = 0.0f;
				break;
			}
		}

		const int n = curve.num_pivots - 2;
		for (int i = 0; i < n; i++) {
			out.pivots_data[i].x = scale * curve.pivots[i + 1];
		}
		for (int i = n; i < 7; i++) {
			out.pivots_data[i].x = 1e9f;
		}
	}

	HRESULT hr;

	if (m_pDoviCurvesConstantBuffer) {
		D3D11_MAPPED_SUBRESOURCE mr;
		hr = m_pDeviceContext->Map(m_pDoviCurvesConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
		if (SUCCEEDED(hr)) {
			memcpy(mr.pData, &polyCurves, sizeof(polyCurves));
			m_pDeviceContext->Unmap(m_pDoviCurvesConstantBuffer, 0);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = { sizeof(polyCurves), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
		D3D11_SUBRESOURCE_DATA InitData = { &polyCurves, 0, 0 };
		hr = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoviCurvesConstantBuffer);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::SetShaderDoviCurves()
{
	ASSERT(m_Dovi.bValid);

	PS_DOVI_CURVE cbuffer[3] = {};

	for (int c = 0; c < 3; c++) {
		const auto& curve = m_Dovi.msd.Mapping.curves[c];
		auto& out = cbuffer[c];

		bool has_poly = false, has_mmr = false, mmr_single = true;
		uint32_t mmr_idx = 0, min_order = 3, max_order = 1;

		const float scale_coef = 1.0f / (1 << m_Dovi.msd.Header.coef_log2_denom);
		const int num_coef = curve.num_pivots - 1;
		for (int i = 0; i < num_coef; i++) {
			switch (curve.mapping_idc[i]) {
			case 0: // polynomial
				has_poly = true;
				out.coeffs_data[i].x = scale_coef * curve.poly_coef[i][0];
				out.coeffs_data[i].y = (curve.poly_order[i] >= 1) ? scale_coef * curve.poly_coef[i][1] : 0.0f;
				out.coeffs_data[i].z = (curve.poly_order[i] >= 2) ? scale_coef * curve.poly_coef[i][2] : 0.0f;
				out.coeffs_data[i].w = 0.0f; // order=0 signals polynomial
				break;
			case 1: // mmr
				min_order = std::min<int>(min_order, curve.mmr_order[i]);
				max_order = std::max<int>(max_order, curve.mmr_order[i]);
				mmr_single = !has_mmr;
				has_mmr = true;
				out.coeffs_data[i].x = scale_coef * curve.mmr_constant[i];
				out.coeffs_data[i].y = static_cast<float>(mmr_idx);
				out.coeffs_data[i].w = static_cast<float>(curve.mmr_order[i]);
				for (int j = 0; j < curve.mmr_order[i]; j++) {
					// store weights per order as two packed float4s
					out.mmr_data[mmr_idx].x = scale_coef * curve.mmr_coef[i][j][0];
					out.mmr_data[mmr_idx].y = scale_coef * curve.mmr_coef[i][j][1];
					out.mmr_data[mmr_idx].z = scale_coef * curve.mmr_coef[i][j][2];
					out.mmr_data[mmr_idx].w = 0.0f; // unused
					mmr_idx++;
					out.mmr_data[mmr_idx].x = scale_coef * curve.mmr_coef[i][j][3];
					out.mmr_data[mmr_idx].y = scale_coef * curve.mmr_coef[i][j][4];
					out.mmr_data[mmr_idx].z = scale_coef * curve.mmr_coef[i][j][5];
					out.mmr_data[mmr_idx].w = scale_coef * curve.mmr_coef[i][j][6];
					mmr_idx++;
				}
				break;
			}
		}

		const float scale = 1.0f / ((1 << m_Dovi.msd.Header.bl_bit_depth) - 1);
		const int n = curve.num_pivots - 2;
		for (int i = 0; i < n; i++) {
			out.pivots_data[i].x = scale * curve.pivots[i + 1];
		}
		for (int i = n; i < 7; i++) {
			out.pivots_data[i].x = 1e9f;
		}

		if (has_poly) {
			out.params.methods = PS_RESHAPE_POLY;
		}
		if (has_mmr) {
			out.params.methods |= PS_RESHAPE_MMR;
			out.params.mmr_single = mmr_single;
			out.params.min_order = min_order;
			out.params.max_order = max_order;
		}
	}

	HRESULT hr;

	if (m_pDoviCurvesConstantBuffer) {
		D3D11_MAPPED_SUBRESOURCE mr;
		hr = m_pDeviceContext->Map(m_pDoviCurvesConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
		if (SUCCEEDED(hr)) {
			memcpy(mr.pData, &cbuffer, sizeof(cbuffer));
			m_pDeviceContext->Unmap(m_pDoviCurvesConstantBuffer, 0);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = { sizeof(cbuffer), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		hr = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoviCurvesConstantBuffer);
	}

	return hr;
}

void CDX11VideoProcessor::UpdateTexParams(int cdepth)
{
	switch (m_iTexFormat) {
	case TEXFMT_AUTOINT:
		m_InternalTexFmt = (cdepth > 8 || m_bVPUseRTXVideoHDR) ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
		break;
	case TEXFMT_8INT:    m_InternalTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;     break;
	case TEXFMT_10INT:   m_InternalTexFmt = DXGI_FORMAT_R10G10B10A2_UNORM;  break;
	case TEXFMT_16FLOAT: m_InternalTexFmt = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
	default:
		ASSERT(FALSE);
	}
}

void CDX11VideoProcessor::UpdateRenderRect()
{
	m_renderRect.IntersectRect(m_videoRect, m_windowRect);
	UpdateScalingStrings();
}

void CDX11VideoProcessor::UpdateScalingStrings()
{
	const int w2 = m_videoRect.Width();
	const int h2 = m_videoRect.Height();
	const int k = m_bInterpolateAt50pct ? 2 : 1;
	int w1, h1;
	if (m_iRotation == 90 || m_iRotation == 270) {
		w1 = m_srcRectHeight;
		h1 = m_srcRectWidth;
	} else {
		w1 = m_srcRectWidth;
		h1 = m_srcRectHeight;
	}
	m_strShaderX = (w1 == w2) ? nullptr
		: (w1 > k * w2)
		? s_Downscaling11ResIDs[m_iDownscaling].description
		: s_Upscaling11ResIDs[m_iUpscaling].description;
	m_strShaderY = (h1 == h2) ? nullptr
		: (h1 > k * h2)
		? s_Downscaling11ResIDs[m_iDownscaling].description
		: s_Upscaling11ResIDs[m_iUpscaling].description;
}

void CDX11VideoProcessor::ShowToggleMessage(const std::wstring& message, UINT durationMs)
{
	std::lock_guard lock(m_ToggleMessageLock);
	m_ToggleMessage = message;
	m_ToggleMessageUntil = GetPreciseTick() + GetPreciseTicksPerSecondI() * durationMs / 1000;
}

HRESULT CDX11VideoProcessor::DrawToggleMessage(ID3D11Texture2D* pRenderTarget)
{
	std::wstring message;
	{
		std::lock_guard lock(m_ToggleMessageLock);
		if (m_ToggleMessage.empty()) {
			return S_OK;
		}
		if (GetPreciseTick() >= m_ToggleMessageUntil) {
			m_ToggleMessage.clear();
			return S_OK;
		}
		message = m_ToggleMessage;
	}

	SIZE textSize = {};
	if (FAILED(m_Font3D.GetTextExtent(message.c_str(), &textSize)) || !textSize.cx) {
		return S_OK;
	}
	ID3D11RenderTargetView* pRenderTargetView = nullptr;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (S_OK == hr) {
		// Top centre, clear of the statistics panel in the top-left corner.
		const SIZE rtSize = m_windowRect.Size();
		const int padX = textSize.cy / 2, padY = textSize.cy / 4;
		const int x = std::max<int>(padX, (rtSize.cx - textSize.cx) / 2);
		const int y = m_StatsTextPoint.y + padY;
		m_Rect3D.Set({ x - padX, y - padY, x + textSize.cx + padX, y + textSize.cy + padY }, rtSize, D3DCOLOR_ARGB(160, 0, 0, 0));
		m_Rect3D.Draw(pRenderTargetView, rtSize);
		hr = m_Font3D.Draw2DText(pRenderTargetView, rtSize, static_cast<float>(x), static_cast<float>(y),
			D3DCOLOR_XRGB(255, 255, 255), message.c_str());
		pRenderTargetView->Release();
	}
	return hr;
}

void CDX11VideoProcessor::CalcStatsParams()
{
	if (m_pDeviceContext && !m_windowRect.IsRectEmpty()) {
		SIZE rtSize = m_windowRect.Size();

		if (S_OK == m_Font3D.CreateFontBitmap(L"Consolas", m_StatsFontH, 0)) {
			SIZE charSize = m_Font3D.GetMaxCharMetric();
			m_StatsRect.right  = m_StatsRect.left + 61 * charSize.cx + 5 + 3;
			m_StatsRect.bottom = m_StatsRect.top + 19 * charSize.cy + 5 + 3;
		}
		m_StatsBackground.Set(m_StatsRect, rtSize, D3DCOLOR_ARGB(80, 0, 0, 0));

		CalcGraphParams();
		m_Underlay.Set(m_GraphRect, rtSize, D3DCOLOR_ARGB(80, 0, 0, 0));

		m_Lines.ClearPoints(rtSize);
		POINT points[2];
		const int linestep = 20 * m_Yscale;
		for (int y = m_GraphRect.top + (m_Yaxis - m_GraphRect.top) % (linestep); y < m_GraphRect.bottom; y += linestep) {
			points[0] = { m_GraphRect.left,  y };
			points[1] = { m_GraphRect.right, y };
			m_Lines.AddPoints(points, std::size(points), (y == m_Yaxis) ? D3DCOLOR_XRGB(150, 150, 255) : D3DCOLOR_XRGB(100, 100, 255));
		}
		m_Lines.UpdateVertexBuffer();
	}
}

HRESULT CDX11VideoProcessor::MemCopyToTexSrcVideo(const BYTE* srcData, const int srcPitch)
{
	HRESULT hr = S_FALSE;
	D3D11_MAPPED_SUBRESOURCE mappedResource = {};

	if (m_TexSrcVideo.pTexture2) {
		hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			m_pCopyPlaneFn(m_srcHeight, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, srcPitch);
			m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture, 0);

			hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture2, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
			if (SUCCEEDED(hr)) {
				const UINT cromaH = m_srcHeight / m_srcParams.pDX11Planes->div_chroma_h;
				const int cromaPitch = (m_TexSrcVideo.pTexture3) ? srcPitch / m_srcParams.pDX11Planes->div_chroma_w : srcPitch;
				srcData += srcPitch * m_srcHeight;
				m_pCopyPlaneFn(cromaH, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, cromaPitch);
				m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture2, 0);

				if (m_TexSrcVideo.pTexture3) {
					hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture3, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
					if (SUCCEEDED(hr)) {
						srcData += cromaPitch * cromaH;
						m_pCopyPlaneFn(cromaH, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, cromaPitch);
						m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture3, 0);
					}
				}
			}
		}
	} else {
		hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			const BYTE* src = (srcPitch < 0) ? srcData + srcPitch * (1 - (int)m_srcLines) : srcData;
			m_pCopyPlaneFn(m_srcLines, (BYTE*)mappedResource.pData, mappedResource.RowPitch, src, srcPitch);
			m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture, 0);
		}
	}

	return hr;
}

HRESULT CDX11VideoProcessor::SetDevice(ID3D11Device *pDevice, ID3D11DeviceContext *pContext)
{
	DLog(L"CDX11VideoProcessor::SetDevice()");

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();
	ReleaseDevice();

	CheckPointer(pDevice, E_POINTER);

	HRESULT hr = pDevice->QueryInterface(IID_PPV_ARGS(&m_pDevice));
	if (FAILED(hr)) {
		return hr;
	}
	if (pContext) {
		hr = pContext->QueryInterface(IID_PPV_ARGS(&m_pDeviceContext));
		if (FAILED(hr)) {
			return hr;
		}
	} else {
		m_pDevice->GetImmediateContext1(&m_pDeviceContext);
	}

	// for d3d11 subtitles
	CComQIPtr<ID3D10Multithread> pMultithread(m_pDeviceContext);
	pMultithread->SetMultithreadProtected(TRUE);

	CComPtr<IDXGIDevice> pDXGIDevice;
	hr = m_pDevice->QueryInterface(IID_PPV_ARGS(&pDXGIDevice));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : QueryInterface(IDXGIDevice) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	CComPtr<IDXGIAdapter> pDXGIAdapter;
	hr = pDXGIDevice->GetAdapter(&pDXGIAdapter);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : GetAdapter(IDXGIAdapter) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	DXGI_ADAPTER_DESC dxgiAdapterDesc = {};
	hr = pDXGIAdapter->GetDesc(&dxgiAdapterDesc);
	if (SUCCEEDED(hr)) {
		m_VendorId = dxgiAdapterDesc.VendorId;
		m_strAdapterDescription = std::format(L"{} ({:04X}:{:04X})", dxgiAdapterDesc.Description, dxgiAdapterDesc.VendorId, dxgiAdapterDesc.DeviceId);
		DLog(L"Graphics DXGI adapter: {}", m_strAdapterDescription);
	}

	HRESULT hr2 = m_D3D11VP.InitVideoDevice(m_pDevice, m_pDeviceContext, m_VendorId);
	DLogIf(FAILED(hr2), L"CDX11VideoProcessor::SetDevice() : InitVideoDevice failed with error {}", HR2Str(hr2));

	D3D11_SAMPLER_DESC SampDesc = {};
	SampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	SampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	SampDesc.MinLOD = 0;
	SampDesc.MaxLOD = D3D11_FLOAT32_MAX;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerPoint));

	SampDesc.Filter = D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT; // linear interpolation for magnification
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerLinear));

	SampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	SampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	SampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerDither));

	D3D11_BLEND_DESC bdesc = {};
	bdesc.RenderTarget[0].BlendEnable = TRUE;
	bdesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	bdesc.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA;
	bdesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	bdesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	bdesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
	bdesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	bdesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBlendState(&bdesc, &m_pAlphaBlendState));

	LPVOID data;
	DWORD size;
	EXECUTE_ASSERT(S_OK == GetDataFromResource(data, size, IDF_VS_11_SIMPLE));
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateVertexShader(data, size, nullptr, &m_pVS_Simple));

	D3D11_INPUT_ELEMENT_DESC Layout[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}
	};
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateInputLayout(Layout, std::size(Layout), data, size, &m_pVSimpleInputLayout));

	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_Simple, IDF_PS_11_SIMPLE));

#if TEST_SHADER
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_TEST, IDF_PS_11_TEST));
#endif

	D3D11_BUFFER_DESC BufferDesc = { sizeof(VERTEX) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pVertexBuffer));

	BufferDesc = { sizeof(FLOAT) * 4 * 2, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pResizeShaderConstantBuffer));

	BufferDesc = { sizeof(FLOAT) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pHalfOUtoInterlaceConstantBuffer));
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pFinalPassConstantBuffer));

	BufferDesc = { sizeof(PS_EXTSHADER_CONSTANTS), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pPostScaleConstants));

	CComPtr<IDXGIFactory1> pDXGIFactory1;
	hr = pDXGIAdapter->GetParent(IID_PPV_ARGS(&pDXGIFactory1));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : GetParent(IDXGIFactory1) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	hr = pDXGIFactory1->QueryInterface(IID_PPV_ARGS(&m_pDXGIFactory2));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : QueryInterface(IDXGIFactory2) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	HRESULT hr3 = m_Font3D.InitDeviceObjects(m_pDevice, m_pDeviceContext);
	DLogIf(FAILED(hr3), L"m_Font3D.InitDeviceObjects() failed with error {}", HR2Str(hr3));
	if (SUCCEEDED(hr3)) {
		hr3 = m_StatsBackground.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Rect3D.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Underlay.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Lines.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_SyncLine.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		DLogIf(FAILED(hr3), L"Geometric primitives InitDeviceObjects() failed with error {}", HR2Str(hr3));
	}
	ASSERT(S_OK == hr3);

	if (m_pFilter->m_inputMT.IsValid()) {
		if (!InitMediaType(&m_pFilter->m_inputMT)) {
			ReleaseDevice();
			return E_FAIL;
		}
	}

	if (m_hWnd) {
		hr = InitSwapChain(false);
		if (FAILED(hr)) {
			ReleaseDevice();
			return hr;
		}
	}

	SetCallbackDevice();
	UpdateSubPic();

	SetStereo3dTransform(m_iStereo3dTransform);

	HRESULT hr4 = m_TexDither.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, dither_size, dither_size, Tex2D_DynamicShaderWrite);
	if (S_OK == hr4) {
		hr4 = GetDataFromResource(data, size, IDF_DITHER_32X32_FLOAT16);
		if (S_OK == hr4) {
			D3D11_MAPPED_SUBRESOURCE mappedResource;
			hr4 = m_pDeviceContext->Map(m_TexDither.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
			if (S_OK == hr4) {
				uint16_t* src = (uint16_t*)data;
				BYTE* dst = (BYTE*)mappedResource.pData;
				for (UINT y = 0; y < dither_size; y++) {
					uint16_t* pUInt16 = reinterpret_cast<uint16_t*>(dst);
					for (UINT x = 0; x < dither_size; x++) {
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
					}
					src += dither_size;
					dst += mappedResource.RowPitch;
				}
				m_pDeviceContext->Unmap(m_TexDither.pTexture, 0);
			}
		}
		if (FAILED(hr4)) {
			m_TexDither.Release();
		}
	}

	m_pFilter->OnDisplayModeChange();
	UpdateStatsStatic();
	UpdateStatsByWindow();
	UpdateStatsByDisplay();

	return hr;
}

HRESULT CDX11VideoProcessor::InitSwapChain(bool bWindowChanged)
{
	DLog(L"CDX11VideoProcessor::InitSwapChain() - {}", m_pFilter->m_bExclusiveScreen ? L"fullscreen" : L"window");
	CheckPointer(m_pDXGIFactory2, E_FAIL);

	ReleaseSwapChain();

	auto bFullscreenChange = m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen;
	m_bExclusiveScreen = m_pFilter->m_bExclusiveScreen;

	if (bFullscreenChange || bWindowChanged) {
		HandleHDRToggle();
		UpdateBitmapShader();

		if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR10orHLG()) {
			m_bHdrAllowSwitchDisplay = false;
			InitMediaType(&m_pFilter->m_inputMT);
			m_bHdrAllowSwitchDisplay = true;

			if (m_pDXGISwapChain1) {
				DLog(L"CDX11VideoProcessor::InitSwapChain() - SwapChain was created during the call to InitMediaType(), exit");
				return S_OK;
			}
		}
	}

	const auto bHdrOutput = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && (SourceIsHDR() || m_bVPUseRTXVideoHDR);
	const auto b10BitOutput = bHdrOutput || Preferred10BitOutput();
	m_SwapChainFmt = b10BitOutput ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

	HRESULT hr = S_OK;
	DXGI_SWAP_CHAIN_DESC1 desc1 = {};

	if (m_bExclusiveScreen) {
		MONITORINFOEXW mi = { sizeof(mi) };
		GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &mi);
		const CRect rc(mi.rcMonitor);

		desc1.Width = rc.Width();
		desc1.Height = rc.Height();
		desc1.Format = m_SwapChainFmt;
		desc1.SampleDesc.Count = 1;
		desc1.SampleDesc.Quality = 0;
		desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		if ((m_iSwapEffect == SWAPEFFECT_Flip && IsWindows8OrGreater()) || bHdrOutput) {
			desc1.BufferCount = bHdrOutput ? 6 : 2;
			desc1.Scaling = DXGI_SCALING_NONE;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		} else { // SWAPEFFECT_Discard or Windows 7
			desc1.BufferCount = 1;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		}
		desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

		DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc = {};
		fullscreenDesc.RefreshRate.Numerator = 0;
		fullscreenDesc.RefreshRate.Denominator = 1;
		fullscreenDesc.Windowed = FALSE;

		g_bCreateSwapChain = true;
		hr = m_pDXGIFactory2->CreateSwapChainForHwnd(m_pDevice, m_hWnd, &desc1, &fullscreenDesc, nullptr, &m_pDXGISwapChain1);
		g_bCreateSwapChain = false;
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::InitSwapChain() : CreateSwapChainForHwnd(fullscreen) failed with error {}", HR2Str(hr));

		m_lastFullscreenHMonitor = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY);
	}
	else {
		desc1.Width = std::max(8, m_windowRect.Width());
		desc1.Height = std::max(8, m_windowRect.Height());
		desc1.Format = m_SwapChainFmt;
		desc1.SampleDesc.Count = 1;
		desc1.SampleDesc.Quality = 0;
		desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		if ((m_iSwapEffect == SWAPEFFECT_Flip && IsWindows8OrGreater()) || bHdrOutput) {
			desc1.BufferCount = bHdrOutput ? 6 : 2;
			desc1.Scaling = DXGI_SCALING_NONE;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		} else { // SWAPEFFECT_Discard or Windows 7
			desc1.BufferCount = 1;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		}
		desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

		DLogIf(m_windowRect.Width() < 8 || m_windowRect.Height() < 8,
			L"CDX11VideoProcessor::InitSwapChain() : Invalid window size {}x{}, use {}x{}",
			m_windowRect.Width(), m_windowRect.Height(), desc1.Width, desc1.Height);

		hr = m_pDXGIFactory2->CreateSwapChainForHwnd(m_pDevice, m_hWnd, &desc1, nullptr, nullptr, &m_pDXGISwapChain1);
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::InitSwapChain() : CreateSwapChainForHwnd() failed with error {}", HR2Str(hr));

		m_lastFullscreenHMonitor = nullptr;
	}

	if (m_pDXGISwapChain1) {
		m_UsedSwapEffect = desc1.SwapEffect;
		const HRESULT mediaHr = m_pDXGISwapChain1->QueryInterface(IID_PPV_ARGS(&m_pDXGISwapChainMedia));
		m_DxgiMediaStatsHr.store(mediaHr, std::memory_order_relaxed);

		HRESULT hr2 = m_pDXGISwapChain1->GetContainingOutput(&m_pDXGIOutput);

		m_currentSwapChainColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		if (bHdrOutput) {
			hr2 = m_pDXGISwapChain1->QueryInterface(IID_PPV_ARGS(&m_pDXGISwapChain4));

			if (m_pDXGIFactory1) {
				[&] {
					const auto hMonitor = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST);

					CComPtr<IDXGIAdapter1> pDXGIAdapter;
					for (UINT i = 0; m_pDXGIFactory1->EnumAdapters1(i, &pDXGIAdapter) != DXGI_ERROR_NOT_FOUND; ++i) {
						CComPtr<IDXGIOutput> pDXGIOutput;
						for (UINT j = 0; pDXGIAdapter->EnumOutputs(j, &pDXGIOutput) != DXGI_ERROR_NOT_FOUND; ++j) {
							DXGI_OUTPUT_DESC desc;
							if (SUCCEEDED(pDXGIOutput->GetDesc(&desc)) && desc.Monitor == hMonitor) {
								CComPtr<IDXGIOutput6> pDXGIOutput6;
								if (SUCCEEDED(pDXGIOutput->QueryInterface(IID_PPV_ARGS(&pDXGIOutput6)))) {
									DXGI_OUTPUT_DESC1 desc;
									if (SUCCEEDED(pDXGIOutput6->GetDesc1(&desc))) {
										auto MaxLuminance = static_cast<UINT>(desc.MaxLuminance);
										if (MaxLuminance != m_MaxDisplayLuminance) {
											m_MaxDisplayLuminance = MaxLuminance;
											m_pFilter->UpdateDisplayInfo();
										}
									}
								}

								return;
							}

							pDXGIOutput.Release();
						}

						pDXGIAdapter.Release();
					}

				}();
			}
		}
	}

	return hr;
}

BOOL CDX11VideoProcessor::VerifyMediaType(const CMediaType* pmt)
{
	const auto& FmtParams = GetFmtConvParams(pmt);
	if (FmtParams.VP11Format == DXGI_FORMAT_UNKNOWN && FmtParams.DX11Format == DXGI_FORMAT_UNKNOWN) {
		return FALSE;
	}

	const BITMAPINFOHEADER* pBIH = GetBIHfromVIHs(pmt);
	if (!pBIH) {
		return FALSE;
	}

	if (pBIH->biWidth <= 0 || !pBIH->biHeight) {
		return FALSE;
	}

	return TRUE;
}

bool CDX11VideoProcessor::HandleHDRToggle()
{
	CAutoLock cRendererLock(&m_HDRToggleLock);

	m_bHdrDisplaySwitching = true;
	bool bRet = false;
	bool bEnableHDR = false;

	if (!m_bHDRModeChangeOutside) {
		if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR()) {
			MONITORINFOEXW mi = { sizeof(mi) };
			GetMonitorInfoW(m_lastFullscreenHMonitor ? m_lastFullscreenHMonitor : MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
			DisplayConfig_t displayConfig = {};

			if (GetDisplayConfig(mi.szDevice, displayConfig)) {
				if (displayConfig.HDRSupported() && m_iHdrToggleDisplay) {
					bool bHDREnabled = false;
					std::wstring deviceName(mi.szDevice);
					if (auto it = m_hdrModeStartState.find(deviceName); it != m_hdrModeStartState.end()) {
						bHDREnabled = it->second;
					}

					const bool bNeedToggleOn = !displayConfig.HDREnabled() &&
											   (m_iHdrToggleDisplay == HDRTD_On || m_iHdrToggleDisplay == HDRTD_OnOff
											   || m_bExclusiveScreen || m_bFullScreen && (m_iHdrToggleDisplay == HDRTD_On_Fullscreen || m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen));
					const bool bNeedToggleOff = displayConfig.HDREnabled() &&
												!bHDREnabled && (!m_bExclusiveScreen || !m_bFullScreen) && m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen;
					DLog(L"HandleHDRToggle() : {}, {}", bNeedToggleOn, bNeedToggleOff);
					if (bNeedToggleOn) {
						bRet = ToggleHDR(displayConfig, true);
						DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR ON failed");

						if (bRet) {
							bEnableHDR = true;
							m_hdrModeSavedState.try_emplace(std::move(deviceName), false);
						}
					} else if (bNeedToggleOff) {
						bRet = ToggleHDR(displayConfig, false);
						DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR OFF failed");

						if (bRet) {
							m_hdrModeSavedState.try_emplace(std::move(deviceName), true);
						}
					}
				}
			}
		} else if (m_iHdrToggleDisplay) {
			MONITORINFOEXW mi = { sizeof(mi) };
			GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
			DisplayConfig_t displayConfig = {};

			if (GetDisplayConfig(mi.szDevice, displayConfig)) {
				// check if HDR was already enabled in Windows before starting
				bool bWindowsHDREnabled = false;
				std::wstring deviceName(mi.szDevice);
				if (auto it = m_hdrModeStartState.find(deviceName); it != m_hdrModeStartState.end()) {
					bWindowsHDREnabled = it->second;
				}

				if (displayConfig.HDRSupported() && displayConfig.HDREnabled() &&
						(!bWindowsHDREnabled || m_iHdrToggleDisplay == HDRTD_OnOff || (m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen && m_bExclusiveScreen))) {
					bRet = ToggleHDR(displayConfig, false);
					DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR OFF failed");

					if (bRet) {
						m_hdrModeSavedState.try_emplace(std::move(deviceName), true);
					}
				}
			}
		}
	}

	if (bRet) {
		Sleep(100);
		FillDisplayParams();

		for (int i = 0; i < 5 && bEnableHDR && !m_bHdrDisplayModeEnabled; i++) {
			Sleep(100);
			FillDisplayParams();
		}
	}

	m_bHdrDisplaySwitching = false;

	return bRet;
}

bool CDX11VideoProcessor::ToggleHDR(const DisplayConfig_t& displayConfig, const bool bEnableAdvancedColor)
{
	DLog(L"ToggleHDR() : {} for '{}'", bEnableAdvancedColor, displayConfig.displayName);

	auto GetCurrentDisplayMode = [](LPCWSTR lpszDeviceName) -> std::optional<DEVMODEW> {
		DEVMODEW devmode = {};
		devmode.dmSize = sizeof(DEVMODEW);
		auto ret = EnumDisplaySettingsW(lpszDeviceName, ENUM_CURRENT_SETTINGS, &devmode);
		if (ret) {
			return devmode;
		}

		return {};
	};

	auto beforeModeOpt = GetCurrentDisplayMode(displayConfig.displayName);

	LONG ret = 1;

	if (IsWindows11_24H2OrGreater()) {
		DISPLAYCONFIG_SET_HDR_STATE setHdrState = {};
		setHdrState.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(DISPLAYCONFIG_DEVICE_INFO_SET_HDR_STATE);
		setHdrState.header.size = sizeof(setHdrState);
		setHdrState.header.adapterId = displayConfig.modeTarget.adapterId;
		setHdrState.header.id = displayConfig.modeTarget.id;
		setHdrState.enableHdr = bEnableAdvancedColor ? 1 : 0;

		ret = DisplayConfigSetDeviceInfo(&setHdrState.header);
		DLogIf(ERROR_SUCCESS != ret, L"ToggleHDR() : DisplayConfigSetDeviceInfo(DISPLAYCONFIG_SET_HDR_STATE) with '{}' failed with error {}", bEnableAdvancedColor, HR2Str(HRESULT_FROM_WIN32(ret)));
	} else {
		DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE setColorState = {};
		setColorState.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
		setColorState.header.size = sizeof(setColorState);
		setColorState.header.adapterId = displayConfig.modeTarget.adapterId;
		setColorState.header.id = displayConfig.modeTarget.id;
		setColorState.enableAdvancedColor = bEnableAdvancedColor ? 1 : 0;

		ret = DisplayConfigSetDeviceInfo(&setColorState.header);
		DLogIf(ERROR_SUCCESS != ret, L"ToggleHDR() : DisplayConfigSetDeviceInfo(DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE) with '{}' failed with error {}", bEnableAdvancedColor, HR2Str(HRESULT_FROM_WIN32(ret)));
	}

	if (ret == ERROR_SUCCESS) {
		m_bDisplayModeChangeAfterHDRToggle = true;

		if (beforeModeOpt.has_value()) {
			auto afterModeOpt = GetCurrentDisplayMode(displayConfig.displayName);
			if (afterModeOpt.has_value()) {
				auto& beforeMode = *beforeModeOpt;
				auto& afterMode = *afterModeOpt;
				if (beforeMode.dmPelsWidth != afterMode.dmPelsWidth || beforeMode.dmPelsHeight != afterMode.dmPelsHeight
						|| beforeMode.dmBitsPerPel != afterMode.dmBitsPerPel || beforeMode.dmDisplayFrequency != afterMode.dmDisplayFrequency) {
					DLog(L"ToggleHDR() : Display mode changed from {}x{}@{} to {}x{}@{}, restoring",
						 beforeMode.dmPelsWidth, beforeMode.dmPelsHeight, beforeMode.dmDisplayFrequency,
						 afterMode.dmPelsWidth, afterMode.dmPelsHeight, afterMode.dmDisplayFrequency);

					auto ret = ChangeDisplaySettingsExW(displayConfig.displayName, &beforeMode, nullptr, CDS_FULLSCREEN, nullptr);
					DLogIf(DISP_CHANGE_SUCCESSFUL != ret, L"ToggleHDR() : ChangeDisplaySettingsExW() failed with error {}", HR2Str(HRESULT_FROM_WIN32(ret)));

					m_bDisplayModeChangeAfterHDRToggle = true;
				}
			}
		}
	}

	return ret == ERROR_SUCCESS;
}

BOOL CDX11VideoProcessor::InitMediaType(const CMediaType* pmt)
{
	DLog(L"CDX11VideoProcessor::InitMediaType()");

	if (!VerifyMediaType(pmt)) {
		return FALSE;
	}

	ReleaseVP();

	auto FmtParams = GetFmtConvParams(pmt);

	const BITMAPINFOHEADER* pBIH = nullptr;
	m_decExFmt.value = 0;

	if (pmt->formattype == FORMAT_VideoInfo2) {
		const VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)pmt->pbFormat;
		pBIH = &vih2->bmiHeader;
		m_srcRect = vih2->rcSource;
		m_srcAspectRatioX = vih2->dwPictAspectRatioX;
		m_srcAspectRatioY = vih2->dwPictAspectRatioY;
		if (FmtParams.CSType == CS_YUV && (vih2->dwControlFlags & (AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT))) {
			m_decExFmt.value = vih2->dwControlFlags;
			m_decExFmt.SampleFormat = AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT; // ignore other flags
		}
		m_bInterlaced = (vih2->dwInterlaceFlags & AMINTERLACE_IsInterlaced);
		m_rtAvgTimePerFrame = vih2->AvgTimePerFrame;
		m_dwSourceBitRate = vih2->dwBitRate;
	}
	else if (pmt->formattype == FORMAT_VideoInfo) {
		const VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)pmt->pbFormat;
		pBIH = &vih->bmiHeader;
		m_srcRect = vih->rcSource;
		m_srcAspectRatioX = 0;
		m_srcAspectRatioY = 0;
		m_bInterlaced = 0;
		m_rtAvgTimePerFrame = vih->AvgTimePerFrame;
		m_dwSourceBitRate = vih->dwBitRate;
	}
	else {
		return FALSE;
	}

	m_pFilter->m_FrameStats.SetStartFrameDuration(m_rtAvgTimePerFrame);
	m_pFilter->m_bValidBuffer = false;

	UINT biWidth  = pBIH->biWidth;
	UINT biHeight = labs(pBIH->biHeight);

	m_srcLines = biHeight * FmtParams.PitchCoeff / 2;
	m_srcPitch = biWidth * FmtParams.Packsize;
	switch (FmtParams.cformat) {
	case CF_YUY2:
	case CF_UYVY:
		m_srcPitch = ALIGN(m_srcPitch, 4);
		break;
	case CF_v210:
		m_srcPitch = ALIGN((biWidth + 5) / 6 * 16, 128);
		break;
	case CF_r210:
		m_srcPitch = ALIGN(m_srcPitch, 256); // 64 pixels
		break;
	default:
		if (pBIH->biCompression == BI_RGB) {
			m_srcPitch = ALIGN(m_srcPitch, 4);
			if (pBIH->biHeight > 0) {
				m_srcPitch = -m_srcPitch;
			}
		}
	}

	UINT origW = biWidth;
	UINT origH = biHeight;
	if (pmt->FormatLength() == VR_EXRADATA_POS + sizeof(VR_Extradata)) {
		const VR_Extradata* vrextra = reinterpret_cast<VR_Extradata*>(pmt->pbFormat + VR_EXRADATA_POS);
		if (vrextra->QueryWidth == pBIH->biWidth && vrextra->QueryHeight == pBIH->biHeight && vrextra->Compression == pBIH->biCompression
				// the format block can come from any upstream filter; a zero or negative frame size
				// would turn the empty-rcSource fallback below into a 0x0 rect and divide by zero
				&& vrextra->FrameWidth > 0 && vrextra->FrameHeight != 0) {
			origW  = vrextra->FrameWidth;
			origH = abs(vrextra->FrameHeight);
		}
	}

	// An empty rcSource means the whole frame (DirectShow convention). Checking only for an
	// all-zero rect let a degenerate one such as {5,5,5,5} through, and a 0x0 source rect
	// then divided by std::gcd(0, 0) == 0 below.
	if (m_srcRect.IsRectEmpty()) {
		m_srcRect.SetRect(0, 0, origW, origH);
	}
	m_srcRectWidth  = m_srcRect.Width();
	m_srcRectHeight = m_srcRect.Height();

	m_srcExFmt = SpecifyExtendedFormat(m_decExFmt, FmtParams, m_srcRectWidth, m_srcRectHeight);

	bool disableD3D11VP = false;
	switch (FmtParams.cformat) {
	case CF_NV12: disableD3D11VP = !m_VPFormats.bNV12; break;
	case CF_P010:
	case CF_P016: disableD3D11VP = !m_VPFormats.bP01x;  break;
	case CF_YUY2: disableD3D11VP = !m_VPFormats.bYUY2;  break;
	default:      disableD3D11VP = !m_VPFormats.bOther; break;
	}
	if (m_srcExFmt.VideoTransferMatrix == VIDEOTRANSFERMATRIX_YCgCo || m_Dovi.bValid) {
		disableD3D11VP = true;
	}
	if (FmtParams.CSType == CS_RGB && m_VendorId == PCIV_NVIDIA) {
		// D3D11 VP does not work correctly if RGB32 with odd frame width (source or target) on Nvidia adapters
		disableD3D11VP = true;
	}
	if (disableD3D11VP) {
		FmtParams.VP11Format = DXGI_FORMAT_UNKNOWN;
	}

	const auto frm_gcd = std::gcd(m_srcRectWidth, m_srcRectHeight);
	const auto srcFrameARX = m_srcRectWidth / frm_gcd;
	const auto srcFrameARY = m_srcRectHeight / frm_gcd;

	if (!m_srcAspectRatioX || !m_srcAspectRatioY) {
		m_srcAspectRatioX = srcFrameARX;
		m_srcAspectRatioY = srcFrameARY;
		m_srcAnamorphic = false;
	}
	else {
		const auto ar_gcd = std::gcd(m_srcAspectRatioX, m_srcAspectRatioY);
		m_srcAspectRatioX /= ar_gcd;
		m_srcAspectRatioY /= ar_gcd;
		m_srcAnamorphic = (srcFrameARX != m_srcAspectRatioX || srcFrameARY != m_srcAspectRatioY);
	}

	UpdateUpscalingShaders();
	UpdateDownscalingShaders();

	m_pPSCorrection.Release();
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();
	m_PSConvColorData.bEnable = false;

	m_pPSHDR10ToneMapping.Release();
	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();

	UpdateTexParams(FmtParams.CDepth);

	if (m_bHdrAllowSwitchDisplay && m_srcVideoTransferFunction != m_srcExFmt.VideoTransferFunction) {
		auto ret = HandleHDRToggle();
		if (!ret && ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && m_bHdrPassthroughSupport && SourceIsHDR10orHLG() && !m_pDXGISwapChain4)) {
			ret = true;
		}
		if (ret) {
			ReleaseSwapChain();
			Init(m_hWnd, false);
		}
	}

	if (Preferred10BitOutput() && m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
		ReleaseSwapChain();
		Init(m_hWnd, false);
	}

	m_srcVideoTransferFunction = m_srcExFmt.VideoTransferFunction;

	HRESULT hr = E_NOT_VALID_STATE;

	// D3D11 Video Processor
	if (FmtParams.VP11Format != DXGI_FORMAT_UNKNOWN) {
		hr = InitializeD3D11VP(FmtParams, origW, origH, pmt);
		if (SUCCEEDED(hr)) {
			UINT resId = 0;
			m_pCorrectionConstants.Release();
			m_bSdrMeasureActive = false;
			bool bTransFunc22 = m_srcExFmt.VideoTransferFunction == DXVA2_VideoTransFunc_22
								|| m_srcExFmt.VideoTransferFunction == DXVA2_VideoTransFunc_709
								|| m_srcExFmt.VideoTransferFunction == DXVA2_VideoTransFunc_240M;

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 && !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) && m_bConvertToSdr) {
				if (m_bSdrToneMapping) {
					// a separate shader, so the one used by the Fixed method is untouched
					m_bSdrMeasureActive = m_bSdrMeasurePeak && HdrMeasureSupported() && SUCCEEDED(InitHdrMeasure());
					if (m_bSdrMeasureActive) {
						resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR_TM_MEASURED : IDF_PS_11_FIXCONVERT_PQ_TO_SDR_TM_MEASURED;
						m_strCorrection = L"PQ to SDR, tone mapped, measured";
					} else {
						resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR_TM : IDF_PS_11_FIXCONVERT_PQ_TO_SDR_TM;
						m_strCorrection = L"PQ to SDR, tone mapped";
					}
				} else {
					resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_PQ_TO_SDR;
					m_strCorrection = L"PQ to SDR";
				}
			}
			else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
					resId = IDF_PS_11_CONVERT_HLG_TO_PQ;
					m_strCorrection = L"HLG to PQ";
				}
				else if (m_bConvertToSdr) {
					if (m_bSdrToneMapping) {
						// HLG white is 1000 nits, which is what the peak falls back to without MaxCLL.
						// Measuring each frame is not offered here, since the histogram reads PQ.
						resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR_TM;
						m_strCorrection = L"HLG to SDR, tone mapped";
					} else {
						resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
						m_strCorrection = L"HLG to SDR";
					}
				}
				else if (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) {
					// HLG compatible with SDR
					resId = IDF_PS_11_FIX_BT2020;
					m_strCorrection = L"Fix BT.2020";
				}
			}
			else if ((bTransFunc22 || !m_bHdrPassthroughSupport) && m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) {
				resId = IDF_PS_11_FIX_BT2020;
				m_strCorrection = L"Fix BT.2020";
			}

			if (resId) {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
				DLogIf(m_pPSCorrection, L"CDX11VideoProcessor::InitMediaType() m_pPSCorrection('{}') created", m_strCorrection);
				SetShaderLuminanceParams();
			}
		}
		else {
			ReleaseVP();
		}
	}

	// Tex Video Processor
	if (FAILED(hr) && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN) {
		m_bVPUseRTXVideoHDR = false;
		hr = InitializeTexVP(FmtParams, origW, origH);
		if (SUCCEEDED(hr)) {
			SetShaderConvertColorParams();
			SetShaderLuminanceParams();
		}
	}

	if (SUCCEEDED(hr)) {
		UpdateBitmapShader();
		UpdateSdrEnhanceShader();
		UpdateTexures();
		UpdatePostScaleTexures();
		UpdateStatsStatic();

		m_pFilter->m_inputMT = *pmt;

		return TRUE;
	}

	return FALSE;
}

HRESULT CDX11VideoProcessor::InitializeD3D11VP(const FmtConvParams_t& params, const UINT width, const UINT height, const CMediaType* pmt)
{
	if (!m_D3D11VP.IsVideoDeviceOk()) {
		return E_ABORT;
	}

	const auto& dxgiFormat = params.VP11Format;

	DLog(L"CDX11VideoProcessor::InitializeD3D11VP() started with input surface: {}, {} x {}", DXGIFormatToString(dxgiFormat), width, height);

	m_TexSrcVideo.Release();

	const bool bHdrPassthrough = m_bHdrDisplayModeEnabled && (SourceIsHDR10orHLG() || (m_bVPUseRTXVideoHDR && params.CDepth == 8));
	m_D3D11OutputFmt = m_InternalTexFmt;
	const int deinterlacing = m_bInterlaced ? m_iVPDeinterlacing : DEINT_Disable;
	HRESULT hr = m_D3D11VP.InitVideoProcessor(dxgiFormat, width, height, m_srcExFmt, deinterlacing, bHdrPassthrough, m_D3D11OutputFmt);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : InitVideoProcessor() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = m_D3D11VP.InitInputTextures(m_pDevice);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : InitInputTextures() failed with error {}", HR2Str(hr));
		return hr;
	}

	auto rtxHDR = m_bVPRTXVideoHDR && m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && m_iTexFormat != TEXFMT_8INT && !SourceIsHDR();
	m_bVPUseRTXVideoHDR = (m_D3D11VP.SetRTXVideoHDR(rtxHDR) == S_OK);

	// Keep RTX VSR configured, but suppress it while Maxine is selected.
	int superRes = SUPERRES_Disable;
	if (m_bVPScaling && m_iMaxineOperation == MAXINE_OPERATION_Disabled
		&& !(m_bACMEnabled && !m_bVPUseRTXVideoHDR && params.CDepth == 8 && m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM)) {
		superRes = m_iVPSuperRes;
	}

	m_bVPUseSuperRes = (m_D3D11VP.SetSuperRes(superRes) == S_OK);

	if (m_hWnd && ((m_bVPUseRTXVideoHDR && !m_pDXGISwapChain4)
			|| (!m_bVPUseRTXVideoHDR && m_pDXGISwapChain4 && !SourceIsHDR()))) {
		InitSwapChain(false);
		InitMediaType(pmt);
		return S_OK;
	}

	hr = m_TexSrcVideo.Create(m_pDevice, dxgiFormat, width, height, Tex2D_DynamicShaderWriteNoSRV);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : m_TexSrcVideo.Create() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_srcWidth       = width;
	m_srcHeight      = height;
	m_srcParams      = params;
	m_srcDXGIFormat  = dxgiFormat;
	m_pCopyPlaneFn   = GetCopyPlaneFunction(params, VP_D3D11);

	DLog(L"CDX11VideoProcessor::InitializeD3D11VP() completed successfully");

	return S_OK;
}

HRESULT CDX11VideoProcessor::InitializeTexVP(const FmtConvParams_t& params, const UINT width, const UINT height)
{
	const auto& srcDXGIFormat = params.DX11Format;

	DLog(L"CDX11VideoProcessor::InitializeTexVP() started with input surface: {}, {} x {}", DXGIFormatToString(srcDXGIFormat), width, height);

	HRESULT hr = m_TexSrcVideo.CreateEx(m_pDevice, srcDXGIFormat, params.pDX11Planes, width, height, Tex2D_DynamicShaderWrite);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeTexVP() : m_TexSrcVideo.CreateEx() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_srcWidth       = width;
	m_srcHeight      = height;
	m_srcParams      = params;
	m_srcDXGIFormat  = srcDXGIFormat;
	m_pCopyPlaneFn   = GetCopyPlaneFunction(params, VP_D3D11_SHADER);

	// set default ProcAmp ranges
	SetDefaultDXVA2ProcAmpRanges(m_DXVA2ProcAmpRanges);

	hr = UpdateConvertColorShader();

	SAFE_RELEASE(m_PSConvColorData.pVertexBuffer);
	EXECUTE_ASSERT(S_OK == CreateVertexBuffer(m_pDevice, &m_PSConvColorData.pVertexBuffer, m_srcWidth, m_srcHeight, m_srcRect, 0, false));

	DLog(L"CDX11VideoProcessor::InitializeTexVP() completed successfully");

	return S_OK;
}

void CDX11VideoProcessor::UpdatFrameProperties()
{
	m_srcPitch = m_srcWidth * m_srcParams.Packsize;
	m_srcLines = m_srcHeight * m_srcParams.PitchCoeff / 2;
}

BOOL CDX11VideoProcessor::GetAlignmentSize(const CMediaType& mt, SIZE& Size)
{
	if (VerifyMediaType(&mt)) {
		const auto& FmtParams = GetFmtConvParams(&mt);

		if (FmtParams.cformat == CF_RGB24) {
			Size.cx = ALIGN(Size.cx, 4);
		}
		else if (FmtParams.cformat == CF_RGB48 || FmtParams.cformat == CF_BGR48) {
			Size.cx = ALIGN(Size.cx, 2);
		}
		else if (FmtParams.cformat == CF_BGRA64 || FmtParams.cformat == CF_B64A) {
			// nothing
		}
		else {
			auto pBIH = GetBIHfromVIHs(&mt);
			if (!pBIH) {
				return FALSE;
			}

			auto biWidth = pBIH->biWidth;
			auto biHeight = labs(pBIH->biHeight);

			if (!m_Alignment.cx || m_Alignment.cformat != FmtParams.cformat
					|| m_Alignment.texture.desc.Width != biWidth || m_Alignment.texture.desc.Height != biHeight) {
				m_Alignment.texture.Release();
				m_Alignment.cformat = {};
				m_Alignment.cx = {};
			}

			if (!m_Alignment.texture.pTexture) {
				auto VP11Format = FmtParams.VP11Format;
				if (VP11Format != DXGI_FORMAT_UNKNOWN) {
					bool disableD3D11VP = false;
					switch (FmtParams.cformat) {
						case CF_NV12: disableD3D11VP = !m_VPFormats.bNV12;  break;
						case CF_P010:
						case CF_P016: disableD3D11VP = !m_VPFormats.bP01x;  break;
						case CF_YUY2: disableD3D11VP = !m_VPFormats.bYUY2;  break;
						default:      disableD3D11VP = !m_VPFormats.bOther; break;
					}
					if (disableD3D11VP) {
						VP11Format = DXGI_FORMAT_UNKNOWN;
					}
				}

				HRESULT hr = E_FAIL;
				if (VP11Format != DXGI_FORMAT_UNKNOWN) {
					hr = m_Alignment.texture.Create(m_pDevice, VP11Format, biWidth, biHeight, Tex2D_DynamicShaderWriteNoSRV);
				}
				if (FAILED(hr) && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN) {
					hr = m_Alignment.texture.CreateEx(m_pDevice, FmtParams.DX11Format, FmtParams.pDX11Planes, biWidth, biHeight, Tex2D_DynamicShaderWrite);
				}
				if (FAILED(hr)) {
					return FALSE;
				}

				UINT RowPitch = 0;
				D3D11_MAPPED_SUBRESOURCE mappedResource = {};
				if (SUCCEEDED(m_pDeviceContext->Map(m_Alignment.texture.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource))) {
					RowPitch = mappedResource.RowPitch;
					m_pDeviceContext->Unmap(m_Alignment.texture.pTexture, 0);
				}

				if (!RowPitch) {
					return FALSE;
				}

				m_Alignment.cformat = FmtParams.cformat;
				m_Alignment.cx = RowPitch / FmtParams.Packsize;
			}

			Size.cx = m_Alignment.cx;
		}

		if (FmtParams.cformat == CF_RGB24 || FmtParams.cformat == CF_XRGB32 || FmtParams.cformat == CF_ARGB32) {
			Size.cy = -abs(Size.cy); // only for biCompression == BI_RGB
		} else {
			Size.cy = abs(Size.cy);
		}

		return TRUE;

	}

	return FALSE;
}

bool CDX11VideoProcessor::IsFrameInterpolationEligible(const REFERENCE_TIME frameDuration)
{
#ifdef _WIN64
	if (m_iFrameInterpolationMode != FRUC_MODE_Double) {
		m_strFrameInterpolationStatus = L"Disabled";
		return false;
	}
	if (m_VendorId != PCIV_NVIDIA) {
		m_strFrameInterpolationStatus = L"Requires an NVIDIA GPU";
		return false;
	}
	if (m_iFrameInterpolationGPU != FRUC_GPU_Auto
			&& static_cast<UINT>(m_iFrameInterpolationGPU) != m_nCurrentAdapter) {
		m_strFrameInterpolationStatus = L"The selected GPU is not the renderer adapter";
		return false;
	}
	if (m_bInterlaced) {
		m_strFrameInterpolationStatus = L"Interlaced input is not supported";
		return false;
	}
	if (SourceIsHDR()) {
		m_strFrameInterpolationStatus = L"HDR input is not supported yet";
		return false;
	}
	if (frameDuration <= 0) {
		m_strFrameInterpolationStatus = L"The source frame duration is unavailable";
		return false;
	}

	auto Fits = [this](const UINT maxWidth, const UINT maxHeight) {
		return m_srcRectWidth >= m_srcRectHeight
			? m_srcRectWidth <= maxWidth && m_srcRectHeight <= maxHeight
			: m_srcRectHeight <= maxWidth && m_srcRectWidth <= maxHeight;
	};
	bool sourceAllowed = false;
	switch (m_iFrameInterpolationSourceLimit) {
	case FRUC_SOURCE_LIMIT_720p:  sourceAllowed = Fits(1280, 720); break;
	case FRUC_SOURCE_LIMIT_1080p: sourceAllowed = Fits(1920, 1080); break;
	case FRUC_SOURCE_LIMIT_1440p: sourceAllowed = Fits(2560, 1440); break;
	case FRUC_SOURCE_LIMIT_2160p: sourceAllowed = Fits(3840, 2160); break;
	}
	if (!sourceAllowed) {
		m_strFrameInterpolationStatus = L"Source exceeds the configured resolution limit";
		return false;
	}

	const double outputRate = 2.0 * static_cast<double>(UNITS) / static_cast<double>(frameDuration);
	if (outputRate > static_cast<double>(m_iFrameInterpolationMaxOutput) + 0.01) {
		m_strFrameInterpolationStatus = std::format(L"Doubled rate {:.2f} fps exceeds the {} fps limit",
			outputRate, m_iFrameInterpolationMaxOutput);
		return false;
	}
	if (m_windowRect.Width() <= 0 || m_windowRect.Height() <= 0) {
		m_strFrameInterpolationStatus = L"Waiting for a valid output size";
		return false;
	}
	return true;
#else
	UNREFERENCED_PARAMETER(frameDuration);
	m_strFrameInterpolationStatus = L"Requires a 64-bit build";
	return false;
#endif
}

void CDX11VideoProcessor::ResetFrameInterpolation()
{
	m_FrameInterpolationGeneration.fetch_add(1);
	m_RifePreparedMaxineKey.Clear();
	m_TexRifePreparedMaxine.Release();
	m_FrameInterpolation.Reset();
	m_bFrameInterpolationPrepared = false;
	m_bFrameInterpolationOutputReady = false;
	m_bFrameInterpolationRepeated = false;
	m_rtFrameInterpolationPrepared = INVALID_TIME;
	m_rtFrameInterpolationMidpoint = INVALID_TIME;
	m_rtFrameInterpolationLastInput = INVALID_TIME;
	m_pFrameInterpolationTexture = nullptr;
	m_pFrameInterpolationView = nullptr;
	m_TexFrameInterpolationInput.Release();
	for (auto& surface : m_FrameInterpolationPresentationSurfaces) {
		if (!surface.inUse && !surface.retirePending) {
			surface.texture.Release();
			surface.retireQuery.Release();
		}
	}
	m_strFrameInterpolationStatus = m_iFrameInterpolationMode == FRUC_MODE_Disabled
		? L"Disabled" : L"Waiting for frames";
}

const wchar_t* CDX11VideoProcessor::RifeD3DFailureStageName(const UINT stage) const
{
	switch (stage) {
	case RIFE_D3D_FAILURE_PREPARE_COPY_SAMPLE: return L"prepare/copy-sample";
	case RIFE_D3D_FAILURE_PREPARE_CREATE_RTV: return L"prepare/create-rtv";
	case RIFE_D3D_FAILURE_PREPARE_PROCESS: return L"prepare/process";
	case RIFE_D3D_FAILURE_PRESENT_CREATE_TEXTURE: return L"present/create-texture";
	case RIFE_D3D_FAILURE_PRESENT_CREATE_QUERY: return L"present/create-query";
	case RIFE_D3D_FAILURE_PRESENT_RETIRE_QUERY: return L"present/retire-query";
	case RIFE_D3D_FAILURE_RENDER_GET_BUFFER: return L"render/get-buffer";
	case RIFE_D3D_FAILURE_RENDER_CREATE_RTV: return L"render/create-rtv";
	case RIFE_D3D_FAILURE_RENDER_PROCESS: return L"render/process";
	case RIFE_D3D_FAILURE_RENDER_PRESENT: return L"render/present";
	case RIFE_D3D_FAILURE_RENDER_SOURCE: return L"render/source";
	default: return L"unknown";
	}
}

void CDX11VideoProcessor::RecordRifeD3DFailure(const UINT stage, const HRESULT hr)
{
	if (SUCCEEDED(hr) || stage == RIFE_D3D_FAILURE_NONE) {
		return;
	}

	UINT expected = RIFE_D3D_FAILURE_NONE;
	if (!m_RifeD3DFailureStage.compare_exchange_strong(
			expected, UINT_MAX, std::memory_order_acq_rel, std::memory_order_acquire)) {
		return;
	}

	const HRESULT removedReason = m_pDevice ? m_pDevice->GetDeviceRemovedReason() : E_POINTER;
	m_RifeD3DFailureHr.store(hr, std::memory_order_relaxed);
	m_RifeDeviceRemovedReason.store(removedReason, std::memory_order_relaxed);
	m_RifeD3DFailureStage.store(stage, std::memory_order_release);
	DLog(L"RIFE D3D11 failure at {}: error {}, device removed reason {}",
		RifeD3DFailureStageName(stage), HR2Str(hr), HR2Str(removedReason));
}

bool CDX11VideoProcessor::PrepareFrameInterpolation(IMediaSample* pSample, REFERENCE_TIME& sourceTime,
	REFERENCE_TIME& requestedMidpoint, UINT& sourceSurface)
{
	sourceTime = INVALID_TIME;
	requestedMidpoint = INVALID_TIME;
	sourceSurface = UINT_MAX;
#ifdef _WIN64
	if (!pSample) {
		return false;
	}

	REFERENCE_TIME rtStart = 0, rtEnd = 0;
	if (FAILED(pSample->GetTime(&rtStart, &rtEnd))) {
		rtStart = m_pFilter->m_FrameStats.GeTimestamp();
	}
	sourceTime = rtStart;
	const REFERENCE_TIME frameDuration = m_pFilter->m_FrameStats.GetAverageFrameDuration();

	// All D3D11 immediate-context work stays serialized with presentation.
	// NvOFFRUC itself is submitted separately after the source frame has been
	// queued, so the presenter can display that source while CUDA is working.
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	if (!m_pDevice || !m_pDeviceContext || !m_pDXGISwapChain1) {
		return false;
	}
	if (!IsFrameInterpolationEligible(frameDuration)) {
		if (m_bFrameInterpolationPrepared || m_rtFrameInterpolationLastInput != INVALID_TIME) {
			ResetFrameInterpolation();
		}
		return false;
	}

	if (m_rtFrameInterpolationLastInput != INVALID_TIME
			&& (rtStart <= m_rtFrameInterpolationLastInput
				|| rtStart - m_rtFrameInterpolationLastInput > frameDuration * 4)) {
		ResetFrameInterpolation();
	}

	const UINT outputWidth = static_cast<UINT>(m_windowRect.Width());
	const UINT outputHeight = static_cast<UINT>(m_windowRect.Height());
	if (!m_FrameInterpolation.Initialize(m_pDevice, outputWidth, outputHeight)) {
		m_strFrameInterpolationStatus = m_FrameInterpolation.GetStatus();
		return false;
	}

	m_rtStart = rtStart;
	HRESULT hr = CopySample(pSample);
	if (FAILED(hr)) {
		m_strFrameInterpolationStatus = L"Could not prepare the source frame";
		return false;
	}

	// Render the complete source pipeline, including Maxine, into a normal
	// D3D11 texture before acquiring NvOFFRUC's shared keyed-mutex input.
	// Holding the FRUC input transaction open while Maxine maps/unmaps its own
	// D3D11 resources can force the two independent CUDA interop stacks into
	// pathological device-wide serialization (observed as roughly 1 fps).
	hr = m_TexFrameInterpolationInput.CheckCreate(m_pDevice,
		DXGI_FORMAT_R8G8B8A8_UNORM, outputWidth, outputHeight,
		Tex2D_DefaultShaderRTarget);
	if (SUCCEEDED(hr)) {
		CComPtr<ID3D11RenderTargetView> stagingRenderTargetView;
		hr = m_pDevice->CreateRenderTargetView(
			m_TexFrameInterpolationInput.pTexture, nullptr, &stagingRenderTargetView);
		if (SUCCEEDED(hr)) {
			const FLOAT clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
			m_pDeviceContext->ClearRenderTargetView(stagingRenderTargetView, clearColor);
			hr = Process(m_TexFrameInterpolationInput.pTexture,
				m_srcRect, m_videoRect, false);
		}
	}
	if (FAILED(hr)) {
		m_strFrameInterpolationStatus = L"Could not render the processed frame for interpolation";
		return false;
	}

	UINT freeSurface = UINT_MAX;
	for (UINT i = 0; i < FrameInterpolationSurfaceCount; ++i) {
		if (!m_FrameInterpolationPresentationSurfaces[i].inUse) {
			freeSurface = i;
			break;
		}
	}
	if (freeSurface == UINT_MAX) {
		m_strFrameInterpolationStatus = L"Frame-interpolation presentation queue is full";
		return false;
	}

	auto& surface = m_FrameInterpolationPresentationSurfaces[freeSurface];
	HRESULT copyHr = surface.texture.CheckCreate(m_pDevice,
		m_TexFrameInterpolationInput.desc.Format,
		m_TexFrameInterpolationInput.desc.Width,
		m_TexFrameInterpolationInput.desc.Height, Tex2D_DefaultShader);
	if (FAILED(copyHr)) {
		m_strFrameInterpolationStatus = L"Could not preserve the source frame for asynchronous presentation";
		return false;
	}

	ID3D11Texture2D* inputTexture = nullptr;
	if (!m_FrameInterpolation.BeginInputFrame(&inputTexture)) {
		m_strFrameInterpolationStatus = m_FrameInterpolation.GetStatus();
		return false;
	}

	// Keep the keyed-mutex transaction as short as possible: only the two
	// device-local copies and a flush needed to publish the source to FRUC and
	// the asynchronous presenter. Maxine has already completely finished.
	m_pDeviceContext->CopyResource(inputTexture, m_TexFrameInterpolationInput.pTexture);
	m_pDeviceContext->CopyResource(surface.texture.pTexture,
		m_TexFrameInterpolationInput.pTexture);
	m_pDeviceContext->Flush();
	surface.inUse = true;
	sourceSurface = freeSurface;

	requestedMidpoint = m_rtFrameInterpolationLastInput == INVALID_TIME
		? rtStart - frameDuration / 2
		: m_rtFrameInterpolationLastInput + (rtStart - m_rtFrameInterpolationLastInput) / 2;
	m_FrameInterpolationPendingGeneration = m_FrameInterpolationGeneration.load();
	return true;
#else
	UNREFERENCED_PARAMETER(pSample);
	return false;
#endif
}

void CDX11VideoProcessor::CancelFrameInterpolationSubmission()
{
	// CRendererInputPin::BeginFlush holds m_RendererLock while the base
	// renderer waits for Receive() to return. Invalidate any in-flight FRUC
	// submission without touching the synchronous NVIDIA API. The receive
	// thread will discard the result before entering its final locked phase.
	m_FrameInterpolationGeneration.fetch_add(1, std::memory_order_acq_rel);
}

bool CDX11VideoProcessor::SubmitFrameInterpolation(const REFERENCE_TIME sourceTime,
	const REFERENCE_TIME requestedMidpoint, REFERENCE_TIME& midpointTime)
{
	midpointTime = INVALID_TIME;
#ifdef _WIN64
	const uint64_t submissionGeneration = m_FrameInterpolationPendingGeneration;
	bool outputReady = false;
	bool repeated = false;
	if (!m_FrameInterpolation.SubmitInputFrame(
			static_cast<double>(sourceTime) / static_cast<double>(UNITS),
			static_cast<double>(requestedMidpoint) / static_cast<double>(UNITS),
			outputReady, repeated)) {
		return false;
	}

	// Do not acquire DirectShow's renderer lock while m_bInReceive is true.
	// BeginFlush owns that lock while it waits for Receive() to finish, so even
	// a generation check immediately before locking still has a check/lock race.
	if (submissionGeneration != m_FrameInterpolationGeneration.load(std::memory_order_acquire)) {
		return false;
	}

	m_bFrameInterpolationPrepared = false;
	m_bFrameInterpolationOutputReady = outputReady && (!repeated || m_bFrameInterpolationFallback);
	m_bFrameInterpolationRepeated = repeated;
	m_rtFrameInterpolationPrepared = INVALID_TIME;
	m_rtFrameInterpolationMidpoint = requestedMidpoint;
	m_rtFrameInterpolationLastInput = sourceTime;

	// Catch a flush that began while the result fields were being published.
	// Reset/teardown cannot proceed until Receive clears m_bInReceive, and the
	// final renderer-locked phase validates this generation again before use.
	if (submissionGeneration != m_FrameInterpolationGeneration.load(std::memory_order_acquire)) {
		m_bFrameInterpolationOutputReady = false;
		m_rtFrameInterpolationMidpoint = INVALID_TIME;
		return false;
	}

	if (m_bFrameInterpolationOutputReady) {
		midpointTime = requestedMidpoint;
	}
	return true;
#else
	UNREFERENCED_PARAMETER(sourceTime);
	UNREFERENCED_PARAMETER(requestedMidpoint);
	return false;
#endif
}

HRESULT CDX11VideoProcessor::RenderPreparedFrame(const bool interpolated, const REFERENCE_TIME frameStartTime)
{
#ifdef _WIN64
	ID3D11Texture2D* texture = nullptr;
	ID3D11ShaderResourceView* view = nullptr;
	const bool acquired = interpolated
		? m_FrameInterpolation.AcquireInterpolatedFrame(&texture, &view)
		: m_FrameInterpolation.AcquireCurrentFrame(&texture, &view);
	if (!acquired) {
		m_strFrameInterpolationStatus = m_FrameInterpolation.GetStatus();
		return E_FAIL;
	}

	m_pFrameInterpolationTexture = texture;
	m_pFrameInterpolationView = view;
	m_rtStart = frameStartTime;
	const HRESULT hr = Render(interpolated ? 0 : 1, frameStartTime);
	m_pFrameInterpolationTexture = nullptr;
	m_pFrameInterpolationView = nullptr;
	if (interpolated) {
		m_FrameInterpolation.ReleaseInterpolatedFrame();
	}
	else {
		m_FrameInterpolation.ReleaseCurrentFrame();
	}
	return hr;
#else
	UNREFERENCED_PARAMETER(interpolated);
	UNREFERENCED_PARAMETER(frameStartTime);
	return E_NOTIMPL;
#endif
}

HRESULT CDX11VideoProcessor::RenderFrameInterpolation(const REFERENCE_TIME frameStartTime)
{
	// A seek may invalidate the result after NvOFFRUC returns but before the
	// receive thread enters its final renderer-locked phase. Never render that
	// stale midpoint into the new segment.
	if (m_FrameInterpolationPendingGeneration != m_FrameInterpolationGeneration.load(std::memory_order_acquire)
			|| !m_bFrameInterpolationOutputReady
			|| frameStartTime != m_rtFrameInterpolationMidpoint) {
		m_bFrameInterpolationOutputReady = false;
		return S_FALSE;
	}

	m_strFrameInterpolationStatus = std::format(L"{}; pipelined source presentation",
		m_FrameInterpolation.GetStatus());
	const HRESULT hr = RenderPreparedFrame(true, frameStartTime);
	if (SUCCEEDED(hr)) {
		m_pFilter->m_DrawStats.Add(GetPreciseTick());
	}
	m_bFrameInterpolationOutputReady = false;
	return hr;
}


HRESULT CDX11VideoProcessor::RenderFrameInterpolationSource(UINT sourceSurface, const REFERENCE_TIME frameStartTime)
{
#ifdef _WIN64
	if (sourceSurface >= FrameInterpolationSurfaceCount) {
		return E_INVALIDARG;
	}
	auto& surface = m_FrameInterpolationPresentationSurfaces[sourceSurface];
	if (!surface.inUse || !surface.texture.pTexture || !surface.texture.pShaderResource) {
		return S_FALSE;
	}

	m_pFrameInterpolationTexture = surface.texture.pTexture;
	m_pFrameInterpolationView = surface.texture.pShaderResource;
	m_RifeRenderingSurface = sourceSurface;
	m_rtStart = frameStartTime;
	const HRESULT hr = Render(1, frameStartTime);
	if (surface.retireQuery) {
		m_pDeviceContext->End(surface.retireQuery);
		surface.retirePending = true;
		surface.retireStartTick = GetPreciseTick();
	}
	m_pFrameInterpolationTexture = nullptr;
	m_pFrameInterpolationView = nullptr;
	m_RifeRenderingSurface = UINT_MAX;
	m_RifePreparedMaxineKey.Clear();
	if (FAILED(hr)) {
		RecordRifeD3DFailure(RIFE_D3D_FAILURE_RENDER_SOURCE, hr);
	}
	if (SUCCEEDED(hr)) {
		m_pFilter->m_DrawStats.Add(GetPreciseTick());
	}
	return hr;
#else
	UNREFERENCED_PARAMETER(sourceSurface);
	UNREFERENCED_PARAMETER(frameStartTime);
	return E_NOTIMPL;
#endif
}

void CDX11VideoProcessor::ReleaseFrameInterpolationSource(UINT sourceSurface)
{
#ifdef _WIN64
	if (sourceSurface < FrameInterpolationSurfaceCount) {
		if (m_RifePreparedMaxineKey.surface == sourceSurface) {
			m_RifePreparedMaxineKey.Clear();
		}
		m_FrameInterpolationPresentationSurfaces[sourceSurface].cudaOutput.reset();
		m_FrameInterpolationPresentationSurfaces[sourceSurface].rifeContentSize = CSize(0, 0);
		m_FrameInterpolationPresentationSurfaces[sourceSurface].inUse = false;
	}
#else
	UNREFERENCED_PARAMETER(sourceSurface);
#endif
}

HRESULT CDX11VideoProcessor::ProcessSample(IMediaSample* pSample)
{
	REFERENCE_TIME rtStart, rtEnd;
	if (FAILED(pSample->GetTime(&rtStart, &rtEnd))) {
		rtStart = m_pFilter->m_FrameStats.GeTimestamp();
	}
	const REFERENCE_TIME rtFrameDur = m_pFilter->m_FrameStats.GetAverageFrameDuration();
	rtEnd = rtStart + rtFrameDur;

	m_rtStart = rtStart;
	CRefTime rtClock(rtStart);

	HRESULT hr = S_OK;
	if (m_bFrameInterpolationPrepared && rtStart == m_rtFrameInterpolationPrepared) {
		hr = RenderPreparedFrame(false, rtStart);
		m_bFrameInterpolationPrepared = false;
		m_rtFrameInterpolationPrepared = INVALID_TIME;
	}
	else {
		if (m_bFrameInterpolationPrepared) {
			ResetFrameInterpolation();
		}
		hr = CopySample(pSample);
		if (FAILED(hr)) {
			m_RenderStats.failed++;
			return hr;
		}

		// always Render(1) a frame after CopySample()
		hr = Render(1, rtStart);
	}
	m_pFilter->m_DrawStats.Add(GetPreciseTick());
	if (m_pFilter->m_filterState == State_Running) {
		m_pFilter->StreamTime(rtClock);
	}

	m_RenderStats.syncoffset = rtClock - rtStart;

	int so = (int)std::clamp(m_RenderStats.syncoffset, -UNITS, UNITS);
#if SYNC_OFFSET_EX
	m_SyncDevs.Add(so - m_Syncs.Last());
#endif
	m_Syncs.Add(so);

	if (m_bDoubleFrames) {
		if (rtEnd < rtClock) {
			m_RenderStats.dropped2++;
			return S_FALSE; // skip frame
		}

		rtStart += rtFrameDur / 2;

		hr = Render(2, rtStart);
		m_pFilter->m_DrawStats.Add(GetPreciseTick());
		if (m_pFilter->m_filterState == State_Running) {
			m_pFilter->StreamTime(rtClock);
		}

		m_RenderStats.syncoffset = rtClock - rtStart;

		so = (int)std::clamp(m_RenderStats.syncoffset, -UNITS, UNITS);
#if SYNC_OFFSET_EX
		m_SyncDevs.Add(so - m_Syncs.Last());
#endif
		m_Syncs.Add(so);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::CopySample(IMediaSample* pSample)
{
	CheckPointer(m_pDXGISwapChain1, E_FAIL);

	uint64_t tick = GetPreciseTick();

	// Get frame type
	m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; // Progressive
	m_bDoubleFrames = false;
	if (m_bInterlaced) {
		if (CComQIPtr<IMediaSample2> pMS2 = pSample) {
			AM_SAMPLE2_PROPERTIES props;
			if (SUCCEEDED(pMS2->GetProperties(sizeof(props), (BYTE*)&props))) {
				if ((props.dwTypeSpecificFlags & AM_VIDEO_FLAG_WEAVE) == 0) {
					if (props.dwTypeSpecificFlags & AM_VIDEO_FLAG_FIELD1FIRST) {
						m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST; // Top-field first
					} else {
						m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST; // Bottom-field first
					}
					m_bDoubleFrames = m_iVPDeinterlacing && m_bDeintDouble && m_D3D11VP.IsReady() == 2;
				}
			}
		}
	}

	HRESULT hr = S_OK;
	m_FieldDrawn = 0;
	bool updateStats = false;

	m_hdr10 = {};
	if (CComQIPtr<IMediaSideData> pMediaSideData = pSample) {
		// m_bSdrToneMapping needs it too, and that path runs with the other two off
		if (SourceIsHDR10orHLG() && (m_bHdrPassthrough || m_bHdrLocalToneMapping || m_bSdrToneMapping)) {
			MediaSideDataHDR* hdr = nullptr;
			size_t size = 0;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataHDR, (const BYTE**)&hdr, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDR)) {
				const auto& primaries_x = hdr->display_primaries_x;
				const auto& primaries_y = hdr->display_primaries_y;
				if (primaries_x[0] > 0. && primaries_x[1] > 0. && primaries_x[2] > 0.
						&& primaries_y[0] > 0. && primaries_y[1] > 0. && primaries_y[2] > 0.
						&& hdr->white_point_x > 0. && hdr->white_point_y > 0.
						&& hdr->max_display_mastering_luminance > 0. && hdr->min_display_mastering_luminance > 0.) {
					m_hdr10.bValid = true;

					m_hdr10.hdr10.RedPrimary[0]   = static_cast<UINT16>(std::lround(primaries_x[2] * 50000.0));
					m_hdr10.hdr10.RedPrimary[1]   = static_cast<UINT16>(std::lround(primaries_y[2] * 50000.0));
					m_hdr10.hdr10.GreenPrimary[0] = static_cast<UINT16>(std::lround(primaries_x[0] * 50000.0));
					m_hdr10.hdr10.GreenPrimary[1] = static_cast<UINT16>(std::lround(primaries_y[0] * 50000.0));
					m_hdr10.hdr10.BluePrimary[0]  = static_cast<UINT16>(std::lround(primaries_x[1] * 50000.0));
					m_hdr10.hdr10.BluePrimary[1]  = static_cast<UINT16>(std::lround(primaries_y[1] * 50000.0));
					m_hdr10.hdr10.WhitePoint[0]   = static_cast<UINT16>(std::lround(hdr->white_point_x * 50000.0));
					m_hdr10.hdr10.WhitePoint[1]   = static_cast<UINT16>(std::lround(hdr->white_point_y * 50000.0));

					m_hdr10.hdr10.MaxMasteringLuminance = static_cast<UINT>(std::lround(hdr->max_display_mastering_luminance));
					m_hdr10.hdr10.MinMasteringLuminance = static_cast<UINT>(std::lround(hdr->min_display_mastering_luminance * 10000.0));
				}
			}

			MediaSideDataHDRContentLightLevel* hdrCLL = nullptr;
			size = 0;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataHDRContentLightLevel, (const BYTE**)&hdrCLL, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDRContentLightLevel)) {
				m_hdr10.hdr10.MaxContentLightLevel      = hdrCLL->MaxCLL;
				m_hdr10.hdr10.MaxFrameAverageLightLevel = hdrCLL->MaxFALL;
				if (m_bSdrToneMapping) {
					SetShaderLuminanceParams(); // the curve is built from this
				}
			}
		}

		size_t size = 0;
		MediaSideData3DOffset* offset = nullptr;
		hr = pMediaSideData->GetSideData(IID_MediaSideData3DOffset, (const BYTE**)&offset, &size);
		if (SUCCEEDED(hr) && size == sizeof(MediaSideData3DOffset) && offset->offset_count > 0 && offset->offset[0]) {
			m_nStereoSubtitlesOffsetInPixels = offset->offset[0];
		}

		if (m_srcParams.CSType == CS_YUV && (m_bHdrPreferDoVi || !SourceIsHDR10orHLG())) {
			MediaSideDataDOVIMetadata* pDOVIMetadata = nullptr;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataDOVIMetadataV2, (const BYTE**)&pDOVIMetadata, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataDOVIMetadata) && CheckDoviMetadata(pDOVIMetadata, 1)) {
				const bool bYCCtoRGBChanged = !m_PSConvColorData.bEnable ||
					(memcmp(
						&m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix,
						&pDOVIMetadata->ColorMetadata.ycc_to_rgb_matrix,
						sizeof(MediaSideDataDOVIMetadata::ColorMetadata.ycc_to_rgb_matrix) + sizeof(MediaSideDataDOVIMetadata::ColorMetadata.ycc_to_rgb_offset)
					) != 0);
				const bool bRGBtoLMSChanged =
					(memcmp(
						&m_Dovi.msd.ColorMetadata.rgb_to_lms_matrix,
						&pDOVIMetadata->ColorMetadata.rgb_to_lms_matrix,
						sizeof(MediaSideDataDOVIMetadata::ColorMetadata.rgb_to_lms_matrix)
					) != 0);
				const bool bMappingCurvesChanged = !m_pDoviCurvesConstantBuffer ||
					(memcmp(
						&m_Dovi.msd.Mapping.curves,
						&pDOVIMetadata->Mapping.curves,
						sizeof(MediaSideDataDOVIMetadata::Mapping.curves)
					) != 0);

				const bool bMasteringLuminanceChanged = m_Dovi.msd.ColorMetadata.source_max_pq != pDOVIMetadata->ColorMetadata.source_max_pq
					|| m_Dovi.msd.ColorMetadata.source_min_pq != pDOVIMetadata->ColorMetadata.source_min_pq;

				bool bMMRChanged = false;
				if (bMappingCurvesChanged) {
					bool has_mmr = false;
					for (const auto& curve : pDOVIMetadata->Mapping.curves) {
						for (uint8_t i = 0; i < (curve.num_pivots - 1); i++) {
							if (curve.mapping_idc[i] == 1) {
								has_mmr = true;
								break;
							}
						}
					}
					if (m_Dovi.bHasMMR != has_mmr) {
						m_Dovi.bHasMMR = has_mmr;
						m_pDoviCurvesConstantBuffer.Release();
						bMMRChanged = true;
					}
				}

				memcpy(&m_Dovi.msd, pDOVIMetadata, size);
				const bool doviStateChanged = !m_Dovi.bValid;
				m_Dovi.bValid = true;

				// based on libplacebo source code
				constexpr float
					PQ_M1 = 2610.f / (4096.f * 4.f),
					PQ_M2 = 2523.f / 4096.f * 128.f,
					PQ_C1 = 3424.f / 4096.f,
					PQ_C2 = 2413.f / 4096.f * 32.f,
					PQ_C3 = 2392.f / 4096.f * 32.f;

				auto PqToLinearNits = [](float x) {
					x = powf(x, 1.0f / PQ_M2);
					x = fmaxf(x - PQ_C1, 0.0f) / (PQ_C2 - PQ_C3 * x);
					x = powf(x, 1.0f / PQ_M1);
					return x * 10000.0f;
				};
				auto LinearNitsToPq = [](float y) {
					y /= 10000.0f;
					y = fmaxf(y, 0.0f);
					y = powf(y, PQ_M1);
					y = (PQ_C1 + PQ_C2 * y) / (1.0f + PQ_C3 * y);
					return powf(y, PQ_M2);
				};

				// Level 1 + 3
				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 1) {
						auto& Level1 = pDOVIMetadata->Extensions[i].Level1;

						m_DoviExtensionMetadata.L1.present = true;
						m_DoviExtensionMetadata.L1.min_pq = Level1.min_pq;
						m_DoviExtensionMetadata.L1.max_pq = Level1.max_pq;
						m_DoviExtensionMetadata.L1.avg_pq = Level1.avg_pq;

						for (uint32_t k = 0; k < LAV_DOVI_MAX_EXTENSIONS; ++k) {
							if (pDOVIMetadata->Extensions[k].level == 3) {
								auto& Level3 = pDOVIMetadata->Extensions[k].Level3;

								m_DoviExtensionMetadata.L1.min_pq = m_DoviExtensionMetadata.L1.min_pq + Level3.min_pq_offset - 2048;
								m_DoviExtensionMetadata.L1.max_pq = m_DoviExtensionMetadata.L1.max_pq + Level3.max_pq_offset - 2048;
								m_DoviExtensionMetadata.L1.avg_pq = m_DoviExtensionMetadata.L1.avg_pq + Level3.avg_pq_offset - 2048;

								break;
							}
						}

						m_DoviExtensionMetadata.L1.min_pq = static_cast<UINT>(PqToLinearNits(m_DoviExtensionMetadata.L1.min_pq / 4095.f));
						m_DoviExtensionMetadata.L1.max_pq = static_cast<UINT>(PqToLinearNits(m_DoviExtensionMetadata.L1.max_pq / 4095.f));
						m_DoviExtensionMetadata.L1.avg_pq = static_cast<UINT>(PqToLinearNits(m_DoviExtensionMetadata.L1.avg_pq / 4095.f));

						if (m_bHdrPassthroughSupport && m_bHdrLocalToneMapping) {
							if (m_DoviExtensionMetadata.L1 != m_DoviExtensionMetadata.L1Cached) {
								m_DoviExtensionMetadata.L1Cached = m_DoviExtensionMetadata.L1;
								UpdateStatsStatic();
							}
						}

						break;
					}
				}

				// Level 2
				float display_pq = LinearNitsToPq(m_iHdrDisplayMaxNits);
				int lower_index = -1, upper_index = -1;
				float closest_lower_dist = 1.0f, closest_upper_dist = 1.0f;
				bool level2Present = false;
				uint16_t max_target_max_pq = std::numeric_limits<uint16_t>::max();

				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 2) {
						level2Present = true;

						auto& Level2 = pDOVIMetadata->Extensions[i].Level2;

						if (!m_bHdrPassthroughSupport) {
							if (Level2.target_max_pq < max_target_max_pq) {
								max_target_max_pq = Level2.target_max_pq;
								upper_index = i;
							}
						} else {
							float target_pq = Level2.target_max_pq / 4095.0f;
							if (target_pq <= display_pq) {
								float dist = display_pq - target_pq;
								if (dist < closest_lower_dist) {
									closest_lower_dist = dist;
									lower_index = i;
								}
							} else {
								float dist = target_pq - display_pq;
								if (dist < closest_upper_dist) {
									closest_upper_dist = dist;
									upper_index = i;
								}
							}
						}
					}
				}

				if (level2Present) {
					float t_slope = 1.0f, t_offset = 0.0f, t_power = 1.0f;
					float t_chroma = 0.0f, t_sat = 0.0f;

					// SCENARIO A: Display is BETWEEN two targets
					if (lower_index != -1 && upper_index != -1) {
						float lower_pq = pDOVIMetadata->Extensions[lower_index].Level2.target_max_pq / 4095.0f;
						float upper_pq = pDOVIMetadata->Extensions[upper_index].Level2.target_max_pq / 4095.0f;

						float weight = (upper_pq != lower_pq) ? (display_pq - lower_pq) / (upper_pq - lower_pq) : 0.0f;
						weight = std::clamp(weight, 0.0f, 1.0f);

						t_slope = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_slope),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_slope),
											weight);
						t_offset = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_offset),
												static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_offset),
												weight);
						t_power = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_power),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_power),
											weight);
						t_chroma = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_chroma_weight),
												static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_chroma_weight),
												weight);
						t_sat = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_saturation_gain),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_saturation_gain),
											weight);
					}
					// SCENARIO B: Display is BRIGHTER than all targets (Interpolate towards Master/Neutral)
					else if (lower_index != -1 && upper_index == -1) {
						float master_pq = pDOVIMetadata->ColorMetadata.source_max_pq / 4095.0f;

						float lower_pq = pDOVIMetadata->Extensions[lower_index].Level2.target_max_pq / 4095.0f;
						float weight = (master_pq > lower_pq) ? (display_pq - lower_pq) / (master_pq - lower_pq) : 0.0f;
						weight = std::clamp(weight, 0.0f, 1.0f);

						t_slope = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_slope), 2048.0f, weight);
						t_offset = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_offset), 2048.0f, weight);
						t_power = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_power), 2048.0f, weight);
						t_chroma = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_chroma_weight), 2048.0f, weight);
						t_sat = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_saturation_gain), 2048.0f, weight);
					}
					// SCENARIO C: Display is DIMMER than all targets (Clamp to the lowest available target)
					else if (lower_index == -1 && upper_index != -1) {
						t_slope = pDOVIMetadata->Extensions[upper_index].Level2.trim_slope;
						t_offset = pDOVIMetadata->Extensions[upper_index].Level2.trim_offset;
						t_power = pDOVIMetadata->Extensions[upper_index].Level2.trim_power;
						t_chroma = pDOVIMetadata->Extensions[upper_index].Level2.trim_chroma_weight;
						t_sat = pDOVIMetadata->Extensions[upper_index].Level2.trim_saturation_gain;
					}

					// Final normalization to floating point coefficients
					m_DoviExtensionMetadata.L2.present = true;
					m_DoviExtensionMetadata.L2.trim_slope = t_slope / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_offset = t_offset / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_power = t_power / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_saturation_gain = t_sat / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_chroma_weight = t_chroma / 4096.0f;
				}

				SetDolbyVisionDynamicParams();

				if (bMasteringLuminanceChanged) {
					m_DoviMaxMasteringLuminance = static_cast<UINT>(PqToLinearNits(m_Dovi.msd.ColorMetadata.source_max_pq / 4095.f));
					m_DoviMinMasteringLuminance = static_cast<UINT>(PqToLinearNits(m_Dovi.msd.ColorMetadata.source_min_pq / 4095.f) * 10000.0f);

					for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
						if (pDOVIMetadata->Extensions[i].level == 6) {
							auto& Level6 = pDOVIMetadata->Extensions[i].Level6;

							m_DoviMaxMasteringLuminance = Level6.max_luminance;
							m_DoviMinMasteringLuminance = Level6.min_luminance;
							m_DoviMaxContentLightLevel = Level6.max_cll;
							m_DoviMaxFrameAverageLightLevel = Level6.max_fall;

							break;
						}
					}
				}

				if (m_bSdrToneMapping && (doviStateChanged || bMasteringLuminanceChanged)) {
					SetShaderLuminanceParams(); // the curve is built from the levels in the RPU
				}

				if (m_D3D11VP.IsReady()) {
					InitMediaType(&m_pFilter->m_inputMT);
				}
				else if (doviStateChanged) {
					UpdateStatsStatic();
				}

				if (bYCCtoRGBChanged) {
					DLog(L"CDX11VideoProcessor::CopySample() : DoVi ycc_to_rgb_matrix is changed");
					SetShaderConvertColorParams();
				}
				if (bRGBtoLMSChanged || bMMRChanged) {
					DLogIf(bRGBtoLMSChanged, L"CDX11VideoProcessor::CopySample() : DoVi rgb_to_lms_matrix is changed");
					DLogIf(bMMRChanged, L"CDX11VideoProcessor::CopySample() : DoVi has_mmr is changed");
					UpdateConvertColorShader();
				}
				if (bMappingCurvesChanged) {
					if (m_Dovi.bHasMMR) {
						hr = SetShaderDoviCurves();
					} else {
						hr = SetShaderDoviCurvesPoly();
					}
				}

				if (doviStateChanged && !SourceIsHDR10orHLG()) {
					ReleaseSwapChain();
					Init(m_hWnd, false);

					m_srcVideoTransferFunction = 0;
					InitMediaType(&m_pFilter->m_inputMT);
				}
			}
		}
	}

	if (CComQIPtr<IMediaSampleD3D11> pMSD3D11 = pSample) {
		if (m_iSrcFromGPU != 11) {
			m_iSrcFromGPU = 11;
			updateStats = true;
		}

		CComQIPtr<ID3D11Texture2D> pD3D11Texture2D;
		UINT ArraySlice = 0;
		hr = pMSD3D11->GetD3D11Texture(0, &pD3D11Texture2D, &ArraySlice);
		if (FAILED(hr)) {
			DLog(L"CDX11VideoProcessor::CopySample() : GetD3D11Texture() failed with error {}", HR2Str(hr));
			return hr;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		pD3D11Texture2D->GetDesc(&desc);
		if (desc.Format != m_srcDXGIFormat) {
			return E_UNEXPECTED;
		}

#if 0 // fix for issue #16. disable reinitialization code.
		if (desc.Width != m_srcWidth || desc.Height != m_srcHeight) {
			if (m_D3D11VP.IsReady()) {
				hr = InitializeD3D11VP(m_srcParams, desc.Width, desc.Height);
			} else {
				hr = InitializeTexVP(m_srcParams, desc.Width, desc.Height);
			}
			if (FAILED(hr)) {
				return hr;
			}
			UpdatFrameProperties();
			updateStats = true;
		}
#endif

		if (m_D3D11VP.IsReady()) {
			m_D3D11VP.SetInputVideoData(pD3D11Texture2D, pSample, ArraySlice, m_SampleFormat);
		} else {
			// here should be used CopySubresourceRegion instead of CopyResource
			D3D11_BOX srcBox = { 0, 0, 0, m_srcWidth, m_srcHeight, 1 };
			m_pDeviceContext->CopySubresourceRegion(m_TexSrcVideo.pTexture, 0, 0, 0, 0, pD3D11Texture2D, ArraySlice, &srcBox);
		}
	}
	else {
		if (m_iSrcFromGPU != 0) {
			m_iSrcFromGPU = 0;
			updateStats = true;
		}

		BYTE* data = nullptr;
		const int size = pSample->GetActualDataLength();
		if (size >= abs(m_srcPitch) * (int)m_srcLines && S_OK == pSample->GetPointer(&data)) {
			// do not use UpdateSubresource for D3D11 VP here
			// because it can cause green screens and freezes on some configurations
			hr = MemCopyToTexSrcVideo(data, m_srcPitch);
			if (m_D3D11VP.IsReady()) {
				// ID3D11VideoProcessor does not use textures with D3D11_CPU_ACCESS_WRITE flag
				m_pDeviceContext->CopyResource(m_D3D11VP.GetNextInputTexture(m_SampleFormat), m_TexSrcVideo.pTexture);
			}
		}
	}

	if (updateStats) {
		UpdateStatsStatic();
	}

	m_RenderStats.copyticks = GetPreciseTick() - tick;

	return hr;
}

HRESULT CDX11VideoProcessor::Render(int field, const REFERENCE_TIME frameStartTime)
{
	CheckPointer(m_TexSrcVideo.pTexture, E_FAIL);
	CheckPointer(m_pDXGISwapChain1, E_FAIL);

	if (field) {
		m_FieldDrawn = field;
	}

	const bool rifePresentation = m_pFrameInterpolationTexture != nullptr
		&& m_pFilter->m_Sets.iRifeMode != RIFE_MODE_Disabled;
	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		if (rifePresentation) {
			RecordRifeD3DFailure(RIFE_D3D_FAILURE_RENDER_GET_BUFFER, hr);
		}
		DLog(L"CDX11VideoProcessor::Render() : GetBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}

	uint64_t tick1 = GetPreciseTick();
	if (!m_windowRect.IsRectEmpty()) {
		// fill the BackBuffer with black
		ID3D11RenderTargetView* pRenderTargetView = nullptr;
		const HRESULT rtvHr = m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView);
		if (SUCCEEDED(rtvHr)) {
			const FLOAT ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			m_pDeviceContext->ClearRenderTargetView(pRenderTargetView, ClearColor);
			pRenderTargetView->Release();
		} else if (rifePresentation) {
			RecordRifeD3DFailure(RIFE_D3D_FAILURE_RENDER_CREATE_RTV, rtvHr);
			return rtvHr;
		}
	}

	if (m_pDXGISwapChain4) {
		if (m_Dovi.bValid) {
			if (!m_hdr10.bValid && m_lastHdr10.bValid) {
				m_hdr10.bValid = true;
				m_hdr10.hdr10 = m_lastHdr10.hdr10;
			}

			if (m_hdr10.bValid) {
				if (m_DoviMaxMasteringLuminance > m_hdr10.hdr10.MaxMasteringLuminance) {
					m_hdr10.hdr10.MaxMasteringLuminance = m_DoviMaxMasteringLuminance;
				}
				if (m_DoviMinMasteringLuminance && m_DoviMinMasteringLuminance != m_hdr10.hdr10.MinMasteringLuminance) {
					m_hdr10.hdr10.MinMasteringLuminance = m_DoviMinMasteringLuminance;
				}
				if (m_DoviMaxContentLightLevel && m_DoviMaxContentLightLevel != m_hdr10.hdr10.MaxContentLightLevel) {
					m_hdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
				}
				if (m_DoviMaxFrameAverageLightLevel && m_DoviMaxFrameAverageLightLevel != m_hdr10.hdr10.MaxFrameAverageLightLevel) {
					m_hdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
				}
			}
		}

		const DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
		if (m_currentSwapChainColorSpace != colorSpace) {
			UINT colorSpaceSupport = 0;
			if (SUCCEEDED(m_pDXGISwapChain4->CheckColorSpaceSupport(colorSpace, &colorSpaceSupport))
					&& (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
				hr = m_pDXGISwapChain4->SetColorSpace1(colorSpace);
				DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetColorSpace1() failed with error {}", HR2Str(hr));
				if (SUCCEEDED(hr)) {
					m_currentSwapChainColorSpace = colorSpace;

					if (!m_bVPUseRTXVideoHDR) {
						if (m_hdr10.bValid) {
							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_hdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(hdr) failed with error {}", HR2Str(hr));
							}

							m_lastHdr10 = m_hdr10;
							UpdateStatsStatic();
						} else if (m_lastHdr10.bValid) {
							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_lastHdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(lastHdr) failed with error {}", HR2Str(hr));
							}
						} else {
							m_lastHdr10.bValid = true;

							m_lastHdr10.hdr10.RedPrimary[0] = 34000; // Display P3 primaries
							m_lastHdr10.hdr10.RedPrimary[1] = 16000;
							m_lastHdr10.hdr10.GreenPrimary[0] = 13250;
							m_lastHdr10.hdr10.GreenPrimary[1] = 34500;
							m_lastHdr10.hdr10.BluePrimary[0] = 7500;
							m_lastHdr10.hdr10.BluePrimary[1] = 3000;
							m_lastHdr10.hdr10.WhitePoint[0] = 15635;
							m_lastHdr10.hdr10.WhitePoint[1] = 16450;
							m_lastHdr10.hdr10.MaxMasteringLuminance = m_DoviMaxMasteringLuminance ? m_DoviMaxMasteringLuminance : 1000; // 1000 nits
							m_lastHdr10.hdr10.MinMasteringLuminance = m_DoviMinMasteringLuminance ? m_DoviMinMasteringLuminance : 50;   // 0.005 nits
							if (m_DoviMaxContentLightLevel) {
								m_lastHdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
							}
							if (m_DoviMaxFrameAverageLightLevel) {
								m_lastHdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
							}

							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_lastHdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(Display P3 standard) failed with error {}", HR2Str(hr));
							}

							UpdateStatsStatic();
						}
					}
				}
			}
		} else if (m_currentSwapChainColorSpace == colorSpace && m_hdr10.bValid) {
			if (memcmp(&m_hdr10.hdr10, &m_lastHdr10.hdr10, sizeof(m_hdr10.hdr10)) != 0) {
				if (m_bHdrPassthrough) {
					hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_hdr10.hdr10);
					DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(hdr) failed with error {}", HR2Str(hr));
				}

				m_lastHdr10 = m_hdr10;
				UpdateStatsStatic();
			}
		}

		if (m_bHdrLocalToneMapping && m_currentSwapChainColorSpace == colorSpace) {
			if (m_DoviExtensionMetadata.L1.present) {
				SetHDR10ShaderParams(m_DoviExtensionMetadata.L1.min_pq, m_DoviExtensionMetadata.L1.max_pq,
									 m_DoviExtensionMetadata.L1.max_pq, m_DoviExtensionMetadata.L1.avg_pq,
									 m_iHdrDisplayMaxNits, HdrLocalToneMappingType());
			} else if (m_lastHdr10.bValid) {
				SetHDR10ShaderParams(m_lastHdr10.hdr10.MinMasteringLuminance, m_lastHdr10.hdr10.MaxMasteringLuminance,
									 m_lastHdr10.hdr10.MaxContentLightLevel, m_lastHdr10.hdr10.MaxFrameAverageLightLevel,
									 m_iHdrDisplayMaxNits, m_iHdrLocalToneMappingType);
			}
		}
	}

	if (!m_renderRect.IsRectEmpty()) {
		hr = Process(pBackBuffer, m_srcRect, m_videoRect, m_FieldDrawn == 2);
		if (FAILED(hr) && rifePresentation) {
			RecordRifeD3DFailure(RIFE_D3D_FAILURE_RENDER_PROCESS, hr);
			return hr;
		}
	}

	if (!m_pPSHalfOUtoInterlace || rifePresentation) {
		DrawSubtitles(pBackBuffer);
	}

	if (m_bShowStats) {
		hr = DrawStats(pBackBuffer);
	}
	DrawToggleMessage(pBackBuffer);

	if (m_bAlphaBitmapEnable) {
		D3D11_TEXTURE2D_DESC desc;
		pBackBuffer->GetDesc(&desc);
		D3D11_VIEWPORT VP = {
			m_AlphaBitmapNRectDest.left * desc.Width,
			m_AlphaBitmapNRectDest.top * desc.Height,
			(m_AlphaBitmapNRectDest.right - m_AlphaBitmapNRectDest.left) * desc.Width,
			(m_AlphaBitmapNRectDest.bottom - m_AlphaBitmapNRectDest.top) * desc.Height,
			0.0f,
			1.0f
		};
		hr = AlphaBlt(m_TexAlphaBitmap.pShaderResource, pBackBuffer,
			m_pAlphaBitmapVertex, &VP,
			m_pSamplerLinear);
	}

#if 0
	{ // Tearing test (very non-optimal implementation, use only for tests)
		static int nTearingPos = 0;

		ID3D11RenderTargetView* pRenderTargetView;
		if (S_OK == m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView)) {
			CD3D11Rectangle d3d11rect;
			HRESULT hr2 = d3d11rect.InitDeviceObjects(m_pDevice, m_pDeviceContext);

			const SIZE szWindow = m_windowRect.Size();
			RECT rcTearing;

			rcTearing.left = nTearingPos;
			rcTearing.top = 0;
			rcTearing.right = rcTearing.left + 4;
			rcTearing.bottom = szWindow.cy;
			hr2 = d3d11rect.Set(rcTearing, szWindow, D3DCOLOR_XRGB(255, 0, 0));
			hr2 = d3d11rect.Draw(pRenderTargetView, szWindow);

			rcTearing.left = (rcTearing.right + 15) % szWindow.cx;
			rcTearing.right = rcTearing.left + 4;
			hr2 = d3d11rect.Set(rcTearing, szWindow, D3DCOLOR_XRGB(255, 0, 0));
			hr2 = d3d11rect.Draw(pRenderTargetView, szWindow);

			pRenderTargetView->Release();
			d3d11rect.InvalidateDeviceObjects();

			nTearingPos = (nTearingPos + 7) % szWindow.cx;
		}
	}
#endif

	uint64_t tick3 = GetPreciseTick();
	m_RenderStats.paintticks = tick3 - tick1;

	if (m_bVBlankBeforePresent && m_pDXGIOutput) {
		hr = m_pDXGIOutput->WaitForVBlank();
		DLogIf(FAILED(hr), L"WaitForVBlank failed with error {}", HR2Str(hr));
	}

	if (m_bAdjustPresentTime) {
		SyncFrameToStreamTime(frameStartTime);
	}

	const uint64_t presentStart = GetPreciseTick();
	g_bPresent = true;
	hr = m_pDXGISwapChain1->Present(1, 0);
	g_bPresent = false;
	const uint64_t presentCallTicks = GetPreciseTick() - presentStart;
	m_DxgiPresentCallTiming.AddMicroseconds(
		presentCallTicks * 1000000 / GetPreciseTicksPerSecondI());
	if (SUCCEEDED(hr) && m_pDXGISwapChainMedia) {
		if (m_DxgiMediaStatsPollCountdown == 0) {
			DXGI_FRAME_STATISTICS_MEDIA mediaStats = {};
			const HRESULT mediaHr = m_pDXGISwapChainMedia->GetFrameStatisticsMedia(&mediaStats);
			m_DxgiMediaStatsHr.store(mediaHr, std::memory_order_relaxed);
			if (SUCCEEDED(mediaHr)) {
				const int mode = static_cast<int>(mediaStats.CompositionMode);
				const int previousMode = m_DxgiPresentationMode.exchange(mode, std::memory_order_relaxed);
				if (previousMode >= 0 && previousMode != mode) {
					m_DxgiPresentationModeChanges.fetch_add(1, std::memory_order_relaxed);
				}
			}
			m_DxgiMediaStatsPollCountdown = 29;
		}
		else {
			--m_DxgiMediaStatsPollCountdown;
		}
	}
	if (FAILED(hr) && rifePresentation) {
		RecordRifeD3DFailure(RIFE_D3D_FAILURE_RENDER_PRESENT, hr);
	}
	DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : Present() failed with error {}", HR2Str(hr));

	m_RenderStats.presentticks = GetPreciseTick() - tick3;

	if (hr == DXGI_ERROR_INVALID_CALL && m_pFilter->m_bIsD3DFullscreen) {
		InitSwapChain(false);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::FillBlack()
{
	CheckPointer(m_pDXGISwapChain1, E_ABORT);

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FillBlack() : GetBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}

	ID3D11RenderTargetView* pRenderTargetView;
	hr = m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FillBlack() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	const FLOAT ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	m_pDeviceContext->ClearRenderTargetView(pRenderTargetView, ClearColor);
	pRenderTargetView->Release();

	if (m_bShowStats) {
		hr = DrawStats(pBackBuffer);
	}
	DrawToggleMessage(pBackBuffer);

	if (m_bAlphaBitmapEnable) {
		D3D11_TEXTURE2D_DESC desc;
		pBackBuffer->GetDesc(&desc);
		D3D11_VIEWPORT VP = {
			m_AlphaBitmapNRectDest.left * desc.Width,
			m_AlphaBitmapNRectDest.top * desc.Height,
			(m_AlphaBitmapNRectDest.right - m_AlphaBitmapNRectDest.left) * desc.Width,
			(m_AlphaBitmapNRectDest.bottom - m_AlphaBitmapNRectDest.top) * desc.Height,
			0.0f,
			1.0f
		};
		hr = AlphaBlt(m_TexAlphaBitmap.pShaderResource, pBackBuffer,
			m_pAlphaBitmapVertex, &VP,
			m_pSamplerLinear);
	}

	g_bPresent = true;
	hr = m_pDXGISwapChain1->Present(1, 0);
	g_bPresent = false;
	DLogIf(FAILED(hr), L"CDX11VideoProcessor::FillBlack() : Present() failed with error {}", HR2Str(hr));

	if (hr == DXGI_ERROR_INVALID_CALL && m_pFilter->m_bIsD3DFullscreen) {
		InitSwapChain(false);
	}

	return hr;
}

DWORD CDX11VideoProcessor::GetSourceBitRate() const
{
	return m_dwSourceBitRate ? m_dwSourceBitRate : m_pFilter->m_dwUpstreamBitRate;
}

unsigned CDX11VideoProcessor::ResolveMaxineUpscaleMode() const
{
	const DWORD sourceBitRate = GetSourceBitRate();
	const unsigned quality = static_cast<unsigned>(std::clamp(m_iMaxineQuality,
		static_cast<int>(MAXINE_QUALITY_Low), static_cast<int>(MAXINE_QUALITY_Ultra)));

	switch (m_iMaxineSourceMode) {
	case MAXINE_SOURCE_Bicubic:
		return 0;
	case MAXINE_SOURCE_HighBitrate:
		return 15u + quality;
	case MAXINE_SOURCE_StreamingMedium:
	case MAXINE_SOURCE_StreamingUltra:
		if (MaxineSupportsStreamingVSR(m_iMaxineGPU)) {
			return m_iMaxineSourceMode == MAXINE_SOURCE_StreamingMedium ? MaxineStreamingMedium : MaxineStreamingUltra;
		}
		return quality;
	case MAXINE_SOURCE_Auto:
		if (sourceBitRate > 0
				&& static_cast<unsigned long long>(sourceBitRate)
					>= static_cast<unsigned long long>(m_iMaxineAutoBitrate) * 1000000ull) {
			return 15u + quality;
		}
		[[fallthrough]];
	default:
		return quality;
	}
}

bool CDX11VideoProcessor::CanUseNativeMaxineStrength(const bool upscaleNeeded) const
{
#ifdef _WIN64
	if (m_iMaxineBlend == MAXINE_BLEND_Renderer) {
		return false;
	}
	if (m_iMaxineOperation == MAXINE_OPERATION_Upscale) {
		if (m_iMaxineSourceMode == MAXINE_SOURCE_Bicubic || !upscaleNeeded) {
			return false;
		}
		if (m_iMaxineDenoise != MAXINE_FILTER_Off || m_iMaxineDeblur != MAXINE_FILTER_Off) {
			return false;
		}
		return m_MaxineVSR.CanUseNativeStrength(ResolveMaxineUpscaleMode());
	}
	if (m_iMaxineOperation == MAXINE_OPERATION_Deblur) {
		if (m_iMaxineDeblur == MAXINE_FILTER_Off) {
			return false;
		}
		return m_MaxineDeblur.CanUseNativeStrength(11u + static_cast<unsigned>(m_iMaxineDeblur));
	}
#else
	UNREFERENCED_PARAMETER(upscaleNeeded);
#endif
	return false;
}

void CDX11VideoProcessor::GetMaxineGpuCapability(int& computeCapability, uint64_t& totalVramBytes) const
{
	MaxineGetGpuInfo(m_iMaxineGPU, computeCapability, totalVramBytes);
}

bool CDX11VideoProcessor::GetMaxineVSRTargetSize(const CRect& dstRect, CSize& targetSize, bool& upscaleNeeded)
{
	return GetMaxineVSRTargetSizeForInput(dstRect,
		CSize(static_cast<int>(m_srcRectWidth), static_cast<int>(m_srcRectHeight)),
		false, targetSize, upscaleNeeded);
}

bool CDX11VideoProcessor::GetMaxineVSRTargetSizeForInput(const CRect& dstRect, const CSize& sourceSize,
		const bool sourceAlreadyOriented, CSize& targetSize, bool& upscaleNeeded)
{
	targetSize = CSize(0, 0);
	upscaleNeeded = false;
	m_bMaxineOversampleClamped = false;
	m_bMaxineOversampleGuarded = false;

#ifdef _WIN64
	if (m_iMaxineOperation == MAXINE_OPERATION_Disabled) {
		m_strMaxineVSRStatus = L"Disabled";
		return false;
	}
	if (((m_iMaxineOperation == MAXINE_OPERATION_Upscale && m_iMaxineSourceMode != MAXINE_SOURCE_Bicubic)
				|| m_iMaxineOperation == MAXINE_OPERATION_Deblur)
			&& m_iMaxineAmount == 0) {
		m_strMaxineVSRStatus = L"AI amount 0%: normal resizing (Maxine bypassed)";
		return false;
	}
	if (m_VendorId != PCIV_NVIDIA) {
		m_strMaxineVSRStatus = L"Requires an NVIDIA GPU";
		return false;
	}
	const UINT sourceWidth = static_cast<UINT>(std::max<LONG>(0, sourceSize.cx));
	const UINT sourceHeight = static_cast<UINT>(std::max<LONG>(0, sourceSize.cy));
	if (!sourceWidth || !sourceHeight) {
		m_strMaxineVSRStatus = L"Waiting for source dimensions";
		return false;
	}
	if (m_iMaxineSourceLimit == SUPERRES_Disable) {
		m_strMaxineVSRStatus = L"Maxine source limit is disabled";
		return false;
	}
	if (!SourceMatchesSuperResLimit(sourceWidth, sourceHeight, m_iMaxineSourceLimit)) {
		m_strMaxineVSRStatus = L"Source exceeds the selected Maxine limit";
		return false;
	}
	if (SourceIsHDR()) {
		m_strMaxineVSRStatus = L"HDR input is not supported yet";
		return false;
	}
	if (m_bVPUseRTXVideoHDR) {
		m_strMaxineVSRStatus = L"Disable RTX Video HDR to use Maxine";
		return false;
	}

	if (m_iMaxineOperation == MAXINE_OPERATION_Denoise) {
		if (m_iMaxineDenoise == MAXINE_FILTER_Off) {
			m_strMaxineVSRStatus = L"Denoise-only operation has no selected strength";
			return false;
		}
		targetSize = CSize(sourceWidth, sourceHeight);
		m_strMaxineVSRStatus = L"Eligible for same-resolution denoise";
		return true;
	}
	if (m_iMaxineOperation == MAXINE_OPERATION_Deblur) {
		if (m_iMaxineDeblur == MAXINE_FILTER_Off) {
			m_strMaxineVSRStatus = L"Deblur-only operation has no selected strength";
			return false;
		}
		targetSize = CSize(sourceWidth, sourceHeight);
		m_strMaxineVSRStatus = L"Eligible for same-resolution deblur";
		return true;
	}

	const unsigned resolvedMode = ResolveMaxineUpscaleMode();
	unsigned long long targetWidth = 0;
	unsigned long long targetHeight = 0;
	if (m_iMaxineScale == MAXINE_SCALE_MatchOutput) {
		const int dstWidth = dstRect.Width();
		const int dstHeight = dstRect.Height();
		if (dstWidth <= 0 || dstHeight <= 0) {
			m_strMaxineVSRStatus = L"Invalid player output size";
			return false;
		}

		// RIFE input is already presentation-oriented. At the full source size it
		// takes the same resolution-class target as raw playback, so paused and
		// playing frames match: a 720x1280 portrait video on a landscape display
		// upscales to 1080x1920 either way. A reduced RIFE working size matches
		// the fitted video rectangle instead; applying the class rule there would
		// enlarge a display-sized image only to shrink it again.
		const CSize presentationSource = GetRifeSourceContentSize();
		const bool fittedTarget = sourceAlreadyOriented && sourceSize != presentationSource;
		MaxineSpatialSize baseTarget = fittedTarget
			? MaxineSpatialSize{ static_cast<uint32_t>(dstWidth), static_cast<uint32_t>(dstHeight) }
			: ResolveMaxineMatchOutputBaseSize(
			{ static_cast<uint32_t>(std::max<LONG>(0, presentationSource.cx)),
			  static_cast<uint32_t>(std::max<LONG>(0, presentationSource.cy)) },
			{ static_cast<uint32_t>(dstWidth), static_cast<uint32_t>(dstHeight) },
			{ static_cast<uint32_t>(std::max<LONG>(0, m_DisplaySize.cx)),
			  static_cast<uint32_t>(std::max<LONG>(0, m_DisplaySize.cy)) },
			presentationSource.cy > presentationSource.cx);
		if (!sourceAlreadyOriented && (m_iRotation == 90 || m_iRotation == 270)) {
			std::swap(baseTarget.width, baseTarget.height);
		}
		if (!baseTarget.width || !baseTarget.height) {
			m_strMaxineVSRStatus = L"Invalid player output size";
			return false;
		}

		int oversample = NormalizeMaxineOversample(m_iMaxineOversample);
		if (oversample > MAXINE_OVERSAMPLE_Off) {
			int gpuCC = 0;
			uint64_t gpuVram = 0;
			GetMaxineGpuCapability(gpuCC, gpuVram);
			if (ShouldGuardMaxineM19Oversample(resolvedMode, oversample, baseTarget, gpuCC, gpuVram)) {
				oversample = MAXINE_OVERSAMPLE_Off;
				m_bMaxineOversampleGuarded = true;
			}
		}
		targetWidth = (static_cast<unsigned long long>(baseTarget.width) * oversample + 50ull) / 100ull;
		targetHeight = (static_cast<unsigned long long>(baseTarget.height) * oversample + 50ull) / 100ull;

		const unsigned long long maxWidth = static_cast<unsigned long long>(sourceWidth) * 4ull;
		const unsigned long long maxHeight = static_cast<unsigned long long>(sourceHeight) * 4ull;
		if (targetWidth > maxWidth || targetHeight > maxHeight) {
			const long double scaleX = static_cast<long double>(maxWidth) / targetWidth;
			const long double scaleY = static_cast<long double>(maxHeight) / targetHeight;
			const long double scale = std::min(scaleX, scaleY);
			targetWidth = std::min(maxWidth, std::max<unsigned long long>(sourceWidth,
				static_cast<unsigned long long>(std::llround(targetWidth * scale))));
			targetHeight = std::min(maxHeight, std::max<unsigned long long>(sourceHeight,
				static_cast<unsigned long long>(std::llround(targetHeight * scale))));
			m_bMaxineOversampleClamped = true;
		}
	}
	else {
		const int scale = m_iMaxineScale;
		if (scale != MAXINE_SCALE_1X && scale != MAXINE_SCALE_4_3X && scale != MAXINE_SCALE_1_5X
				&& scale != MAXINE_SCALE_2X && scale != MAXINE_SCALE_3X && scale != MAXINE_SCALE_4X) {
			m_strMaxineVSRStatus = L"Invalid Maxine output-size setting";
			return false;
		}
		targetWidth = (static_cast<unsigned long long>(sourceWidth) * scale + 50ull) / 100ull;
		targetHeight = (static_cast<unsigned long long>(sourceHeight) * scale + 50ull) / 100ull;
	}

	// Anamorphic/cropped output can shrink one axis while enlarging the other.
	// Keep the AI pass upscale-only; the final configured resizer handles reduction.
	const auto envelope = ResolveMaxineUpscaleEnvelope({sourceWidth, sourceHeight},
		{static_cast<uint32_t>(targetWidth), static_cast<uint32_t>(targetHeight)});
	if (!envelope.width || !envelope.height) {
		m_strMaxineVSRStatus = L"Aspect-correct output exceeds the Maxine 4x source limit";
		return false;
	}
	targetWidth = envelope.width;
	targetHeight = envelope.height;

	if (targetWidth > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
			|| targetHeight > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		m_strMaxineVSRStatus = L"Selected Maxine output exceeds the D3D11 texture-size limit";
		return false;
	}

	const bool enlarged = targetWidth > sourceWidth || targetHeight > sourceHeight;
	upscaleNeeded = enlarged;
	if (!enlarged) {
		targetWidth = sourceWidth;
		targetHeight = sourceHeight;
		if (MaxineModeSupportsSameSize(resolvedMode)) {
			upscaleNeeded = true;
		} else if (m_iMaxineDenoise == MAXINE_FILTER_Off && m_iMaxineDeblur == MAXINE_FILTER_Off) {
			m_strMaxineVSRStatus = L"Player output does not require upscaling";
			return false;
		}
	}

	targetSize = CSize(static_cast<int>(targetWidth), static_cast<int>(targetHeight));
	m_strMaxineVSRStatus = enlarged
		? L"Eligible for Maxine upscaling"
		: (upscaleNeeded ? L"Eligible for native 1:1 Maxine enhancement" : L"Eligible for cleanup passes");
	return true;
#else
	UNREFERENCED_PARAMETER(dstRect);
	UNREFERENCED_PARAMETER(sourceSize);
	UNREFERENCED_PARAMETER(sourceAlreadyOriented);
	m_strMaxineVSRStatus = L"Requires a 64-bit build";
	return false;
#endif
}

bool CDX11VideoProcessor::ApplyMaxine(Tex2D_t*& pInputTexture, CRect& srcRect, const CSize& sourceSize,
		const CSize& targetSize, const bool upscaleNeeded, const bool forceInputStaging,
		const MpcvrRifeCudaOutput* cudaInput, std::shared_ptr<const void> cudaInputKeepAlive,
		const bool allowShaderAmountFallback)
{
#ifdef _WIN64
	m_bMaxineVSRUsed = false;
	m_MaxineVSRInputSize = CSize(0, 0);
	m_MaxineVSRSize = CSize(0, 0);
	m_iMaxineResolvedMode = -1;
	m_bMaxineNativeStrengthUsed = false;
	m_strMaxinePipeline.clear();

	if (!pInputTexture || !pInputTexture->pShaderResource || sourceSize.cx <= 0 || sourceSize.cy <= 0) {
		m_strMaxineVSRStatus = L"The source texture cannot be sampled";
		return false;
	}

	// Single-pass AI VSR and Deblur-only pass AI amount directly to SDK
	// Strength (pre-clamp residual blend), skipping the extra base-resize +
	// ps_maxine_amount shader pass. Multi-pass chains, older SDKs and the
	// renderer blend setting use the shader blend, which fades the complete
	// pipeline towards the renderer's normal resize.
	const bool amountApplies = (m_iMaxineOperation == MAXINE_OPERATION_Upscale
			&& m_iMaxineSourceMode != MAXINE_SOURCE_Bicubic)
		|| m_iMaxineOperation == MAXINE_OPERATION_Deblur;
	const bool mixAmount = amountApplies && m_iMaxineAmount < 100;
	Tex2D_t original;
	if (mixAmount && allowShaderAmountFallback) original = *pInputTexture;
	const CRect originalRect = srcRect;

	const CRect inputRect(0, 0, sourceSize.cx, sourceSize.cy);
	D3D11_TEXTURE2D_DESC maxineInputDesc = {};
	pInputTexture->pTexture->GetDesc(&maxineInputDesc);
	// Keep precision already present in the SDR render or RIFE surface. The
	// optional CUDA handoff currently supplies BGRA8 only.
	const DXGI_FORMAT maxineFormat = !cudaInput && m_srcParams.CDepth > 8
			&& (maxineInputDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM
				|| maxineInputDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
		? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
	const bool directInputCompatible = maxineInputDesc.Format == maxineFormat
		&& maxineInputDesc.SampleDesc.Count == 1
		&& maxineInputDesc.Width == static_cast<UINT>(sourceSize.cx)
		&& maxineInputDesc.Height == static_cast<UINT>(sourceSize.cy)
		&& srcRect.left == 0 && srcRect.top == 0
		&& srcRect.right == sourceSize.cx && srcRect.bottom == sourceSize.cy;
	const bool directInput = CanUseDirectMaxineInput(directInputCompatible, forceInputStaging);

	Tex2D_t* pMaxineResult = pInputTexture;
	if (!directInput) {
		const HRESULT inputCreateHr = m_TexMaxineInput.CheckCreateSharedOrDefault(m_pDevice,
			maxineFormat, sourceSize.cx, sourceSize.cy);
		if (FAILED(inputCreateHr)) {
			m_strMaxineVSRStatus = L"Could not create the Maxine input texture";
			return false;
		}

		// Only the RIFE handoff opts into the copy path; format conversion or
		// resizing retains the existing point-sampled shader fallback.
		const bool copiedBgra = maxineFormat == DXGI_FORMAT_B8G8R8A8_UNORM
			&& !cudaInput && forceInputStaging && TryCopyMaxineBgraInput(m_pDeviceContext,
			pInputTexture->pTexture, m_TexMaxineInput.pTexture, srcRect);
		const HRESULT copyHr = cudaInput || copiedBgra ? S_OK : TextureCopyRect(*pInputTexture, m_TexMaxineInput.pTexture,
			srcRect, inputRect, m_pPS_Simple, nullptr, 0, false);
		if (FAILED(copyHr)) {
			m_strMaxineVSRStatus = L"Could not convert the source to the Maxine input format";
			return false;
		}
		pMaxineResult = &m_TexMaxineInput;
	}
	CSize currentSize = sourceSize;
	bool passesOk = true;
	bool ranPass = false;
	bool nativeStrengthUsed = false;
	const MpcvrRifeCudaOutput* pendingCudaInput = cudaInput;
	std::shared_ptr<const void> pendingCudaKeepAlive = std::move(cudaInputKeepAlive);
	int activePassCount = 0;
	if (m_iMaxineOperation == MAXINE_OPERATION_Upscale) {
		activePassCount += upscaleNeeded ? 1 : 0;
		activePassCount += m_iMaxineDenoise != MAXINE_FILTER_Off ? 1 : 0;
		activePassCount += m_iMaxineDeblur != MAXINE_FILTER_Off ? 1 : 0;
	} else {
		activePassCount = 1;
	}
	const bool releaseD3DImagesAfterRun = activePassCount > 1;
	const bool singlePassNativeStrengthEligible = activePassCount == 1 && amountApplies
		&& m_iMaxineBlend == MAXINE_BLEND_Maxine;
	const bool throttleMaxineForRife = m_pFrameInterpolationTexture != nullptr
		&& m_pFilter->m_Sets.iRifeMode != RIFE_MODE_Disabled;
	const bool waitForMaxineD3DInput = MaxinePlaybackInputWait
		|| m_pFilter->m_filterState == State_Paused;

	auto AppendPassName = [&](const wchar_t* name) {
		if (!m_strMaxinePipeline.empty()) {
			m_strMaxinePipeline.append(L" -> ");
		}
		m_strMaxinePipeline.append(name);
	};

	auto RunPass = [&](const MaxinePass pass) {
		Tex2D_t* pOutput = nullptr;
		CNvidiaMaxineVSR* pEffect = nullptr;
		CSize outputSize = currentSize;
		unsigned mode = 0;
		const wchar_t* passName = nullptr;

		switch (pass) {
		case MaxinePass::Upscale:
			if (m_iMaxineOperation != MAXINE_OPERATION_Upscale || !upscaleNeeded) {
				return true;
			}
			pOutput = &m_TexMaxineVSR;
			pEffect = &m_MaxineVSR;
			outputSize = targetSize;
			mode = ResolveMaxineUpscaleMode();
			m_iMaxineResolvedMode = static_cast<int>(mode);
			passName = L"Upscale";
			break;
		case MaxinePass::Denoise:
			if (m_iMaxineDenoise == MAXINE_FILTER_Off
					|| (m_iMaxineOperation != MAXINE_OPERATION_Upscale
						&& m_iMaxineOperation != MAXINE_OPERATION_Denoise)) {
				return true;
			}
			pOutput = &m_TexMaxineDenoise;
			pEffect = &m_MaxineDenoise;
			mode = 7u + static_cast<unsigned>(m_iMaxineDenoise);
			passName = L"Denoise";
			break;
		case MaxinePass::Deblur:
			if (m_iMaxineDeblur == MAXINE_FILTER_Off
					|| (m_iMaxineOperation != MAXINE_OPERATION_Upscale
						&& m_iMaxineOperation != MAXINE_OPERATION_Deblur)) {
				return true;
			}
			pOutput = &m_TexMaxineDeblur;
			pEffect = &m_MaxineDeblur;
			mode = 11u + static_cast<unsigned>(m_iMaxineDeblur);
			passName = L"Deblur";
			break;
		}

		const HRESULT createHr = pOutput->CheckCreateSharedOrDefault(m_pDevice, maxineFormat,
			outputSize.cx, outputSize.cy);
		if (FAILED(createHr)) {
			m_strMaxineVSRStatus = std::format(L"Could not create the Maxine {} texture", passName);
			return false;
		}
		const bool passUsesNativeStrength = singlePassNativeStrengthEligible
			&& ((pass == MaxinePass::Upscale && m_iMaxineSourceMode != MAXINE_SOURCE_Bicubic)
				|| (pass == MaxinePass::Deblur && m_iMaxineOperation == MAXINE_OPERATION_Deblur));
		const int passStrength = passUsesNativeStrength ? m_iMaxineAmount : m_iMaxineStrength;
		if (!pEffect->Process(m_pDeviceContext, pMaxineResult->pTexture,
				pOutput->pTexture, mode, m_iMaxineGPU, releaseD3DImagesAfterRun,
				throttleMaxineForRife, waitForMaxineD3DInput, pendingCudaInput,
				passStrength, pendingCudaInput ? std::move(pendingCudaKeepAlive) : std::shared_ptr<const void>{})) {
			if (pEffect->IsModelLoading()) {
				m_strMaxineVSRStatus = pEffect->GetStatus();
				return false;
			}
			m_strMaxineVSRStatus = std::format(L"{} failed: {} ({}x{} -> {}x{}, mode {})",
				passName, pEffect->GetStatus(), currentSize.cx, currentSize.cy,
				outputSize.cx, outputSize.cy, mode);
			return false;
		}

		if (passUsesNativeStrength && pEffect->IsNativeStrengthActive()) {
			nativeStrengthUsed = true;
		}
		pMaxineResult = pOutput;
		pendingCudaInput = nullptr;
		pendingCudaKeepAlive.reset();
		currentSize = outputSize;
		ranPass = true;
		AppendPassName(passName);
		if (m_strMaxineRuntimeInfo.empty()) {
			m_strMaxineRuntimeInfo = pEffect->GetRuntimeInfo();
		}
		return true;
	};

	if (m_iMaxineOperation == MAXINE_OPERATION_Upscale) {
		for (const MaxinePass pass : GetMaxinePassOrder(m_iMaxinePipeline)) {
			if (!RunPass(pass)) {
				passesOk = false;
				break;
			}
		}
	}
	else {
		passesOk = RunPass(m_iMaxineOperation == MAXINE_OPERATION_Denoise
			? MaxinePass::Denoise : MaxinePass::Deblur);
	}

	if (passesOk && ranPass) {
		if (mixAmount) {
			if (nativeStrengthUsed) {
				m_bMaxineNativeStrengthUsed = true;
				m_TexMaxineAmountEnhanced.Release();
				m_TexMaxineAmountBaseline.Release();
				m_TexMaxineAmountVPBaseline.Release();
			} else if (!allowShaderAmountFallback || !original.pShaderResource) {
				// Native strength was unexpectedly rejected while no D3D baseline
				// was exported yet; return false so the caller exports and retries.
				return false;
			} else {
				m_MaxineAmountSource = original;
				m_MaxineAmountSourceRect = originalRect;
				m_MaxineAmountExpectedTexture = pMaxineResult->pTexture;
				m_bMaxineAmountPending = true;
			}
		} else if (nativeStrengthUsed) {
			m_bMaxineNativeStrengthUsed = true;
		}
		pInputTexture = pMaxineResult;
		srcRect.SetRect(0, 0, currentSize.cx, currentSize.cy);
		m_bMaxineVSRUsed = true;
		m_MaxineVSRInputSize = sourceSize;
		m_MaxineVSRSize = currentSize;
		m_strMaxineVSRStatus = L"Active";
		return true;
	}
	return false;
#else
	UNREFERENCED_PARAMETER(pInputTexture);
	UNREFERENCED_PARAMETER(srcRect);
	UNREFERENCED_PARAMETER(sourceSize);
	UNREFERENCED_PARAMETER(targetSize);
	UNREFERENCED_PARAMETER(upscaleNeeded);
	UNREFERENCED_PARAMETER(forceInputStaging);
	UNREFERENCED_PARAMETER(cudaInput);
	UNREFERENCED_PARAMETER(cudaInputKeepAlive);
	UNREFERENCED_PARAMETER(allowShaderAmountFallback);
	return false;
#endif
}

void CDX11VideoProcessor::UpdateTexures()
{
	// A prepared image must not outlive a change of Maxine settings or sizing.
	m_RifePreparedMaxineKey.Clear();
	m_bMaxineAmountPending = false;
	m_bMaxineAmountBaselineOriented = false;
	m_MaxineAmountExpectedTexture = nullptr;
	m_MaxineAmountSource.Release();
	m_TexMaxineAmountEnhanced.Release();
	m_TexMaxineAmountBaseline.Release();
	m_TexMaxineAmountVPBaseline.Release();
	if (!m_srcWidth || !m_srcHeight) {
		return;
	}

	// D3D11 textures registered with CUDA must be unregistered before the
	// renderer releases or recreates them.
	m_MaxineVSR.Reset();
	m_MaxineDenoise.Reset();
	m_MaxineDeblur.Reset();
	m_bMaxineVSRUsed = false;
	m_MaxineVSRInputSize = CSize(0, 0);
	m_MaxineVSRSize = CSize(0, 0);
	m_iMaxineResolvedMode = -1;
	m_bMaxineOversampleClamped = false;
	m_bMaxineOversampleGuarded = false;
	m_bMaxineNativeStrengthUsed = false;
	m_strMaxinePipeline.clear();
	m_strMaxineRuntimeInfo.clear();
	m_TexMaxineInput.Release();
	m_TexMaxineVSR.Release();
	m_TexMaxineDenoise.Release();
	m_TexMaxineDeblur.Release();

	// TODO: try making w and h a multiple of 128.
	HRESULT hr = S_OK;
	CSize maxineTargetSize;
	bool maxineUpscaleNeeded = false;
	const bool canUseMaxineVSR = GetMaxineVSRTargetSize(m_videoRect, maxineTargetSize, maxineUpscaleNeeded);
	UNREFERENCED_PARAMETER(maxineUpscaleNeeded);

	if (m_D3D11VP.IsReady()) {
		if (m_bVPScaling && !canUseMaxineVSR) {
			CSize texsize = m_videoRect.Size();
			hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, texsize.cx, texsize.cy, Tex2D_DefaultShaderRTarget);
			if (FAILED(hr)) {
				hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
			}
		} else {
			hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
		}
	}
	else {
		hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_InternalTexFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
	}
}

void CDX11VideoProcessor::UpdatePostScaleTexures()
{
	const DXGI_FORMAT postScaleFmt = GetPostScaleTexFormat(m_InternalTexFmt);
	const bool needDither =
		(m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM && postScaleFmt != DXGI_FORMAT_B8G8R8A8_UNORM
		|| m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM && postScaleFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);

	m_bFinalPass = (m_bUseDither && needDither && m_TexDither.pTexture);
	if (m_bFinalPass) {
		m_pPSFinalPass.Release();
		m_bFinalPass = SUCCEEDED(CreatePShaderFromResource(
			&m_pPSFinalPass,
			(m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? IDF_PS_11_FINAL_PASS_10 : IDF_PS_11_FINAL_PASS
		));
	}

	const UINT numPostScaleSteps = GetPostScaleSteps();
	HRESULT hr = m_TexsPostScale.CheckCreate(m_pDevice, postScaleFmt, m_windowRect.Width(), m_windowRect.Height(), numPostScaleSteps);
	//UpdateStatsPostProc();
}

void CDX11VideoProcessor::UpdateUpscalingShaders()
{
	m_pShaderUpscaleX.Release();
	m_pShaderUpscaleY.Release();

	if (m_iUpscaling != UPSCALE_Nearest) {
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleX, s_Upscaling11ResIDs[m_iUpscaling].shaderX));
		if (m_iUpscaling == UPSCALE_Jinc2) {
			m_pShaderUpscaleY = m_pShaderUpscaleX;
		} else {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleY, s_Upscaling11ResIDs[m_iUpscaling].shaderY));
		}
	}

	UpdateScalingStrings();
}

void CDX11VideoProcessor::UpdateDownscalingShaders()
{
	m_pShaderDownscaleX.Release();
	m_pShaderDownscaleY.Release();

	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderDownscaleX, s_Downscaling11ResIDs[m_iDownscaling].shaderX));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderDownscaleY, s_Downscaling11ResIDs[m_iDownscaling].shaderY));

	UpdateScalingStrings();
}

HRESULT CDX11VideoProcessor::UpdateConvertColorShader()
{
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();
	ID3DBlob* pShaderCode = nullptr;

	int convertType = (m_bConvertToSdr && !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping))) ? SHADER_CONVERT_TO_SDR
		: (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) ? SHADER_CONVERT_TO_PQ
		: SHADER_CONVERT_NONE;

	MediaSideDataDOVIMetadata* pDOVIMetadata = m_Dovi.bValid ? &m_Dovi.msd : nullptr;

	HRESULT hr = GetShaderConvertColor(true,
		m_srcWidth,
		m_TexSrcVideo.desc.Width, m_TexSrcVideo.desc.Height,
		m_srcRect, m_srcParams, m_srcExFmt, pDOVIMetadata,
		m_iChromaScaling, convertType, false, m_bSdrToneMapping,
		&pShaderCode);
	if (S_OK == hr) {
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPSConvertColor);
		pShaderCode->Release();
	}

	if (m_bInterlaced && m_srcParams.Subsampling == 420 && m_srcParams.pDX11Planes) {
		hr = GetShaderConvertColor(true,
			m_srcWidth,
			m_TexSrcVideo.desc.Width, m_TexSrcVideo.desc.Height,
			m_srcRect, m_srcParams, m_srcExFmt, pDOVIMetadata,
			m_iChromaScaling, convertType, true, m_bSdrToneMapping,
			&pShaderCode);
		if (S_OK == hr) {
			hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPSConvertColorDeint);
			pShaderCode->Release();
		}
	}

	if (FAILED(hr)) {
		ASSERT(0);
		UINT resid = 0;
		if (m_srcParams.cformat == CF_YUY2) {
			resid = IDF_PS_11_CONVERT_YUY2;
		}
		else if (m_srcParams.pDX11Planes) {
			if (m_srcParams.pDX11Planes->FmtPlane3) {
				if (m_srcParams.cformat == CF_YV12 || m_srcParams.cformat == CF_YV16 || m_srcParams.cformat == CF_YV24) {
					resid = IDF_PS_11_CONVERT_PLANAR_YV;
				} else {
					resid = IDF_PS_11_CONVERT_PLANAR;
				}
			} else {
				resid = IDF_PS_11_CONVERT_BIPLANAR;
			}
		}
		else {
			resid = IDF_PS_11_CONVERT_COLOR;
		}
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSConvertColor, resid));

		return S_FALSE;
	}

	return hr;
}

void CDX11VideoProcessor::UpdateBitmapShader()
{
	if (m_bPGSSubtitles && SourceIsHDR10()) {
		if (m_bHdrDisplayModeEnabled) {
			float SDR_peak_lum;
			switch (m_iHdrOsdBrightness) {
				default:
					SDR_peak_lum = 100;
					break;
				case 1:
					SDR_peak_lum = 50;
					break;
				case 2:
					SDR_peak_lum = 30;
					break;
			}

			m_pPS_BitmapToFrame = m_pPS_Simple;
			m_dwStatsTextColor = TransferPQ(D3DCOLOR_XRGB(255, 255, 255), SDR_peak_lum);
		} else {
			if (m_bConvertToSdr) {
				m_pPS_BitmapToFrame.Release();
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_BitmapToFrame, IDF_PS_11_CONVERT_PQ_TO_SDR));
			} else {
				m_pPS_BitmapToFrame = m_pPS_Simple;
			}
			m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);
		}

		return;
	}

	if (m_bHdrDisplayModeEnabled
			&& (SourceIsHDR() || m_bVPUseRTXVideoHDR)) {
		UINT resid;
		float SDR_peak_lum;
		switch (m_iHdrOsdBrightness) {
		default:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ;
			SDR_peak_lum = 100;
			break;
		case 1:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ1;
			SDR_peak_lum = 50;
			break;
		case 2:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ2;
			SDR_peak_lum = 30;
			break;
		}
		m_pPS_BitmapToFrame.Release();
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_BitmapToFrame, resid));
		m_dwStatsTextColor = TransferPQ(D3DCOLOR_XRGB(255, 255, 255), SDR_peak_lum);
	}
	else {
		m_pPS_BitmapToFrame = m_pPS_Simple;
		m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);
	}
}

HRESULT CDX11VideoProcessor::D3D11VPPass(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second)
{
	HRESULT hr = m_D3D11VP.SetRectangles(srcRect, dstRect);

	hr = m_D3D11VP.Process(pRenderTarget, m_SampleFormat, second);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::ProcessD3D11() : m_D3D11VP.Process() failed with error {}", HR2Str(hr));
	}

	return hr;
}

HRESULT CDX11VideoProcessor::ConvertColorPass(ID3D11Texture2D* pRenderTarget)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"ConvertColorPass() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	D3D11_TEXTURE2D_DESC targetDesc = {};
	pRenderTarget->GetDesc(&targetDesc);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = 0;
	VP.TopLeftY = 0;
	VP.Width = (FLOAT)targetDesc.Width;
	VP.Height = (FLOAT)targetDesc.Height;
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	const UINT Stride = sizeof(VERTEX);
	const UINT Offset = 0;

	// Set resources
	m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
	m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView.p, nullptr);
	m_pDeviceContext->RSSetViewports(1, &VP);
	m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
	m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
	if (m_bDeintBlend && m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE && m_pPSConvertColorDeint) {
		m_pDeviceContext->PSSetShader(m_pPSConvertColorDeint, nullptr, 0);
	} else {
		m_pDeviceContext->PSSetShader(m_pPSConvertColor, nullptr, 0);
	}
	m_pDeviceContext->PSSetShaderResources(0, 1, &m_TexSrcVideo.pShaderResource.p);
	m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexSrcVideo.pShaderResource2.p);
	m_pDeviceContext->PSSetShaderResources(2, 1, &m_TexSrcVideo.pShaderResource3.p);
	m_pDeviceContext->PSSetSamplers(0, 1, &m_pSamplerPoint.p);
	m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerLinear.p);
	m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_PSConvColorData.pConstants);
	m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pCorrectionConstants.p);
	m_pDeviceContext->PSSetConstantBuffers(2, 1, &m_pDoviCurvesConstantBuffer.p);
	if (m_pDoViDynamicConstants) {
		m_pDeviceContext->PSSetConstantBuffers(3, 1, &m_pDoViDynamicConstants.p);
	}
	m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	m_pDeviceContext->IASetVertexBuffers(0, 1, &m_PSConvColorData.pVertexBuffer, &Stride, &Offset);

	// Draw textured quad onto render target
	m_pDeviceContext->Draw(4, 0);

	ID3D11ShaderResourceView* views[3] = {};
	m_pDeviceContext->PSSetShaderResources(0, 3, views);

	return hr;
}

HRESULT CDX11VideoProcessor::ResizeShaderPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const int rotation, const bool flip)
{
	if (m_bMaxineAmountPending && Tex.pTexture == m_MaxineAmountExpectedTexture) {
		const Tex2D_t original = m_MaxineAmountSource;
		const CRect originalRect = m_MaxineAmountSourceRect;
		const int baselineRotation = m_bMaxineAmountBaselineOriented ? 0 : rotation;
		const bool baselineUsesVP = m_bMaxineAmountBaselineOriented;
		m_bMaxineAmountPending = false;
		m_bMaxineAmountBaselineOriented = false;
		m_MaxineAmountExpectedTexture = nullptr;
		m_MaxineAmountSource.Release();
		if (dstRect.IsRectEmpty() || !original.pShaderResource) return E_INVALIDARG;
		if (m_iMaxineAmount == 0) {
			return ResizeShaderPass(original, pRenderTarget, originalRect, dstRect, baselineRotation, flip);
		}

		D3D11_TEXTURE2D_DESC targetDesc = {};
		pRenderTarget->GetDesc(&targetDesc);
		const Tex2D_t* enhanced = &Tex;
		CPoint enhancedOffset(srcRect.left - dstRect.left, srcRect.top - dstRect.top);
		HRESULT amountHr;
		// Sample the Maxine result directly when the intermediate draw would
		// only move its pixels. Preserve any resize, transform or format conversion.
		if (srcRect.Size() != dstRect.Size() || rotation != 0 || flip
				|| Tex.desc.Format != targetDesc.Format || Tex.pTexture == pRenderTarget) {
			amountHr = m_TexMaxineAmountEnhanced.CheckCreate(m_pDevice,
				targetDesc.Format, targetDesc.Width, targetDesc.Height, Tex2D_DefaultShaderRTarget);
			if (FAILED(amountHr)) return amountHr;
			amountHr = ResizeShaderPass(Tex, m_TexMaxineAmountEnhanced.pTexture,
				srcRect, dstRect, rotation, flip);
			if (FAILED(amountHr)) return amountHr;
			enhanced = &m_TexMaxineAmountEnhanced;
			enhancedOffset = CPoint(0, 0);
		}

		// Fuse only when the normal policy actually selects one-pass Jinc2m.
		// Other filters use the ordinary two-axis/50%-reduction decisions.
		const bool quarterTurn = baselineRotation == 90 || baselineRotation == 270;
		const int w1 = quarterTurn ? originalRect.Height() : originalRect.Width();
		const int h1 = quarterTurn ? originalRect.Width() : originalRect.Height();
		const int k = m_bInterpolateAt50pct ? 2 : 1;
		const bool fusedJinc = !baselineUsesVP && m_iUpscaling == UPSCALE_Jinc2
			&& w1 != dstRect.Width() && h1 != dstRect.Height()
			&& w1 <= k * dstRect.Width() && h1 <= k * dstRect.Height();
		Tex2D_t baseline;
		CRect baselineRect;
		int drawRotation = 0;
		bool drawFlip = false;
		ID3D11PixelShader** blendShader;
		UINT resource;
		if (fusedJinc) {
			baseline = original;
			baselineRect = originalRect;
			drawRotation = baselineRotation;
			drawFlip = flip;
			blendShader = &m_pPSMaxineAmount.p;
			resource = IDF_PS_11_MAXINE_AMOUNT;
		} else {
			amountHr = m_TexMaxineAmountBaseline.CheckCreate(m_pDevice,
				targetDesc.Format, targetDesc.Width, targetDesc.Height, Tex2D_DefaultShaderRTarget);
			if (FAILED(amountHr)) return amountHr;
			amountHr = ResizeShaderPass(original, m_TexMaxineAmountBaseline.pTexture,
				originalRect, dstRect, baselineRotation, flip);
			if (FAILED(amountHr)) return amountHr;
			baseline = m_TexMaxineAmountBaseline;
			baselineRect = dstRect;
			blendShader = &m_pPSMaxineMix.p;
			resource = IDF_PS_11_MAXINE_MIX;
		}
		if (!*blendShader) {
			amountHr = CreatePShaderFromResource(blendShader, resource);
			if (FAILED(amountHr)) return amountHr;
		}
		if (!m_pMaxineAmountConstants) {
			D3D11_BUFFER_DESC desc = {};
			desc.ByteWidth = 16;
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			amountHr = m_pDevice->CreateBuffer(&desc, nullptr, &m_pMaxineAmountConstants);
			if (FAILED(amountHr)) return amountHr;
		}
		const float constants[4] = {static_cast<float>(enhancedOffset.x),
			static_cast<float>(enhancedOffset.y), m_iMaxineAmount / 100.0f, 0};
		D3D11_MAPPED_SUBRESOURCE mapped = {};
		amountHr = m_pDeviceContext->Map(m_pMaxineAmountConstants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
		if (FAILED(amountHr)) return amountHr;
		memcpy(mapped.pData, constants, sizeof(constants));
		m_pDeviceContext->Unmap(m_pMaxineAmountConstants, 0);
		m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
		m_pDeviceContext->PSSetShaderResources(1, 1, &enhanced->pShaderResource.p);
		m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pMaxineAmountConstants.p);
		amountHr = TextureResizeShader(baseline, pRenderTarget, baselineRect, dstRect,
			*blendShader, drawRotation, drawFlip);
		ID3D11ShaderResourceView* emptyView = nullptr;
		ID3D11Buffer* emptyBuffer = nullptr;
		m_pDeviceContext->PSSetShaderResources(1, 1, &emptyView);
		m_pDeviceContext->PSSetConstantBuffers(1, 1, &emptyBuffer);
		return amountHr;
	}

	HRESULT hr = S_OK;
	const int w2 = dstRect.Width();
	const int h2 = dstRect.Height();
	const int k = m_bInterpolateAt50pct ? 2 : 1;

	int w1, h1;
	ID3D11PixelShader* resizerX;
	ID3D11PixelShader* resizerY;
	if (rotation == 90 || rotation == 270) {
		w1 = srcRect.Height();
		h1 = srcRect.Width();
		resizerX = (w1 == w2) ? nullptr : (w1 > k * w2) ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p; // use Y scaling here
		if (resizerX) {
			resizerY = (h1 == h2) ? nullptr : (h1 > k * h2) ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p;
		} else {
			resizerY = (h1 == h2) ? nullptr : (h1 > k * h2) ? m_pShaderDownscaleX.p : m_pShaderUpscaleX.p; // use X scaling here
		}
	} else {
		w1 = srcRect.Width();
		h1 = srcRect.Height();
		resizerX = (w1 == w2) ? nullptr : (w1 > k * w2) ? m_pShaderDownscaleX.p : m_pShaderUpscaleX.p;
		resizerY = (h1 == h2) ? nullptr : (h1 > k * h2) ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p;
	}

	if (resizerX && resizerY) {
		// two pass resize

		D3D11_TEXTURE2D_DESC desc;
		pRenderTarget->GetDesc(&desc);

		if (resizerX == resizerY) {
			// one pass resize
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerX, rotation, flip);
			DLogIf(FAILED(hr), L"CDX11VideoProcessor::ResizeShaderPass() : failed with error {}", HR2Str(hr));

			return hr;
		}

		// check intermediate texture
		const UINT texWidth  = desc.Width;
		const UINT texHeight = h1;

		if (m_TexResize.pTexture) {
			if (texWidth != m_TexResize.desc.Width || texHeight != m_TexResize.desc.Height) {
				m_TexResize.Release(); // need new texture
			}
		}

		if (!m_TexResize.pTexture) {
			// use only float textures here
			hr = m_TexResize.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, texWidth, texHeight, Tex2D_DefaultShaderRTarget);
			if (FAILED(hr)) {
				DLog(L"CDX11VideoProcessor::ResizeShaderPass() : m_TexResize.Create() failed with error {}", HR2Str(hr));
				return hr;
			}
		}

		CRect resizeRect(dstRect.left, 0, dstRect.right, texHeight);

		// First resize pass
		hr = TextureResizeShader(Tex, m_TexResize.pTexture, srcRect, resizeRect, resizerX, rotation, flip);
		// Second resize pass
		hr = TextureResizeShader(m_TexResize, pRenderTarget, resizeRect, dstRect, resizerY, 0, false);
	}
	else {
		if (resizerX) {
			// one pass resize for width
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerX, rotation, flip);
		}
		else if (resizerY) {
			// one pass resize for height
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerY, rotation, flip);
		}
		else {
			// no resize
			hr = TextureCopyRect(Tex, pRenderTarget, srcRect, dstRect, m_pPS_Simple, nullptr, rotation, flip);
		}
	}

	DLogIf(FAILED(hr), L"CDX11VideoProcessor::ResizeShaderPass() : failed with error {}", HR2Str(hr));

	return hr;
}

HRESULT CDX11VideoProcessor::FinalPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FinalPass() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, 0, false);
	if (FAILED(hr)) {
		return hr;
	}

	const FLOAT constants[4] = { (float)Tex.desc.Width / dither_size, (float)Tex.desc.Height / dither_size, 0, 0 };
	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pFinalPassConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FinalPass() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pFinalPassConstantBuffer, 0);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)dstRect.left;
	VP.TopLeftY = (FLOAT)dstRect.top;
	VP.Width    = (FLOAT)dstRect.Width();
	VP.Height   = (FLOAT)dstRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	// Set resources
	m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexDither.pShaderResource.p);
	m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerDither.p);

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, m_pPSFinalPass, Tex.pShaderResource, m_pSamplerPoint, m_pFinalPassConstantBuffer, m_pVertexBuffer);

	ID3D11ShaderResourceView* views[1] = {};
	m_pDeviceContext->PSSetShaderResources(1, 1, views);

	return hr;
}

void CDX11VideoProcessor::UpdateSdrEnhanceShader()
{
	if (m_iSdrEnhanceMode == SDR_ENHANCE_Off || SourceIsHDR() || m_bVPUseRTXVideoHDR) {
		m_pPSSdrEnhance.Release();
		m_SdrEnhanceTimer.Release();
		return;
	}
	if (!m_pPSSdrEnhance) {
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSSdrEnhance, IDF_PS_11_SDR_ENHANCE));
	}
}

HRESULT CDX11VideoProcessor::SdrEnhancePass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& rect,
	const bool rifeSourcePreparation)
{
	HRESULT hr = S_OK;
	if (!m_pSdrEnhanceConstants) {
		D3D11_BUFFER_DESC desc = {};
		desc.ByteWidth = 32;
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		hr = m_pDevice->CreateBuffer(&desc, nullptr, &m_pSdrEnhanceConstants);
		if (FAILED(hr)) return hr;
	}

	// The split is in render-target pixels, so it stays at the middle of the
	// video in source-sized RIFE input and in the presentation-sized frame.
	const bool split = m_iSdrEnhanceMode == SDR_ENHANCE_Split;
	const float constants[8] = {
		m_iSdrEnhanceContrast / 100.0f, m_iSdrEnhancePivot / 100.0f,
		m_iSdrEnhanceVibrance / 100.0f, m_iSdrEnhanceSkinProtection / 100.0f,
		split ? rect.left + rect.Width() * 0.5f : -1.0f, std::max(1.0f, rect.Width() / 1920.0f),
		0, 0
	};
	D3D11_MAPPED_SUBRESOURCE mapped = {};
	hr = m_pDeviceContext->Map(m_pSdrEnhanceConstants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
	if (FAILED(hr)) return hr;
	memcpy(mapped.pData, constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pSdrEnhanceConstants, 0);

	m_SdrEnhanceTimer.Begin(m_pDevice, m_pDeviceContext);
	hr = TextureCopyRect(Tex, pRenderTarget, rect, rect, m_pPSSdrEnhance, m_pSdrEnhanceConstants, 0, false);
	m_SdrEnhanceTimer.End(m_pDeviceContext);
	m_SdrEnhanceSize = rect.Size();
	m_bSdrEnhanceBeforeInterpolation = rifeSourcePreparation || m_iFrameInterpolationMode != FRUC_MODE_Disabled;
	return hr;
}

void CDX11VideoProcessor::DrawSubtitles(ID3D11Texture2D* pRenderTarget)
{
	HRESULT hr = S_OK;

	CComPtr<ISubPic> pSubPic = m_pFilter->GetSubPic(m_rtStart);
	if (pSubPic) {
		RECT rcSource, rcDest;
		hr = pSubPic->GetSourceAndDest(m_windowRect, m_videoRect, &rcSource, &rcDest, FALSE, {}, 0, FALSE);
		if (SUCCEEDED(hr)) {
			ID3D11RenderTargetView* pRenderTargetView;
			hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
			if (SUCCEEDED(hr)) {
				// Set render target and shaders
				m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
				m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
				m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
				m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
				if (m_bPGSSubtitles && SourceIsHDR10() && m_bConvertToSdr && m_pCorrectionConstants) {
					m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_pCorrectionConstants.p);
				}

				// call the function for drawing subtitles
				hr = pSubPic->AlphaBlt(&rcSource, &rcDest, nullptr);

				pRenderTargetView->Release();
			}
		}
		return;
	}

	if (m_pFilter->m_pSub11CallBack) {
		ID3D11RenderTargetView* pRenderTargetView;
		hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
		if (SUCCEEDED(hr)) {
			const CRect rSrcPri(POINT(0, 0), m_windowRect.Size());
			const CRect rDstVid(m_videoRect);
			const auto rtStart = m_pFilter->m_rtStartTime + m_rtStart;

			// Set render target and shaders
			m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
			m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
			m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
			m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
			if (m_bPGSSubtitles && SourceIsHDR10() && m_bConvertToSdr && m_pCorrectionConstants) {
				m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_pCorrectionConstants.p);
			}

			// call the function for drawing subtitles
			hr = m_pFilter->m_pSub11CallBack->Render11(rtStart, 0, m_rtAvgTimePerFrame, rDstVid, rDstVid, rSrcPri,
													   1., m_iStereo3dTransform == 1 ? m_nStereoSubtitlesOffsetInPixels : 0);

			pRenderTargetView->Release();
		}
	}
}

HRESULT CDX11VideoProcessor::Process(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect,
		const bool second, const bool rifeSourcePreparation)
{
	m_bRifeOutputSharpenApplied = false;
	if (!m_pFrameInterpolationTexture) UpdateRifeVsrSourceRequest(rifeSourcePreparation);
	m_bMaxineAmountPending = false;
	m_bMaxineAmountBaselineOriented = false;
	m_MaxineAmountExpectedTexture = nullptr;
	m_MaxineAmountSource.Release();
	if (!rifeSourcePreparation) {
		m_bRifeUpscaleUsed = false;
		m_strRifeUpscaleStatus.clear();
	}
	if (m_pFrameInterpolationTexture && m_pFrameInterpolationView) {
		Tex2D_t prepared;
		prepared.pTexture = m_pFrameInterpolationTexture;
		prepared.pShaderResource = m_pFrameInterpolationView;
		m_pFrameInterpolationTexture->GetDesc(&prepared.desc);
		const CSize contentSize = GetRifePresentationContentSize(m_RifeRenderingSurface);
		const CRect contentRect(
			0,
			0,
			std::min<UINT>(static_cast<UINT>(std::max<LONG>(0, contentSize.cx)), prepared.desc.Width),
			std::min<UINT>(static_cast<UINT>(std::max<LONG>(0, contentSize.cy)), prepared.desc.Height));
		if (contentRect.IsRectEmpty() || dstRect.IsRectEmpty()) {
			return E_FAIL;
		}
		if (m_TexRifePreparedMaxine.pTexture
				&& m_RifePreparedMaxineKey.Matches(m_FrameInterpolationGeneration.load(),
					m_rtStart, m_RifeRenderingSurface)
				&& m_RifePreparedMaxineDestRect == dstRect) {
			m_bMaxineVSRUsed = true;
			m_MaxineVSRInputSize = contentRect.Size();
			m_MaxineVSRSize = m_RifePreparedMaxineSize;
			m_iMaxineResolvedMode = m_RifePreparedMaxineMode;
			m_bMaxineOversampleClamped = m_RifePreparedMaxineOversampleClamped;
			m_bMaxineOversampleGuarded = m_RifePreparedMaxineOversampleGuarded;
			m_bMaxineNativeStrengthUsed = m_RifePreparedMaxineNativeStrengthUsed;
			m_strMaxinePipeline = m_RifePreparedMaxinePipeline;
			m_strMaxineVSRStatus = m_RifePreparedMaxineStatus;
			return ResizeRifePresentation(m_TexRifePreparedMaxine, pRenderTarget,
				m_RifePreparedMaxineInputRect, dstRect);
		}

		// RIFE works on the explicitly selected, presentation-oriented image.
		// Apply Maxine after interpolation so generated frames receive the same
		// enhancement as source frames and Match output uses the real player size.
		Tex2D_t* pInputTexture = &prepared;
		CRect inputRect = contentRect;
		m_bMaxineVSRUsed = false;
		m_MaxineVSRInputSize = CSize(0, 0);
		m_MaxineVSRSize = CSize(0, 0);
		m_iMaxineResolvedMode = -1;
		m_strMaxinePipeline.clear();
		CSize maxineTargetSize;
		bool maxineUpscaleNeeded = false;
		const auto cudaOutput = m_RifeRenderingSurface < FrameInterpolationSurfaceCount
			? m_FrameInterpolationPresentationSurfaces[m_RifeRenderingSurface].cudaOutput : nullptr;
		bool enhanced = false;
		const bool canUseMaxine = GetMaxineVSRTargetSizeForInput(dstRect, contentRect.Size(), true,
			maxineTargetSize, maxineUpscaleNeeded);
		const bool useNativeStrength = canUseMaxine && CanUseNativeMaxineStrength(maxineUpscaleNeeded);
		bool cudaExported = false;
		// Partial shader blending needs the original image in D3D. Skip this export
		// when native SDK Strength handles AI amount directly inside Maxine.
		if (cudaOutput && canUseMaxine && !useNativeStrength
				&& ((m_iMaxineOperation == MAXINE_OPERATION_Upscale && m_iMaxineSourceMode != MAXINE_SOURCE_Bicubic)
					|| m_iMaxineOperation == MAXINE_OPERATION_Deblur)
				&& m_iMaxineAmount < 100) {
			if (!cudaOutput->Export(m_pFrameInterpolationTexture)) return E_FAIL;
			cudaExported = true;
		}
		if (canUseMaxine) {
			// RIFE keeps its input/output D3D11 textures CUDA-registered between
			// inference calls. NvCV cannot register the same resource independently,
			// so always stage RIFE-owned presentation textures before Maxine interop.
			enhanced = ApplyMaxine(pInputTexture, inputRect, contentRect.Size(),
				maxineTargetSize, maxineUpscaleNeeded, true,
				cudaOutput ? &cudaOutput->GetImage() : nullptr,
				cudaOutput,
				!cudaOutput || cudaExported);
		}
		// A setting/size/GPU/runtime change may reject the optional handoff.
		// Export the complete padded image before any shader samples the surface.
		if (cudaOutput && !enhanced) {
			if (!cudaExported && !cudaOutput->Export(m_pFrameInterpolationTexture)) return E_FAIL;
			// Unsupported bindings/settings must still receive the same Maxine
			// processing as source frames through the ordinary D3D route.
			if (canUseMaxine) {
				ApplyMaxine(pInputTexture, inputRect, contentRect.Size(),
					maxineTargetSize, maxineUpscaleNeeded, true);
			}
		}
		// Original and generated RIFE frames need a real VP upscale for native
		// RTX VSR. Source preparation remains at the selected inference size.
		// Maxine selection excludes this route even when its effect is ineligible.
		if (TryRifeVideoProcessorUpscale(*pInputTexture, pRenderTarget, inputRect, dstRect)) return S_OK;
		return ResizeRifePresentation(*pInputTexture, pRenderTarget, inputRect, dstRect);
	}

	HRESULT hr = S_OK;
	m_bDitherUsed = false;
	int rotation = m_iRotation;

	CRect rSrc = srcRect;
	Tex2D_t* pInputTexture = nullptr;

	const UINT numSteps = GetPostScaleSteps();
	CSize maxineTargetSize;
	bool maxineUpscaleNeeded = false;
	// RIFE source preparation uses its working size. Maxine is applied to
	// the source and generated RIFE presentation frames after interpolation.
	const bool canUseMaxineVSR = !rifeSourcePreparation
		&& GetMaxineVSRTargetSize(dstRect, maxineTargetSize, maxineUpscaleNeeded);
	Tex2D_t* pConvertOutput = &m_TexConvertOutput;
	CTex2DRing* pPostScaleTextures = &m_TexsPostScale;

	if (rifeSourcePreparation) {
		pConvertOutput = &m_TexRifeConvertOutput;
		pPostScaleTextures = &m_TexsRifePostScale;

		// Keep the VP pass in unrotated source space. Rotation is applied by
		// ResizeShaderPass below so the RIFE input geometry remains stable.
		const auto convertPolicy = ResolveRifeVpIntermediateSize(
			{ m_srcRectWidth, m_srcRectHeight },
			{ static_cast<uint32_t>(std::max<LONG>(0, dstRect.Width())),
			  static_cast<uint32_t>(std::max<LONG>(0, dstRect.Height())) },
			m_D3D11VP.IsReady() && m_bVPScaling, canUseMaxineVSR, m_iRotation);
		const CSize convertSize(
			static_cast<int>(convertPolicy.width), static_cast<int>(convertPolicy.height));

		const DXGI_FORMAT convertFormat = m_D3D11VP.IsReady() ? m_D3D11OutputFmt : m_InternalTexFmt;
		hr = pConvertOutput->CheckCreate(m_pDevice, convertFormat,
			convertSize.cx, convertSize.cy, Tex2D_DefaultShaderRTarget);
		if (FAILED(hr)) {
			return hr;
		}

		hr = pPostScaleTextures->CheckCreate(m_pDevice, GetPostScaleTexFormat(GetRifeSurfaceFormat()),
			dstRect.Width(), dstRect.Height(), numSteps);
		if (FAILED(hr)) {
			return hr;
		}
	}

	bool amountVpBaselinePrepared = false;
    if (m_D3D11VP.IsReady()) {
        if (canUseMaxineVSR && m_bVPScaling && !CanUseNativeMaxineStrength(maxineUpscaleNeeded)
                && ((m_iMaxineOperation == MAXINE_OPERATION_Upscale && m_iMaxineSourceMode != MAXINE_SOURCE_Bicubic)
                    || m_iMaxineOperation == MAXINE_OPERATION_Deblur)
                && m_iMaxineAmount < 100) {
            // Same source/field and configured VP rotation as normal resizing.
            // This precedes the temporary identity rotation used for Maxine.
            hr = m_TexMaxineAmountVPBaseline.CheckCreate(m_pDevice, m_D3D11OutputFmt,
                dstRect.Width(), dstRect.Height(), Tex2D_DefaultShaderRTarget);
            if (FAILED(hr)) return hr;
            hr = D3D11VPPass(m_TexMaxineAmountVPBaseline.pTexture, srcRect,
                CRect(0, 0, dstRect.Width(), dstRect.Height()), second);
            if (FAILED(hr)) return hr;
            amountVpBaselinePrepared = true;
        }
		if (!(m_iSwapEffect == SWAPEFFECT_Discard && (m_VendorId == PCIV_AMDATI || m_VendorId == PCIV_INTEL))) {
			const bool bNeedShaderTransform = rifeSourcePreparation || canUseMaxineVSR ||
				(pConvertOutput->desc.Width != dstRect.Width() || pConvertOutput->desc.Height != dstRect.Height() || m_bFlip
				|| (!rifeSourcePreparation && (dstRect.right > m_windowRect.right || dstRect.bottom > m_windowRect.bottom)))
				|| (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)); // At least on Nvidia we can sometimes get the "D3D11: Removing Device" error here when HDR Passthrough.
			if (!bNeedShaderTransform && !numSteps) {
				m_bVPScalingUseShaders = false;
				hr = D3D11VPPass(pRenderTarget, rSrc, dstRect, second);

				return hr;
			}
		}

		CRect rect(0, 0, pConvertOutput->desc.Width, pConvertOutput->desc.Height);
		const bool deferRotationForMaxine = canUseMaxineVSR && m_iRotation != 0;
		const bool deferRotationForRife = rifeSourcePreparation && m_iRotation != 0;
		const bool deferRotation = deferRotationForMaxine || deferRotationForRife;
		if (deferRotation) {
			m_D3D11VP.SetRotation(D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY);
		}
		hr = D3D11VPPass(pConvertOutput->pTexture, rSrc, rect, second);
		if (deferRotation) {
			m_D3D11VP.SetRotation(static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(m_iRotation / 90));
		}
		pInputTexture = pConvertOutput;
		rSrc = rect;
		rotation = deferRotation ? m_iRotation : 0;
	}
	else if (m_PSConvColorData.bEnable) {
		ConvertColorPass(pConvertOutput->pTexture);
		pInputTexture = pConvertOutput;
		rSrc.SetRect(0, 0, pConvertOutput->desc.Width, pConvertOutput->desc.Height);
	}
	else {
		pInputTexture = &m_TexSrcVideo;
	}

	m_bMaxineVSRUsed = false;
	m_MaxineVSRInputSize = CSize(0, 0);
	m_MaxineVSRSize = CSize(0, 0);
	m_iMaxineResolvedMode = -1;
	m_strMaxinePipeline.clear();
	if (canUseMaxineVSR) {
		ApplyMaxine(pInputTexture, rSrc,
			CSize(static_cast<int>(m_srcRectWidth), static_cast<int>(m_srcRectHeight)),
			maxineTargetSize, maxineUpscaleNeeded, false);
	}

    if (amountVpBaselinePrepared && m_bMaxineAmountPending) {
        m_MaxineAmountSource = m_TexMaxineAmountVPBaseline;
        m_MaxineAmountSourceRect = CRect(0, 0, dstRect.Width(), dstRect.Height());
        m_bMaxineAmountBaselineOriented = true;
    }

	if (numSteps) {
		UINT step = 0;
		Tex2D_t* pTex = pPostScaleTextures->GetFirstTex();
		ID3D11Texture2D* pRT = pTex->pTexture;

		auto StepSetting = [&]() {
			step++;
			pInputTexture = pTex;
			if (step < numSteps) {
				pTex = pPostScaleTextures->GetNextTex();
				pRT = pTex->pTexture;
			} else {
				pRT = pRenderTarget;
			}
		};

		CRect rect;
		rect.IntersectRect(dstRect, CRect(0, 0, pTex->desc.Width, pTex->desc.Height));

		if (m_D3D11VP.IsReady()) {
			m_bVPScalingUseShaders = rSrc.Width() != dstRect.Width() || rSrc.Height() != dstRect.Height();
		}

		if (rSrc != dstRect || rotation != 0 || m_bMaxineAmountPending) {
			hr = ResizeShaderPass(*pInputTexture, pRT, rSrc, dstRect, rotation, m_bFlip);
		} else {
			pTex = pInputTexture; // Hmm
		}

		if (m_pPSCorrection) {
			StepSetting();
			const bool bMeasured = m_bSdrMeasureActive && MeasureHdrPeak(*pInputTexture, rect) == S_OK;
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSCorrection, m_pCorrectionConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				ReadHdrMeasureStats();
			}
		}

		if (m_pPSHDR10ToneMapping) {
			StepSetting();

			if (m_pDoViDynamicConstants) {
				m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pDoViDynamicConstants.p);
			}

			const bool bMeasured = m_bHdrLocalMeasureActive && MeasureHdrPeak(*pInputTexture, rect) == S_OK;
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHDR10ToneMapping, m_pHDR10ToneMappingConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				ReadHdrMeasureStats();
			}
		}

		if (SdrEnhanceActive()) {
			StepSetting();
			hr = SdrEnhancePass(*pInputTexture, pRT, rect, rifeSourcePreparation);
		}

		if (m_pPostScaleShaders.size()) {
			static __int64 counter = 0;
			static long start = GetTickCount();

			long stop = GetTickCount();
			long diff = stop - start;
			if (diff >= 10 * 60 * 1000) {
				start = stop;    // reset after 10 min (ps float has its limits in both range and accuracy)
			}

			PS_EXTSHADER_CONSTANTS ConstData = {
				{1.0f / pTex->desc.Width, 1.0f / pTex->desc.Height },
				{(float)pTex->desc.Width, (float)pTex->desc.Height},
				counter++,
				(float)diff / 1000,
				0, 0
			};
			m_pDeviceContext->UpdateSubresource(m_pPostScaleConstants, 0, nullptr, &ConstData, 0, 0);

			for (UINT idx = 0; idx < m_pPostScaleShaders.size(); idx++) {
				StepSetting();
				hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPostScaleShaders[idx].shader, m_pPostScaleConstants, 0, false);
			}
		}

		if (m_pPSHalfOUtoInterlace) {
			if (!rifeSourcePreparation) {
				DrawSubtitles(pRT);
			}

			StepSetting();
			FLOAT ConstData[] = {
				(float)pTex->desc.Height, 0,
				(float)dstRect.top / pTex->desc.Height, (float)dstRect.bottom / pTex->desc.Height,
			};
			D3D11_MAPPED_SUBRESOURCE mr;
			hr = m_pDeviceContext->Map(m_pHalfOUtoInterlaceConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
			if (SUCCEEDED(hr)) {
				memcpy(mr.pData, &ConstData, sizeof(ConstData));
				m_pDeviceContext->Unmap(m_pHalfOUtoInterlaceConstantBuffer, 0);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHalfOUtoInterlace, m_pHalfOUtoInterlaceConstantBuffer, 0, false);
		}

		if (m_bFinalPass) {
			StepSetting();
			hr = FinalPass(*pTex, pRT, rect, rect);
			m_bDitherUsed = true;
		}
	}
	else {
		hr = ResizeShaderPass(*pInputTexture, pRenderTarget, rSrc, dstRect, rotation, m_bFlip);
	}

	DLogIf(FAILED(hr), L"CDX11VideoProcessor::Process() : failed with error {}", HR2Str(hr));

	return hr;
}

void CDX11VideoProcessor::SetVideoRect(const CRect& videoRect)
{
	m_videoRect = videoRect;
	UpdateRenderRect();

	// Fixed Maxine scales do not need texture recreation for presentation-only
	// zoom changes. Match-output mode intentionally follows the player size.
	CSize maxineTargetSize;
	bool maxineUpscaleNeeded = false;
	if (m_iMaxineScale == MAXINE_SCALE_MatchOutput
			|| !GetMaxineVSRTargetSize(m_videoRect, maxineTargetSize, maxineUpscaleNeeded)) {
		UpdateTexures();
	}
}

HRESULT CDX11VideoProcessor::SetWindowRect(const CRect& windowRect)
{
	if (m_windowRect.Size() != windowRect.Size()) {
		ResetFrameInterpolation();
	}
	m_windowRect = windowRect;
	UpdateRenderRect();

	HRESULT hr = S_OK;
	const UINT w = m_windowRect.Width();
	const UINT h = m_windowRect.Height();

	if (m_pDXGISwapChain1 && !m_bExclusiveScreen) {
		hr = m_pDXGISwapChain1->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
	}

	UpdateStatsByWindow();

	UpdatePostScaleTexures();

	return hr;
}

HRESULT CDX11VideoProcessor::Reset(bool bDisplayModeChange)
{
	DLog(L"CDX11VideoProcessor::Reset({})", bDisplayModeChange);

	CAutoLock cRendererLock(&m_HDRToggleLock);

	if (bDisplayModeChange) {
		if (m_bDisplayModeChangeAfterHDRToggle) {
			m_bDisplayModeChangeAfterHDRToggle = false;
			return S_OK;
		}
	}

	if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR()) {
		MONITORINFOEXW mi = { sizeof(mi) };
		GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
		DisplayConfig_t displayConfig = {};

		if (GetDisplayConfig(mi.szDevice, displayConfig)) {
			const auto bHdrPassthroughSupport = displayConfig.HDRSupported() && displayConfig.HDREnabled();
			if ((bHdrPassthroughSupport && !m_bHdrPassthroughSupport) || (!displayConfig.HDREnabled() && m_bHdrPassthroughSupport)) {
				m_bHDRModeChangeOutside = true;

				if (m_pFilter->m_inputMT.IsValid()) {
					CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
					ReleaseSwapChain();

					if (m_iSwapEffect == SWAPEFFECT_Discard && !displayConfig.HDREnabled()) {
						m_pFilter->Init(true);
					} else {
						Init(m_hWnd, true);
					}
				}
			}
		}
	}

	return S_OK;
}

HRESULT CDX11VideoProcessor::GetCurentImage(long *pDIBImage)
{
	CheckPointer(m_pDevice, E_ABORT);

	UINT w = m_srcRectWidth;
	UINT h = m_srcRectHeight;
	if (m_srcAnamorphic) {
		w = MulDiv(h, m_srcAspectRatioX, m_srcAspectRatioY);
	}
	if (m_iRotation == 90 || m_iRotation == 270) {
		std::swap(w, h);
	}
	const CRect imageRect(0, 0, w, h);

	const UINT dib_bitdepth = 32;
	const UINT dib_pitch    = CalcDibRowPitch(w, dib_bitdepth);

	BITMAPINFOHEADER* pBIH = (BITMAPINFOHEADER*)pDIBImage;
	ZeroMemory(pBIH, sizeof(BITMAPINFOHEADER));
	pBIH->biSize      = sizeof(BITMAPINFOHEADER);
	pBIH->biWidth     = w;
	pBIH->biHeight    = -(LONG)h; // top-down RGB bitmap
	pBIH->biPlanes    = 1;
	pBIH->biBitCount  = dib_bitdepth;
	pBIH->biSizeImage = dib_pitch * h;

	HRESULT hr = S_OK;
	CComPtr<ID3D11Texture2D> pRGB32Texture2D;
	D3D11_TEXTURE2D_DESC texdesc = CreateTex2DDesc(DXGI_FORMAT_B8G8R8X8_UNORM, w, h, Tex2D_DefaultRTarget);

	hr = m_pDevice->CreateTexture2D(&texdesc, nullptr, &pRGB32Texture2D);
	if (FAILED(hr)) {
		return hr;
	}

	const bool bHdrPassthrough = (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && (SourceIsHDR() || m_bVPUseRTXVideoHDR));
	const bool bSavedHdrPassthrough = m_bHdrPassthrough;
	const bool bSavedHdrLocalToneMapping = m_bHdrLocalToneMapping;

	if (bHdrPassthrough) {
		m_pPSHDR10ToneMapping.Release();
		m_pHDR10ToneMappingConstants.Release();

		if (m_D3D11VP.IsReady()) {
			m_pPSCorrection.Release();

			auto resId = (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 || m_bVPUseRTXVideoHDR) ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
			SetShaderLuminanceParams();
		} else {
			m_bHdrPassthrough = false;
			m_bHdrLocalToneMapping = false;
			UpdateConvertColorShader();
		}
	}

	const auto backupVidRect = m_videoRect;
	const auto backupWndRect = m_windowRect;
	m_videoRect  = imageRect;
	m_windowRect = imageRect;
	UpdateTexures();
	UpdatePostScaleTexures();

	auto pSub11CallBack = m_pFilter->m_pSub11CallBack;
	m_pFilter->m_pSub11CallBack = nullptr;

	hr = Process(pRGB32Texture2D, m_srcRect, imageRect, false);

	m_pFilter->m_pSub11CallBack = pSub11CallBack;

	m_videoRect  = backupVidRect;
	m_windowRect = backupWndRect;
	UpdateTexures();
	UpdatePostScaleTexures();

	if (bHdrPassthrough) {
		if (m_D3D11VP.IsReady()) {
			m_pCorrectionConstants.Release();
			m_pPSCorrection.Release();

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, IDF_PS_11_CONVERT_HLG_TO_PQ));
			}
		} else {
			m_bHdrPassthrough = bSavedHdrPassthrough;
			m_bHdrLocalToneMapping = bSavedHdrLocalToneMapping;
			UpdateConvertColorShader();
		}

		if (m_bHdrPassthroughSupport && m_bHdrLocalToneMapping) {
			EXECUTE_ASSERT(S_OK == CreateHDR10ToneMappingShader());
			DLogIf(m_pPSHDR10ToneMapping, L"CDX11VideoProcessor::InitMediaType() m_pPSHDR10ToneMapping(type: '{}') created", m_iHdrLocalToneMappingType);
		}
	}

	if (FAILED(hr)) {
		return hr;
	}

	CComPtr<ID3D11Texture2D> pRGB32Texture2D_Shared;
	texdesc = CreateTex2DDesc(DXGI_FORMAT_B8G8R8X8_UNORM, w, h, Tex2D_StagingRead);

	hr = m_pDevice->CreateTexture2D(&texdesc, nullptr, &pRGB32Texture2D_Shared);
	if (FAILED(hr)) {
		return hr;
	}
	m_pDeviceContext->CopyResource(pRGB32Texture2D_Shared, pRGB32Texture2D);

	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (S_OK == m_pDeviceContext->Map(pRGB32Texture2D_Shared, 0, D3D11_MAP_READ, 0, &mr)) {
		CopyPlaneAsIs(h, (BYTE*)(pBIH + 1), dib_pitch, (BYTE*)mr.pData, mr.RowPitch);
		m_pDeviceContext->Unmap(pRGB32Texture2D_Shared, 0);
	} else {
		return E_FAIL;
	}

	return S_OK;
}

HRESULT CDX11VideoProcessor::GetDisplayedImage(BYTE **ppDib, unsigned* pSize)
{
	if (!m_pDXGISwapChain1 || !m_pDevice || !m_pDeviceContext) {
		return E_ABORT;
	}

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() failed with error {}", HR2Str(hr));
		return hr;
	}

	D3D11_TEXTURE2D_DESC desc;
	pBackBuffer->GetDesc(&desc);

	if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() backbuffer format not supported");
		return E_FAIL;
	}

	D3D11_TEXTURE2D_DESC desc2 = CreateTex2DDesc(desc.Format, desc.Width, desc.Height, Tex2D_StagingRead);
	CComPtr<ID3D11Texture2D> pTexture2DShared;
	hr = m_pDevice->CreateTexture2D(&desc2, nullptr, &pTexture2DShared);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_pDeviceContext->CopyResource(pTexture2DShared, pBackBuffer);

	UINT dib_bitdepth;
	CopyFrameDataFn pConvertToDibFunc;
	if (desc2.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
		if (m_bAllowDeepColorBitmaps) {
			dib_bitdepth = 48;
			pConvertToDibFunc = ConvertR10G10B10A2toBGR48;
		} else {
			dib_bitdepth = 32;
			pConvertToDibFunc = ConvertR10G10B10A2toBGR32;
		}
	} else {
		dib_bitdepth = 32;
		pConvertToDibFunc = CopyPlaneAsIs;
	}
	const UINT dib_pitch    = CalcDibRowPitch(desc.Width, dib_bitdepth);
	const UINT dib_size     = dib_pitch * desc.Height;

	*pSize = sizeof(BITMAPINFOHEADER) + dib_size;
	BYTE* p = (BYTE*)LocalAlloc(LMEM_FIXED, *pSize); // only this allocator can be used
	if (!p) {
		return E_OUTOFMEMORY;
	}

	BITMAPINFOHEADER* pBIH = (BITMAPINFOHEADER*)p;
	ZeroMemory(pBIH, sizeof(BITMAPINFOHEADER));
	pBIH->biSize      = sizeof(BITMAPINFOHEADER);
	pBIH->biWidth     = desc.Width;
	pBIH->biHeight    = -(LONG)desc.Height; // top-down RGB bitmap
	pBIH->biBitCount  = dib_bitdepth;
	pBIH->biPlanes    = 1;
	pBIH->biSizeImage = dib_size;

	D3D11_MAPPED_SUBRESOURCE mappedResource = {};
	hr = m_pDeviceContext->Map(pTexture2DShared, 0, D3D11_MAP_READ, 0, &mappedResource);
	if (SUCCEEDED(hr)) {
		pConvertToDibFunc(desc.Height, (BYTE*)(pBIH + 1), dib_pitch, (BYTE*)mappedResource.pData, mappedResource.RowPitch);
		m_pDeviceContext->Unmap(pTexture2DShared, 0);
		*ppDib = p;
	} else {
		LocalFree(p);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::GetVPInfo(std::wstring& str)
{
	str = L"DirectX 11";
	str += std::format(L"\nGraphics adapter: {}", m_strAdapterDescription);
	str.append(L"\nVideoProcessor  : ");
	if (m_D3D11VP.IsReady()) {
		D3D11_VIDEO_PROCESSOR_CAPS caps;
		UINT rateConvIndex;
		D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rateConvCaps;
		m_D3D11VP.GetVPParams(caps, rateConvIndex, rateConvCaps);

		str += std::format(L"D3D11, RateConversion_{}", rateConvIndex);

		str.append(L"\nDeinterlaceTech.:");
		if (rateConvCaps.ProcessorCaps) {
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND)               str.append(L" Blend,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB)                 str.append(L" Bob,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE)            str.append(L" Adaptive,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_MOTION_COMPENSATION) str.append(L" Motion Compensation,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_INVERSE_TELECINE)                str.append(L" Inverse Telecine,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_FRAME_RATE_CONVERSION)           str.append(L" Frame Rate Conversion");
		} else {
			str.append(L" none");
		}
		str_trim_end(str, ',');
		str += std::format(L"\nReference Frames: Past {}, Future {}", rateConvCaps.PastFrames, rateConvCaps.FutureFrames);
	} else {
		str.append(L"Shaders");
	}

	str.append(m_strStatsDispInfo);

	if (m_pPostScaleShaders.size()) {
		str.append(L"\n\nPost scale pixel shaders:");
		for (const auto& pshader : m_pPostScaleShaders) {
			str += std::format(L"\n  {}", pshader.name);
		}
	}

#ifdef _DEBUG
	str.append(L"\n\nDEBUG info:");
	str += std::format(L"\nSource tex size: {}x{}", m_srcWidth, m_srcHeight);
	str += std::format(L"\nSource rect    : {},{},{},{} - {}x{}", m_srcRect.left, m_srcRect.top, m_srcRect.right, m_srcRect.bottom, m_srcRect.Width(), m_srcRect.Height());
	str += std::format(L"\nVideo rect     : {},{},{},{} - {}x{}", m_videoRect.left, m_videoRect.top, m_videoRect.right, m_videoRect.bottom, m_videoRect.Width(), m_videoRect.Height());
	str += std::format(L"\nWindow rect    : {},{},{},{} - {}x{}", m_windowRect.left, m_windowRect.top, m_windowRect.right, m_windowRect.bottom, m_windowRect.Width(), m_windowRect.Height());

	if (m_pDevice) {
		std::vector<std::pair<const DXGI_FORMAT, UINT>> formatsYUV = {
			{ DXGI_FORMAT_NV12,               0 },
			{ DXGI_FORMAT_P010,               0 },
			{ DXGI_FORMAT_P016,               0 },
			{ DXGI_FORMAT_YUY2,               0 },
			{ DXGI_FORMAT_Y210,               0 },
			{ DXGI_FORMAT_Y216,               0 },
			{ DXGI_FORMAT_AYUV,               0 },
			{ DXGI_FORMAT_Y410,               0 },
			{ DXGI_FORMAT_Y416,               0 },
		};
		std::vector<std::pair<const DXGI_FORMAT, UINT>> formatsRGB = {
			{ DXGI_FORMAT_B8G8R8X8_UNORM,     0 },
			{ DXGI_FORMAT_B8G8R8A8_UNORM,     0 },
			{ DXGI_FORMAT_R10G10B10A2_UNORM,  0 },
			{ DXGI_FORMAT_R16G16B16A16_UNORM, 0 },
		};
		for (auto& [format, formatSupport] : formatsYUV) {
			m_pDevice->CheckFormatSupport(format, &formatSupport);
		}
		for (auto& [format, formatSupport] : formatsRGB) {
			m_pDevice->CheckFormatSupport(format, &formatSupport);
		}

		int count = 0;
		str += L"\nD3D11 VP input formats  :";
		for (const auto& [format, formatSupport] : formatsYUV) {
			if (formatSupport & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
				count++;
			}
		}
		if (count) {
			str += L"\n ";
		}
		for (const auto& [format, formatSupport] : formatsRGB) {
			if (formatSupport & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
			}
		}

		count = 0;
		str += L"\nShader Texture2D formats:";
		for (const auto& [format, formatSupport] : formatsYUV) {
			if (formatSupport & (D3D11_FORMAT_SUPPORT_TEXTURE2D|D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
				count++;
			}
		}
		if (count) {
			str += L"\n ";
		}
		for (const auto& [format, formatSupport] : formatsRGB) {
			if (formatSupport & (D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
			}
		}
	}
#endif

	return S_OK;
}

void CDX11VideoProcessor::Configure(const Settings_t& config)
{
	bool changeWindow            = false;
	bool changeDevice            = false;
	bool changeVP                = false;
	bool changeHDR               = false;
	bool changeTextures          = false;
	bool changeConvertShader     = false;
	bool changeBitmapShader      = false;
	bool changeUpscalingShader   = false;
	bool changeDowndcalingShader = false;
	bool changeNumTextures       = false;
	bool changeResizeStats       = false;
	bool changeSuperRes          = false;
	bool changeMaxineVSR         = false;
	bool changeMaxineTextures    = false;
	bool changeFrameInterpolation = false;
	bool changeRTXVideoHDR       = false;
	bool changeLuminanceParams   = false;

	// settings that do not require preparation
	m_bShowStats           = config.bShowStats;
	m_bDeintDouble         = config.bDeintDouble;
	m_bInterpolateAt50pct  = config.bInterpolateAt50pct;
	m_bVBlankBeforePresent = config.bVBlankBeforePresent;
	m_bAdjustPresentTime   = config.bAdjustPresentTime;
	m_bDeintBlend          = config.bDeintBlend;

	// checking what needs to be changed
	if (!config.bRifeOutputSharpen || config.iRifeMode == RIFE_MODE_Disabled) {
		m_TexRifeSharpenInput.Release();
	}

	if (config.iResizeStats != m_iResizeStats) {
		m_iResizeStats = config.iResizeStats;
		changeResizeStats = true;
	}

	if (config.iTexFormat != m_iTexFormat) {
		m_iTexFormat = config.iTexFormat;
		changeTextures = true;
	}

	if (m_srcParams.cformat == CF_NV12) {
		changeVP = config.VPFmts.bNV12 != m_VPFormats.bNV12;
	}
	else if (m_srcParams.cformat == CF_P010 || m_srcParams.cformat == CF_P016) {
		changeVP = config.VPFmts.bP01x != m_VPFormats.bP01x;
	}
	else if (m_srcParams.cformat == CF_YUY2) {
		changeVP = config.VPFmts.bYUY2 != m_VPFormats.bYUY2;
	}
	else {
		changeVP = config.VPFmts.bOther != m_VPFormats.bOther;
	}
	m_VPFormats = config.VPFmts;

	if (config.iVPDeinterlacing != m_iVPDeinterlacing) {
		m_iVPDeinterlacing = config.iVPDeinterlacing;
		if (m_bInterlaced) {
			changeVP = true;
		}
	}

	if (config.bVPScaling != m_bVPScaling) {
		m_bVPScaling = config.bVPScaling;
		changeTextures = true;
		changeVP = true; // temporary solution
	}

	if (config.iChromaScaling != m_iChromaScaling) {
		m_iChromaScaling = config.iChromaScaling;
		changeConvertShader = m_PSConvColorData.bEnable && (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422);
	}

	if (config.iHdrOsdBrightness != m_iHdrOsdBrightness) {
		m_iHdrOsdBrightness = config.iHdrOsdBrightness;
		changeBitmapShader = true;
	}

	if (config.iUpscaling != m_iUpscaling) {
		m_iUpscaling = config.iUpscaling;
		changeUpscalingShader = true;
	}
	if (config.iDownscaling != m_iDownscaling) {
		m_iDownscaling = config.iDownscaling;
		changeDowndcalingShader = true;
	}

	if (config.bUseDither != m_bUseDither) {
		m_bUseDither = config.bUseDither;
		changeNumTextures = m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM;
	}

	if (config.iSwapEffect != m_iSwapEffect) {
		m_iSwapEffect = config.iSwapEffect;
		changeWindow = !m_pFilter->m_bExclusiveScreen;
	}

	if (config.bHdrPreferDoVi != m_bHdrPreferDoVi) {
		if (m_Dovi.bValid && !config.bHdrPreferDoVi && SourceIsHDR10orHLG()) {
			m_Dovi = {};
			m_DoviExtensionMetadata = {};
			changeVP = true;
		}
		m_bHdrPreferDoVi = config.bHdrPreferDoVi;
	}

	if (config.bHdrPassthrough != m_bHdrPassthrough) {
		m_bHdrPassthrough = config.bHdrPassthrough;
		changeHDR = true;
	}

	if (config.bHdrLocalToneMapping != m_bHdrLocalToneMapping ||
			config.iHdrLocalToneMappingType != m_iHdrLocalToneMappingType ||
			config.bHdrLocalMeasurePeak != m_bHdrLocalMeasurePeak ||
			config.iHdrDoviToneMappingType != m_iHdrDoviToneMappingType) {
		m_bHdrLocalToneMapping = config.bHdrLocalToneMapping;
		m_iHdrLocalToneMappingType = config.iHdrLocalToneMappingType;
		m_bHdrLocalMeasurePeak = config.bHdrLocalMeasurePeak;
		m_iHdrDoviToneMappingType = config.iHdrDoviToneMappingType;
		changeHDR = true;
	}

	if (config.iHdrDisplayMaxNits != m_iHdrDisplayMaxNits) {
		m_iHdrDisplayMaxNits = config.iHdrDisplayMaxNits;
		//changeHDR = true;
	}

	if (config.iHdrToggleDisplay != m_iHdrToggleDisplay) {
		if (config.iHdrToggleDisplay == HDRTD_Disabled || m_iHdrToggleDisplay == HDRTD_Disabled) {
			changeHDR = true;
		}
		m_iHdrToggleDisplay = config.iHdrToggleDisplay;
	}

	if ((config.iSdrToneMappingType != SDRTM_Fixed) != m_bSdrToneMapping) {
		m_bSdrToneMapping = config.iSdrToneMappingType != SDRTM_Fixed;
		changeHDR = true; // the conversion shader carries the curve
	}
	if ((config.iSdrToneMappingType == SDRTM_Measured) != m_bSdrMeasurePeak) {
		m_bSdrMeasurePeak = config.iSdrToneMappingType == SDRTM_Measured;
		changeHDR = true; // picks the measuring variant of the conversion shader, or not
	}
	// read every frame by the measurement, so nothing needs rebuilding
	m_iSdrPeakWindowMs = config.iSdrPeakWindowMs;
	m_iSdrPeakFloorNits = config.iSdrPeakFloorNits;
	m_bSdrPeakSceneCuts = config.bSdrPeakSceneCuts;

	if (config.bConvertToSdr != m_bConvertToSdr) {
		m_bConvertToSdr = config.bConvertToSdr;
		if (SourceIsHDR()) {
			if (m_D3D11VP.IsReady()) {
				changeNumTextures = true;
				changeVP = true; // temporary solution
			} else {
				changeConvertShader = true;
			}
		}
	}

	if (config.iVPSuperRes != m_iVPSuperRes) {
		m_iVPSuperRes = config.iVPSuperRes;
		changeSuperRes = true;
		changeTextures = true;
	}

	if (config.iMaxineOperation != m_iMaxineOperation
			|| config.iMaxineSourceMode != m_iMaxineSourceMode
			|| config.iMaxineQuality != m_iMaxineQuality
			|| config.iMaxineScale != m_iMaxineScale
			|| config.iMaxineOversample != m_iMaxineOversample
			|| config.iMaxineSourceLimit != m_iMaxineSourceLimit
			|| config.iMaxineDenoise != m_iMaxineDenoise
			|| config.iMaxineDeblur != m_iMaxineDeblur
			|| config.iMaxinePipeline != m_iMaxinePipeline
			|| config.iMaxineGPU != m_iMaxineGPU
			|| config.iMaxineAutoBitrate != m_iMaxineAutoBitrate) {
		m_iMaxineOperation = config.iMaxineOperation;
		m_iMaxineSourceMode = config.iMaxineSourceMode;
		m_iMaxineQuality = config.iMaxineQuality;
		m_iMaxineScale = config.iMaxineScale;
		m_iMaxineOversample = config.iMaxineOversample;
		m_iMaxineSourceLimit = config.iMaxineSourceLimit;
		m_iMaxineDenoise = config.iMaxineDenoise;
		m_iMaxineDeblur = config.iMaxineDeblur;
		m_iMaxinePipeline = config.iMaxinePipeline;
		m_iMaxineGPU = config.iMaxineGPU;
		m_iMaxineAutoBitrate = config.iMaxineAutoBitrate;
		changeMaxineVSR = true;
		changeMaxineTextures = true;
	}

	if (m_iMaxineStrength != 100) {
		m_iMaxineStrength = 100;
		// Strength is a dynamic effect parameter; no source/presenter reset or
		// texture resize is required. Invalidate only optional prepared pixels.
		m_RifePreparedMaxineKey.Clear();
	}
	if (config.iMaxineAmount != m_iMaxineAmount || config.iMaxineBlend != m_iMaxineBlend) {
		const bool wasBypassed = m_iMaxineAmount == 0;
		m_iMaxineAmount = std::clamp(config.iMaxineAmount, 0, 100);
		m_iMaxineBlend = config.iMaxineBlend;
		changeMaxineTextures |= wasBypassed != (m_iMaxineAmount == 0);
		m_RifePreparedMaxineKey.Clear();
		m_bMaxineAmountPending = false;
		m_bMaxineAmountBaselineOriented = false;
		m_MaxineAmountExpectedTexture = nullptr;
		m_MaxineAmountSource.Release();
		if (m_iMaxineAmount == 100) {
			m_TexMaxineAmountEnhanced.Release();
			m_TexMaxineAmountBaseline.Release();
			m_TexMaxineAmountVPBaseline.Release();
		}
	}

	if (config.iFrameInterpolationMode != m_iFrameInterpolationMode
			|| config.iFrameInterpolationSourceLimit != m_iFrameInterpolationSourceLimit
			|| config.iFrameInterpolationMaxOutput != m_iFrameInterpolationMaxOutput
			|| config.iFrameInterpolationGPU != m_iFrameInterpolationGPU
			|| config.bFrameInterpolationFallback != m_bFrameInterpolationFallback) {
		m_iFrameInterpolationMode = config.iFrameInterpolationMode;
		m_iFrameInterpolationSourceLimit = config.iFrameInterpolationSourceLimit;
		m_iFrameInterpolationMaxOutput = config.iFrameInterpolationMaxOutput;
		m_iFrameInterpolationGPU = config.iFrameInterpolationGPU;
		m_bFrameInterpolationFallback = config.bFrameInterpolationFallback;
		changeFrameInterpolation = true;
	}

	if (config.bVPRTXVideoHDR != m_bVPRTXVideoHDR) {
		m_bVPRTXVideoHDR = config.bVPRTXVideoHDR;
		changeRTXVideoHDR = true;
	}

	if (config.iSDRDisplayNits != m_iSDRDisplayNits) {
		m_iSDRDisplayNits = config.iSDRDisplayNits;
		if (SourceIsHDR()) {
			changeLuminanceParams = true;
		}
	}

	// Strength changes are per-frame constants. Only enabling or disabling the
	// step changes the post-scale chain, its texture format and dithering.
	const bool changeSdrEnhance = (config.iSdrEnhanceMode == SDR_ENHANCE_Off) != (m_iSdrEnhanceMode == SDR_ENHANCE_Off);
	m_iSdrEnhanceMode = config.iSdrEnhanceMode;
	m_iSdrEnhanceContrast = config.iSdrEnhanceContrast;
	m_iSdrEnhancePivot = config.iSdrEnhancePivot;
	m_iSdrEnhanceVibrance = config.iSdrEnhanceVibrance;
	m_iSdrEnhanceSkinProtection = config.iSdrEnhanceSkinProtection;

	if (!m_pFilter->GetActive()) {
		return;
	}

	// apply new settings

	if (changeWindow) {
		ReleaseSwapChain();
		EXECUTE_ASSERT(S_OK == m_pFilter->Init(true));

		if (changeHDR && (SourceIsHDR10orHLG() || m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR) || m_iHdrToggleDisplay) {
			m_srcVideoTransferFunction = 0;
			InitMediaType(&m_pFilter->m_inputMT);
		}
		return;
	}

	if (changeHDR) {
		if (SourceIsHDR10orHLG() || m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR || m_iHdrToggleDisplay) {
			if (m_iSwapEffect == SWAPEFFECT_Discard) {
				ReleaseSwapChain();
				m_pFilter->Init(true);
			}

			m_srcVideoTransferFunction = 0;
			InitMediaType(&m_pFilter->m_inputMT);

			return;
		}
	}

	if (m_Dovi.bValid) {
		changeVP = false;
	}
	if (changeVP) {
		InitMediaType(&m_pFilter->m_inputMT);
		if (m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR) {
			InitSwapChain(false);
		}

		return; // need some test
	}

	if (changeRTXVideoHDR) {
		InitMediaType(&m_pFilter->m_inputMT);

		return;
	}

	// changes that do not require a global rebuild of the video processor

	if (changeTextures) {
		UpdateTexParams(m_srcParams.CDepth);
		if (m_D3D11VP.IsReady()) {
			// update m_D3D11OutputFmt
			EXECUTE_ASSERT(S_OK == InitializeD3D11VP(m_srcParams, m_srcWidth, m_srcHeight, &m_pFilter->m_inputMT));
		}
		UpdateTexures();
		UpdatePostScaleTexures();
	} else if (changeMaxineTextures) {
		// Maxine changes only enhancement/resize resources. Reinitializing the
		// source VP here discards its current input and deinterlacing history;
		// a paused redraw cannot replace that input until another sample arrives.
		UpdateTexures();
	}

	if (changeConvertShader) {
		UpdateConvertColorShader();
	}

	if (changeBitmapShader) {
		UpdateBitmapShader();
	}

	if (changeUpscalingShader) {
		UpdateUpscalingShaders();
	}
	if (changeDowndcalingShader) {
		UpdateDownscalingShaders();
	}

	if (changeLuminanceParams) {
		SetShaderLuminanceParams();
	}

	if (changeSdrEnhance) {
		UpdateSdrEnhanceShader();
		changeNumTextures = true;
	}

	if (changeNumTextures) {
		UpdatePostScaleTexures();
	}

	if (changeResizeStats) {
		UpdateStatsByWindow();
		UpdateStatsByDisplay();
	}

	if (changeFrameInterpolation) {
		ResetFrameInterpolation();
	}

	if (changeSuperRes || changeMaxineVSR) {
		// Keep RTX VSR configured, but suppress it while Maxine is selected.
		auto superRes = (m_bVPScaling && m_iMaxineOperation == MAXINE_OPERATION_Disabled)
			? m_iVPSuperRes : SUPERRES_Disable;
		m_bVPUseSuperRes = (m_D3D11VP.SetSuperRes(superRes) == S_OK);
	}

	UpdateStatsStatic();
}

void CDX11VideoProcessor::SetRotation(int value)
{
	m_iRotation = value;
	if (m_D3D11VP.IsReady()) {
		m_D3D11VP.SetRotation(static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(value / 90));
	}
}

void CDX11VideoProcessor::SetStereo3dTransform(int value)
{
	m_iStereo3dTransform = value;

	if (m_iStereo3dTransform == 1) {
		if (!m_pPSHalfOUtoInterlace) {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSHalfOUtoInterlace, IDF_PS_11_HALFOU_TO_INTERLACE));
		}
	}
	else {
		m_pPSHalfOUtoInterlace.Release();
	}
}

void CDX11VideoProcessor::Flush()
{
	ResetFrameInterpolation();

	if (m_D3D11VP.IsReady()) {
		m_D3D11VP.ResetFrameOrder();
	}

	m_rtStart = 0;

	m_DoviExtensionMetadata = {};
	m_lastDoViDynamicConstantsBuffer = {};
#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

void CDX11VideoProcessor::ClearPreScaleShaders()
{
	for (auto& pExtShader : m_pPreScaleShaders) {
		pExtShader.shader.Release();
	}
	m_pPreScaleShaders.clear();
	DLog(L"CDX11VideoProcessor::ClearPreScaleShaders().");
}


void CDX11VideoProcessor::ClearPostScaleShaders()
{
	for (auto& pExtShader : m_pPostScaleShaders) {
		pExtShader.shader.Release();
	}
	m_pPostScaleShaders.clear();
	//UpdateStatsPostProc();
	DLog(L"CDX11VideoProcessor::ClearPostScaleShaders().");
}

HRESULT CDX11VideoProcessor::AddPreScaleShader(const std::wstring& name, const std::string& srcCode)
{
#ifdef _DEBUG
	if (!m_pDevice) {
		return E_ABORT;
	}

	ID3DBlob* pShaderCode = nullptr;
	HRESULT hr = CompileShader(srcCode, nullptr, "ps_4_0", &pShaderCode);
	if (S_OK == hr) {
		m_pPreScaleShaders.emplace_back();
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPreScaleShaders.back().shader);
		if (S_OK == hr) {
			m_pPreScaleShaders.back().name = name;
			//UpdatePreScaleTexures(); //TODO
			DLog(L"CDX11VideoProcessor::AddPreScaleShader() : \"{}\" pixel shader added successfully.", name);
		}
		else {
			DLog(L"CDX11VideoProcessor::AddPreScaleShader() : create pixel shader \"{}\" FAILED!", name);
			m_pPreScaleShaders.pop_back();
		}
		pShaderCode->Release();
	}

	if (S_OK == hr && m_D3D11VP.IsReady() && m_bVPScaling) {
		return S_FALSE;
	}

	return hr;
#else
	return E_NOTIMPL;
#endif
}

HRESULT CDX11VideoProcessor::AddPostScaleShader(const std::wstring& name, const std::string& srcCode)
{
	if (!m_pDevice) {
		return E_ABORT;
	}

	ID3DBlob* pShaderCode = nullptr;
	HRESULT hr = CompileShader(srcCode, nullptr, "ps_4_0", &pShaderCode);
	if (S_OK == hr) {
		m_pPostScaleShaders.emplace_back();
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPostScaleShaders.back().shader);
		if (S_OK == hr) {
			m_pPostScaleShaders.back().name = name;
			UpdatePostScaleTexures();
			DLog(L"CDX11VideoProcessor::AddPostScaleShader() : \"{}\" pixel shader added successfully.", name);
		}
		else {
			DLog(L"CDX11VideoProcessor::AddPostScaleShader() : create pixel shader \"{}\" FAILED!", name);
			m_pPostScaleShaders.pop_back();
		}
		pShaderCode->Release();
	}

	return hr;
}

ISubPicAllocator* CDX11VideoProcessor::GetSubPicAllocator()
{
	if (!m_pSubPicAllocator && m_pDevice) {
		m_pSubPicAllocator = new CDX11SubPicAllocator(m_pDevice, { 1280, 720 });
	}
	return m_pSubPicAllocator;
}

void CDX11VideoProcessor::UpdateStatsPresent()
{
	DXGI_SWAP_CHAIN_DESC1 swapchain_desc;
	if (m_pDXGISwapChain1 && S_OK == m_pDXGISwapChain1->GetDesc1(&swapchain_desc)) {
		m_strStatsPresent.assign(L"\nPresentation  : ");
		switch (swapchain_desc.SwapEffect) {
		case DXGI_SWAP_EFFECT_DISCARD:
			m_strStatsPresent.append(L"Discard");
			break;
		case DXGI_SWAP_EFFECT_SEQUENTIAL:
			m_strStatsPresent.append(L"Sequential");
			break;
		case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
			m_strStatsPresent.append(L"Flip sequential");
			break;
		case DXGI_SWAP_EFFECT_FLIP_DISCARD:
			m_strStatsPresent.append(L"Flip discard");
			break;
		}
		m_strStatsPresent.append(L", ");
		m_strStatsPresent.append(DXGIFormatToString(swapchain_desc.Format));

		if ((m_bVBlankBeforePresent && m_pDXGIOutput) || m_bAdjustPresentTime) {
			m_strStatsPresent.append(L"\nFrame sync    :");
			if (m_bVBlankBeforePresent && m_pDXGIOutput) {
				m_strStatsPresent.append(L" wait VBlank");
			}
			if (m_bAdjustPresentTime) {
				if (m_strStatsPresent.back() != ':') {
					m_strStatsPresent += ',';
				}
				m_strStatsPresent.append(L" adjust present time");
			}
		}
	}
}

void CDX11VideoProcessor::UpdateStatsStatic()
{
	if (!m_bShowStats) {
		return;
	}

	if (m_srcParams.cformat) {
		m_strStatsHeader = std::format(L"MPC VR {}, Direct3D 11, Windows {}", _CRT_WIDE(VERSION_DISPLAY), GetWindowsVersion());

		UpdateStatsInputFmt();

		m_strStatsVProc.assign(L"\nVideoProcessor: ");
		if (m_D3D11VP.IsReady()) {
			m_strStatsVProc += std::format(L"D3D11 VP, output to {}", DXGIFormatToString(m_D3D11OutputFmt));
		} else {
			m_strStatsVProc.append(L"Shaders");
			if (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422) {
				m_strStatsVProc.append(L", Chroma scaling: ");
				switch (m_iChromaScaling) {
				case CHROMA_Nearest:
					m_strStatsVProc.append(L"Nearest-neighbor");
					break;
				case CHROMA_Bilinear:
					m_strStatsVProc.append(L"Bilinear");
					break;
				case CHROMA_CatmullRom:
					m_strStatsVProc.append(L"Catmull-Rom");
					break;
				}
			}
		}
		m_strStatsVProc += std::format(L"\nInternalFormat: {}", DXGIFormatToString(m_InternalTexFmt));

		if (SourceIsHDR() || m_bVPUseRTXVideoHDR) {
			m_strStatsHDR.assign(L"\nHDR processing: ");
			if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
				if (m_bHdrPassthrough || m_bVPUseRTXVideoHDR) {
					m_strStatsHDR.append(L"Passthrough");
				} else if (m_bHdrLocalToneMapping) {
					m_strStatsHDR.append(L"Local tone mapping:");
					switch (HdrLocalToneMappingType()) {
						case 1:
							m_strStatsHDR.append(L" ACES");
							break;
						case 2:
							m_strStatsHDR.append(L" Reinhard");
							break;
						case 3:
							m_strStatsHDR.append(L" Habel");
							break;
						case 4:
							m_strStatsHDR.append(L" Mobius");
							break;
						case 5:
							m_strStatsHDR.append(L" BT2390");
							break;
						case 6:
							m_strStatsHDR.append(L" ST 2094-10");
							break;
						case 7:
							m_strStatsHDR.append(L" Spline");
							break;
						default:
							break;
					}
					if (m_bHdrLocalMeasureActive) {
						m_strStatsHDR.append(L", measured");
					}
					m_strStatsHDR.append(std::format(L"\n Display Max Nits: {} nits", m_iHdrDisplayMaxNits));
				}
				if (m_bVPUseRTXVideoHDR) {
					m_strStatsHDR.append(L", RTX Video HDR*");
				}
				if (m_bHdrLocalToneMapping && m_DoviExtensionMetadata.L1.present) {
					m_strStatsHDR += std::format(L", {} nits", m_DoviExtensionMetadata.L1.max_pq);
#ifndef NDEBUG
					if (m_DoviExtensionMetadata.L1.present || m_DoviExtensionMetadata.L2.present) {
						m_strStatsHDR.append(L"\n Dolby Vision metadata:");

						if (m_DoviExtensionMetadata.L1.present) {
							m_strStatsHDR.append(std::format(L"\n  L1: min/max/avg pq : {}/{}/{}",
															 m_DoviExtensionMetadata.L1.min_pq,
															 m_DoviExtensionMetadata.L1.max_pq,
															 m_DoviExtensionMetadata.L1.avg_pq));
						}

						if (m_DoviExtensionMetadata.L2.present) {
							m_strStatsHDR.append(
								std::format(L"\n  L2: trim_slope: {:.2f}\n      trim_offset: {:.2f}\n      trim_power: {:.2f}\n      trim_saturation_gain: {:.2f}\n      trim_chroma_weight: {:.2f}",
											m_DoviExtensionMetadata.L2.trim_slope,
											m_DoviExtensionMetadata.L2.trim_offset,
											m_DoviExtensionMetadata.L2.trim_power,
											m_DoviExtensionMetadata.L2.trim_saturation_gain,
											m_DoviExtensionMetadata.L2.trim_chroma_weight));
						}
					}
#endif
				} else if (m_lastHdr10.bValid) {
					if (m_bHdrLocalToneMapping) {
						m_strStatsHDR += std::format(L"\n HDR10 metadata  : Max Luminance: {}", m_lastHdr10.hdr10.MaxMasteringLuminance);
						if (m_lastHdr10.hdr10.MaxContentLightLevel) {
							m_strStatsHDR += std::format(L", MaxCLL: {}", m_lastHdr10.hdr10.MaxContentLightLevel);
						}
						m_strStatsHDR += L" nits";
					} else {
						m_strStatsHDR += std::format(L", {} nits", m_lastHdr10.hdr10.MaxMasteringLuminance);
					}
				}
			} else if (m_bConvertToSdr) {
				m_strStatsHDR.append(L"Convert to SDR");
#ifndef NDEBUG
				if (m_DoviExtensionMetadata.L2.present) {
					m_strStatsHDR.append(L"\n Dolby Vision metadata:");
					m_strStatsHDR.append(
						std::format(L"\n  L2: trim_slope: {:.2f}\n      trim_offset: {:.2f}\n      trim_power: {:.2f}\n      trim_saturation_gain: {:.2f}\n      trim_chroma_weight: {:.2f}",
									m_DoviExtensionMetadata.L2.trim_slope,
									m_DoviExtensionMetadata.L2.trim_offset,
									m_DoviExtensionMetadata.L2.trim_power,
									m_DoviExtensionMetadata.L2.trim_saturation_gain,
									m_DoviExtensionMetadata.L2.trim_chroma_weight));
				}
#endif
			} else {
				m_strStatsHDR.append(L"Not used");
			}
		} else {
			m_strStatsHDR.clear();
		}

		UpdateStatsPresent();
	}
	else {
		m_strStatsHeader = L"Error";
		m_strStatsVProc.clear();
		m_strStatsInputFmt.clear();
		//m_strStatsPostProc.clear();
		m_strStatsHDR.clear();
		m_strStatsPresent.clear();
	}
}

/*
void CDX11VideoProcessor::UpdateStatsPostProc()
{
	if (m_strCorrection || m_pPostScaleShaders.size() || m_bFinalPass) {
		m_strStatsPostProc.assign(L"\nPostProcessing:");
		if (m_strCorrection) {
			m_strStatsPostProc += std::format(L" {},", m_strCorrection);
		}
		if (m_pPostScaleShaders.size()) {
			m_strStatsPostProc += std::format(L" shaders[{}],", m_pPostScaleShaders.size());
		}
		if (m_bFinalPass) {
			m_strStatsPostProc.append(L" dither");
		}
		str_trim_end(m_strStatsPostProc, ',');
	}
	else {
		m_strStatsPostProc.clear();
	}
}
*/

HRESULT CDX11VideoProcessor::DrawStats(ID3D11Texture2D* pRenderTarget)
{
	if (m_windowRect.IsRectEmpty()) {
		return E_ABORT;
	}

	std::wstring str;
	str.reserve(900);
	str.assign(m_strStatsHeader);
	str.append(m_strStatsDispInfo);
	str += std::format(L"\nGraph. Adapter: {}", m_strAdapterDescription);

	wchar_t frametype = (m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE) ? 'i' : 'p';
	str += std::format(
		L"\nFrame rate    : {:7.3f}{},{:7.3f}",
		m_pFilter->m_FrameStats.GetAverageFps(),
		frametype,
		m_pFilter->m_DrawStats.GetAverageFps()
	);

	str.append(m_strStatsInputFmt);
	if (m_Dovi.bValid && m_Dovi.bHasMMR) {
		str.append(L", MMR");
	}
	str.append(m_strStatsVProc);

	const UINT dstW = m_videoRect.Width();
	const UINT dstH = m_videoRect.Height();
	if (m_iRotation) {
		str += std::format(L"\nScaling       : {}x{} r{}\u00B0> {}x{}", m_srcRectWidth, m_srcRectHeight, m_iRotation, dstW, dstH);
	} else {
		str += std::format(L"\nScaling       : {}x{} -> {}x{}", m_srcRectWidth, m_srcRectHeight, dstW, dstH);
	}
	if (m_srcRectWidth != dstW || m_srcRectHeight != dstH) {
		if (m_bMaxineVSRUsed) {
			str.append(L" NVIDIA Maxine VSR");
		}
		else if (m_bRifeUpscaleUsed) {
			str.append(L" D3D11 (RTX VSR requested)");
		}
		else if (m_D3D11VP.IsReady() && m_bVPScaling && !m_bVPScalingUseShaders) {
			str.append(L" D3D11");
			if (m_bVPUseSuperRes && m_srcRectWidth < dstW && m_srcRectHeight < dstH) {
				str.append(m_VendorId == PCIV_NVIDIA
					? L" (RTX VSR requested)" : L" (SuperResolution requested)");
			}
		}
		else {
			str += L' ';
			if (m_strShaderX) {
				str.append(m_strShaderX);
				if (m_strShaderY && m_strShaderY != m_strShaderX) {
					str += L'/';
					str.append(m_strShaderY);
				}
			}
			else if (m_strShaderY) {
				str.append(m_strShaderY);
			}
		}
	}
	if (!m_strRifeUpscaleStatus.empty()) {
		str += L"\nRTX VSR       : " + m_strRifeUpscaleStatus;
	}
	if (m_bMaxineVSRUsed) {
		const bool ranVSR = m_iMaxineResolvedMode >= 0;
		const bool ranDenoise = m_strMaxinePipeline.find(L"Denoise") != std::wstring::npos;
		const bool ranDeblur = m_strMaxinePipeline.find(L"Deblur") != std::wstring::npos;
		const double vsrMs = ranVSR ? m_MaxineVSR.GetLastProcessTimeMs() : 0.0;
		const double denoiseMs = ranDenoise ? m_MaxineDenoise.GetLastProcessTimeMs() : 0.0;
		const double deblurMs = ranDeblur ? m_MaxineDeblur.GetLastProcessTimeMs() : 0.0;
		const double totalMs = vsrMs + denoiseMs + deblurMs;
		const std::wstring gpuLabel = m_iMaxineGPU == MAXINE_GPU_Auto
			? std::wstring(L"Auto")
			: std::to_wstring(m_iMaxineGPU);
		str += std::format(L"\nMaxine       : {}, {}x{} -> {}x{}",
			MaxineOperationToString(m_iMaxineOperation),
			m_MaxineVSRInputSize.cx, m_MaxineVSRInputSize.cy, m_MaxineVSRSize.cx, m_MaxineVSRSize.cy);
		if (ranVSR) {
			str += std::format(L", {}", MaxineModeToString(m_iMaxineResolvedMode));
		}
		if ((m_iMaxineOperation == MAXINE_OPERATION_Upscale && m_iMaxineSourceMode != MAXINE_SOURCE_Bicubic)
				|| m_iMaxineOperation == MAXINE_OPERATION_Deblur) {
			str += std::format(L", AI amount {}%{}", m_iMaxineAmount,
				m_iMaxineAmount < 100 ? (m_bMaxineNativeStrengthUsed ? L" (SDK)" : L" (shader)") : L"");
		}
		if (m_pFilter->m_Sets.bDetailedStats) {
			str += std::format(L"\nMaxine pipe  : {} ({:.2f} ms total, VSR {:.2f}, DN {:.2f}, DB {:.2f})",
				m_strMaxinePipeline, totalMs, vsrMs, denoiseMs, deblurMs);
			const auto& timingEffect = ranVSR ? m_MaxineVSR : ranDenoise ? m_MaxineDenoise : m_MaxineDeblur;
			str += std::format(L"\nMaxine GPU   : {}", timingEffect.GetGpuTimingDiagnostics());
			str += std::format(L"\nMaxine sync  : {}, {}",
				MaxinePlaybackInputWait ? L"every frame" : L"paused only",
				timingEffect.GetGraphicsInputWaitDiagnostics());
			str += std::format(L"\nMaxine config: quality {}, denoise {}, deblur {}, GPU {}",
				m_iMaxineResolvedMode == MaxineStreamingMedium ? L"Streaming Medium"
				: m_iMaxineResolvedMode == MaxineStreamingUltra ? L"Streaming Ultra"
				: MaxineQualityToString(m_iMaxineQuality), MaxineFilterToString(m_iMaxineDenoise),
				MaxineFilterToString(m_iMaxineDeblur), gpuLabel);
			if (m_iMaxineScale == MAXINE_SCALE_MatchOutput) {
				str += std::format(L", output oversampling {}", MaxineOversampleToString(m_iMaxineOversample));
				if (m_bMaxineOversampleGuarded) {
					str.append(L" (suppressed for High-Bitrate Ultra on 8 GB Turing)");
				}
				if (m_bMaxineOversampleClamped) {
					str.append(L" (clamped to 4x source limit)");
				}
			}
			if (const DWORD sourceBitRate = GetSourceBitRate()) {
				str += std::format(L", source {:.1f} Mbps", sourceBitRate / 1000000.0);
			} else if (m_iMaxineSourceMode == MAXINE_SOURCE_Auto) {
				str.append(L", source bitrate unknown");
			}
			if (!m_strMaxineRuntimeInfo.empty()) {
				str += std::format(L"\nMaxine runtime: {}", m_strMaxineRuntimeInfo);
			}
		} else {
			if (ranDenoise || ranDeblur) {
				str += std::format(L"\nMaxine filters: denoise {}, deblur {}",
					MaxineFilterToString(m_iMaxineDenoise), MaxineFilterToString(m_iMaxineDeblur));
			}
			if (m_iMaxineOversample != MAXINE_OVERSAMPLE_Off && m_iMaxineScale == MAXINE_SCALE_MatchOutput) {
				str += std::format(L"\nMaxine sample : {}{}{}", MaxineOversampleToString(m_iMaxineOversample),
					m_bMaxineOversampleGuarded ? L" (suppressed for High-Bitrate Ultra on 8 GB Turing)" : L"",
					m_bMaxineOversampleClamped ? L" (clamped to 4x source limit)" : L"");
			}
		}
	}
	else if (m_iMaxineOperation != MAXINE_OPERATION_Disabled) {
		str += std::format(L"\nMaxine       : not used ({})", m_strMaxineVSRStatus);
	}
	if (m_iSdrEnhanceMode != SDR_ENHANCE_Off) {
		if (SdrEnhanceActive()) {
			str += std::format(L"\nSDR enhance  : {}, contrast {}%, vibrance {}%, {}x{} {}",
				m_iSdrEnhanceMode == SDR_ENHANCE_Split ? L"A/B split" : L"on",
				m_iSdrEnhanceContrast, m_iSdrEnhanceVibrance, m_SdrEnhanceSize.cx, m_SdrEnhanceSize.cy,
				m_bSdrEnhanceBeforeInterpolation ? L"before interpolation" : L"per frame");
			if (m_SdrEnhanceTimer.HasSample()) {
				str += std::format(L", GPU {:.3f} ms", m_SdrEnhanceTimer.AverageMs());
			}
		} else {
			str += L"\nSDR enhance  : inactive (HDR source or RTX Video HDR)";
		}
	}

	if (m_iFrameInterpolationMode != FRUC_MODE_Disabled) {
		str += std::format(L"\nFrame interp : {}", m_strFrameInterpolationStatus);
		const auto& runtimeInfo = m_FrameInterpolation.GetRuntimeInfo();
		if (!runtimeInfo.empty()) {
			str += std::format(L"\nFRUC runtime : {}", runtimeInfo);
		}
	}
	if (m_pFilter->m_Sets.iRifeMode != RIFE_MODE_Disabled && m_pFilter->m_RifePipeline) {
		if (m_bRifeOutputSharpenApplied) {
			str += L"\nRIFE sharpen : Light (after resize)";
		}
		const bool detailed = m_pFilter->m_Sets.bDetailedStats;
		const auto rifeDiagnostics = m_pFilter->m_RifePipeline->GetDiagnostics(detailed);
		if (!rifeDiagnostics.empty()) {
			str += std::format(L"\n{} {}", L"RIFE          :", rifeDiagnostics);
		}
		const CSize rifeContentSize = GetRifeContentSize();
		const UINT rifeAlignment = m_pFilter->m_Sets.iRifeModel == RIFE_MODEL_425_LITE
			? 128u : 32u;
		const CSize rifeFrameSize = GetRifeFrameSize(rifeAlignment);
		if (rifeFrameSize.cx > 0 && rifeFrameSize.cy > 0) {
			const CSize sourceSize = GetRifeSourceContentSize();
			const int resolution = m_pFilter->m_Sets.iRifeProcessingResolution;
			const wchar_t* mode = resolution == RIFE_RESOLUTION_Display ? L"display"
				: resolution == RIFE_RESOLUTION_Limit ? L"limit" : L"source";
			str += std::format(L"\nRIFE input   : {}x{} -> {}x{} (padded {}x{}, {}, {})",
				sourceSize.cx, sourceSize.cy, rifeContentSize.cx, rifeContentSize.cy,
				rifeFrameSize.cx, rifeFrameSize.cy, mode,
				GetRifeSurfaceFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT ? L"16F" : L"8-bit");
		}
		const UINT failureStage = m_RifeD3DFailureStage.load(std::memory_order_acquire);
		if (failureStage != RIFE_D3D_FAILURE_NONE && failureStage != UINT_MAX) {
			const HRESULT failureHr = static_cast<HRESULT>(m_RifeD3DFailureHr.load(std::memory_order_relaxed));
			const HRESULT removedReason = static_cast<HRESULT>(m_RifeDeviceRemovedReason.load(std::memory_order_relaxed));
			str += std::format(L"\nRIFE D3D11 : {} failed {}, removed-reason {}",
				RifeD3DFailureStageName(failureStage), HR2Str(failureHr), HR2Str(removedReason));
		}
		const auto late = m_pFilter->m_FrameInterpolationPresenterLateTiming.GetSummary();
		str += std::format(L"\nRIFE present  : late {:.2f} avg/{:.2f} p95 ms, stale-drop {}",
			late.averageMs, late.p95Ms,
			m_pFilter->m_FrameInterpolationPresenterStaleDrops.load(std::memory_order_relaxed));
		if (detailed) {
			const auto render = m_pFilter->m_FrameInterpolationPresenterRenderTiming.GetSummary();
			str += std::format(L"\nRIFE render   : {:.2f} avg/{:.2f} p95 ms, queue {}",
				render.averageMs, render.p95Ms,
				m_pFilter->m_FrameInterpolationPresenterDepth.load(std::memory_order_relaxed));
			const auto preparation = m_pFilter->m_FrameInterpolationPresenterPreparationTiming.GetSummary();
			if (preparation.count) {
				str += std::format(L", prepare {:.2f}/{:.2f} ms", preparation.averageMs, preparation.p95Ms);
			}
		}

	}

	if (m_strCorrection || m_pPostScaleShaders.size() || m_bDitherUsed) {
		str.append(L"\nPostProcessing:");
		if (m_strCorrection) {
			str += std::format(L" {},", m_strCorrection);
		}
		if (m_pPostScaleShaders.size()) {
			str += std::format(L" shaders[{}],", m_pPostScaleShaders.size());
		}
		if (m_bDitherUsed) {
			str.append(L" dither");
		}
		str_trim_end(str, ',');
	}
	str.append(m_strStatsHDR);
	if ((m_bSdrMeasureActive || m_bHdrLocalMeasureActive) && m_fHdrMeasuredPeakNits > 0.0f) {
		// the SDR shader keeps the peak above the display's own, so show what it actually used
		const float usedNits = m_bSdrMeasureActive
			? std::clamp(m_fHdrSmoothedPeakNits, static_cast<float>(m_iSDRDisplayNits) + 1.0f, 10000.0f)
			: std::min(m_fHdrSmoothedPeakNits, 10000.0f);
		str += std::format(L"\nHDR measured  : frame peak {:.0f}, used {:.0f} nits", m_fHdrMeasuredPeakNits, usedNits);
	}
	str.append(m_strStatsPresent);
	if (m_pFilter->m_Sets.bDetailedStats && m_pDXGISwapChain1) {
		DXGI_SWAP_CHAIN_DESC1 swapchainDesc = {};
		if (SUCCEEDED(m_pDXGISwapChain1->GetDesc1(&swapchainDesc))) {
			const int presentationMode = m_DxgiPresentationMode.load(std::memory_order_relaxed);
			const wchar_t* presentationModeName = L"unavailable";
			switch (presentationMode) {
			case DXGI_FRAME_PRESENTATION_MODE_COMPOSED:
				presentationModeName = L"Composed";
				break;
			case DXGI_FRAME_PRESENTATION_MODE_OVERLAY:
				presentationModeName = L"Overlay";
				break;
			case DXGI_FRAME_PRESENTATION_MODE_NONE:
				presentationModeName = L"None";
				break;
			case DXGI_FRAME_PRESENTATION_MODE_COMPOSITION_FAILURE:
				presentationModeName = L"Composition failure";
				break;
			}

			const auto presentRoll = m_DxgiPresentCallTiming.GetSummary();
			str += std::format(
				L"\nDXGI present  : {}, {:.2f} avg/{:.2f} p95 ms, {}x{}, buffers {}",
				presentationModeName, presentRoll.averageMs, presentRoll.p95Ms,
				swapchainDesc.Width, swapchainDesc.Height, swapchainDesc.BufferCount);
		}
	}

	str += std::format(L"\nFrames        : {:5}, skipped: {}/{}, failed: {}",
		m_pFilter->m_FrameStats.GetFrames(), m_pFilter->m_DrawStats.m_dropped, m_RenderStats.dropped2, m_RenderStats.failed);

	str += std::format(L"\nTimes(ms)     : Copy{:3}, Paint{:3}, Present{:3}",
		m_RenderStats.copyticks    * 1000 / GetPreciseTicksPerSecondI(),
		m_RenderStats.paintticks   * 1000 / GetPreciseTicksPerSecondI(),
		m_RenderStats.presentticks * 1000 / GetPreciseTicksPerSecondI());

	str += std::format(L"\nSync offset   : {:+3} ms", (m_RenderStats.syncoffset + 5000) / 10000);

#if SYNC_OFFSET_EX
	{
		const auto [so_min, so_max] = m_Syncs.MinMax();
		const auto [sod_min, sod_max] = m_SyncDevs.MinMax();
		str += std::format(L", range[{:+3.0f};{:+3.0f}], max change{:+3.0f}/{:+3.0f}",
			so_min / 10000.0f,
			so_max / 10000.0f,
			sod_min / 10000.0f,
			sod_max / 10000.0f);
	}
#endif
#if TEST_TICKS
	str += std::format(L"\n1:{:6.3f}, 2:{:6.3f}, 3:{:6.3f}, 4:{:6.3f}, 5:{:6.3f}, 6:{:6.3f} ms",
		m_RenderStats.t1 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t2 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t3 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t4 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t5 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t6 * 1000 / GetPreciseTicksPerSecond());
#endif

	ID3D11RenderTargetView* pRenderTargetView = nullptr;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (S_OK == hr) {
		SIZE rtSize = m_windowRect.Size();

		m_StatsBackground.Draw(pRenderTargetView, rtSize);

		hr = m_Font3D.Draw2DText(pRenderTargetView, rtSize, m_StatsTextPoint.x, m_StatsTextPoint.y, m_dwStatsTextColor, str.c_str());
		static int col = m_StatsRect.right;
		if (--col < m_StatsRect.left) {
			col = m_StatsRect.right;
		}
		m_Rect3D.Set({ col, m_StatsRect.bottom - 11, col + 5, m_StatsRect.bottom - 1 }, rtSize, D3DCOLOR_XRGB(128, 255, 128));
		m_Rect3D.Draw(pRenderTargetView, rtSize);


		if (CheckGraphPlacement()) {
			m_Underlay.Draw(pRenderTargetView, rtSize);

			m_Lines.Draw();

			m_SyncLine.ClearPoints(rtSize);
			m_SyncLine.AddGFPoints(m_GraphRect.left, m_Xstep, m_Yaxis, m_Yscale,
				m_Syncs.Data(), m_Syncs.OldestIndex(), m_Syncs.Size(), D3DCOLOR_XRGB(100, 200, 100));
			m_SyncLine.UpdateVertexBuffer();
			m_SyncLine.Draw();
		}
		pRenderTargetView->Release();
	}

	return hr;
}

// IMFVideoProcessor

STDMETHODIMP CDX11VideoProcessor::SetProcAmpValues(DWORD dwFlags, DXVA2_ProcAmpValues *pValues)
{
	CheckPointer(pValues, E_POINTER);
	if (m_srcParams.cformat == CF_NONE) {
		return MF_E_TRANSFORM_TYPE_NOT_SET;
	}

	if (dwFlags & DXVA2_ProcAmp_Brightness) {
		m_DXVA2ProcAmpValues.Brightness.ll = std::clamp(pValues->Brightness.ll, m_DXVA2ProcAmpRanges[0].MinValue.ll, m_DXVA2ProcAmpRanges[0].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Contrast) {
		m_DXVA2ProcAmpValues.Contrast.ll = std::clamp(pValues->Contrast.ll, m_DXVA2ProcAmpRanges[1].MinValue.ll, m_DXVA2ProcAmpRanges[1].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Hue) {
		m_DXVA2ProcAmpValues.Hue.ll = std::clamp(pValues->Hue.ll, m_DXVA2ProcAmpRanges[2].MinValue.ll, m_DXVA2ProcAmpRanges[2].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Saturation) {
		m_DXVA2ProcAmpValues.Saturation.ll = std::clamp(pValues->Saturation.ll, m_DXVA2ProcAmpRanges[3].MinValue.ll, m_DXVA2ProcAmpRanges[3].MaxValue.ll);
	}

	if (dwFlags & DXVA2_ProcAmp_Mask) {
		CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

		m_D3D11VP.SetProcAmpValues(&m_DXVA2ProcAmpValues);

		if (!m_D3D11VP.IsReady()) {
			SetShaderConvertColorParams();
		}
	}

	return S_OK;
}

// IMFVideoMixerBitmap

STDMETHODIMP CDX11VideoProcessor::SetAlphaBitmap(const MFVideoAlphaBitmap *pBmpParms)
{
	CheckPointer(pBmpParms, E_POINTER);
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	CheckPointer(m_pDevice, E_ABORT);
	HRESULT hr = S_FALSE;

	if (pBmpParms->GetBitmapFromDC && pBmpParms->bitmap.hdc) {
		HBITMAP hBitmap = (HBITMAP)GetCurrentObject(pBmpParms->bitmap.hdc, OBJ_BITMAP);
		if (!hBitmap) {
			return E_INVALIDARG;
		}
		DIBSECTION info = {0};
		if (!::GetObjectW(hBitmap, sizeof(DIBSECTION), &info)) {
			return E_INVALIDARG;
		}
		BITMAP& bm = info.dsBm;
		if (!bm.bmWidth || !bm.bmHeight || bm.bmBitsPixel != 32 || !bm.bmBits) {
			return E_INVALIDARG;
		}

		hr = m_TexAlphaBitmap.CheckCreate(m_pDevice, DXGI_FORMAT_B8G8R8A8_UNORM, bm.bmWidth, bm.bmHeight, Tex2D_DefaultShader);
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::SetAlphaBitmap() : CheckCreate() failed with error {}", HR2Str(hr));
		if (S_OK == hr) {
			m_pDeviceContext->UpdateSubresource(m_TexAlphaBitmap.pTexture, 0, nullptr, bm.bmBits, bm.bmWidthBytes, 0);
		}
	} else {
		return E_INVALIDARG;
	}

	m_bAlphaBitmapEnable = SUCCEEDED(hr) && m_TexAlphaBitmap.pShaderResource;

	if (m_bAlphaBitmapEnable) {
		m_AlphaBitmapRectSrc = { 0, 0, (LONG)m_TexAlphaBitmap.desc.Width, (LONG)m_TexAlphaBitmap.desc.Height };
		m_AlphaBitmapNRectDest = { 0, 0, 1, 1 };

		m_pAlphaBitmapVertex.Release();

		hr = UpdateAlphaBitmapParameters(&pBmpParms->params);
	}

	return hr;
}

STDMETHODIMP CDX11VideoProcessor::UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams *pBmpParms)
{
	CheckPointer(pBmpParms, E_POINTER);
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	CheckPointer(m_pDevice, E_ABORT);
	if (m_bAlphaBitmapEnable) {
		if (pBmpParms->dwFlags & MFVideoAlphaBitmap_SrcRect) {
			m_AlphaBitmapRectSrc = pBmpParms->rcSrc;
			m_pAlphaBitmapVertex.Release();
		}
		if (!m_pAlphaBitmapVertex) {
			HRESULT hr = CreateVertexBuffer(m_pDevice, &m_pAlphaBitmapVertex, m_TexAlphaBitmap.desc.Width, m_TexAlphaBitmap.desc.Height, m_AlphaBitmapRectSrc, 0, false);
			if (FAILED(hr)) {
				m_bAlphaBitmapEnable = false;
				return hr;
			}
		}
		if (pBmpParms->dwFlags & MFVideoAlphaBitmap_DestRect) {
			m_AlphaBitmapNRectDest = pBmpParms->nrcDest;
		}
		DWORD validFlags = MFVideoAlphaBitmap_SrcRect|MFVideoAlphaBitmap_DestRect;

		return ((pBmpParms->dwFlags & validFlags) == validFlags) ? S_OK : S_FALSE;
	} else {
		return MF_E_NOT_INITIALIZED;
	}
}

void CDX11VideoProcessor::SetCallbackDevice()
{
	if (!m_bCallbackDeviceIsSet && m_pDevice && m_pFilter->m_pSub11CallBack) {
		m_bCallbackDeviceIsSet = SUCCEEDED(m_pFilter->m_pSub11CallBack->SetDevice11(m_pDevice));
	}
}

void CDX11VideoProcessor::UpdateSubPic()
{
	ASSERT(m_pDevice);

	if (m_pFilter->m_pSubPicProvider) {
		if (m_pSubPicAllocator) {
			m_pSubPicAllocator->ChangeDevice(m_pDevice);
		}

		if (m_pFilter->m_pSubPicQueue) {
			m_pFilter->m_pSubPicQueue->Invalidate();
			m_pFilter->m_pSubPicQueue->SetSubPicProvider(m_pFilter->m_pSubPicProvider);
		}
	}
}

void CDX11VideoProcessor::SwitchFullScreen(bool set)
{
	m_bFullScreen = set;

	if (HandleHDRToggle()) {
		InitMediaType(&m_pFilter->m_inputMT);
		InitSwapChain(false);
	}
}

void CDX11VideoProcessor::SetPGSSubtitles(bool bPGSSubtitles) {
	if (bPGSSubtitles != m_bPGSSubtitles) {
		m_bPGSSubtitles = bPGSSubtitles;

		CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
		UpdateBitmapShader();
	}
}
