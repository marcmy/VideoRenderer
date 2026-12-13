#pragma once

#include <atlbase.h>
#include <dshow.h>
#include <dvdmedia.h>

// Decoders usually leave the bitrate of their uncompressed output at zero, so
// the renderer looks further up the filter chain for the encoded video's rate.

inline DWORD MediaTypeBitRate(const AM_MEDIA_TYPE& mt) noexcept
{
	if (!mt.pbFormat) {
		return 0;
	}
	// The MPEG formats begin with the matching plain header.
	if ((mt.formattype == FORMAT_VideoInfo || mt.formattype == FORMAT_MPEGVideo)
			&& mt.cbFormat >= sizeof(VIDEOINFOHEADER)) {
		return reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat)->dwBitRate;
	}
	if ((mt.formattype == FORMAT_VideoInfo2 || mt.formattype == FORMAT_MPEG2Video)
			&& mt.cbFormat >= sizeof(VIDEOINFOHEADER2)) {
		return reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat)->dwBitRate;
	}
	return 0;
}

// Average of a whole local file, audio included. Returns 0 when unknown.
inline DWORD FileAverageBitRate(IFileSourceFilter* source, const LONGLONG duration)
{
	if (!source || duration <= 0) {
		return 0;
	}
	LPOLESTR path = nullptr;
	if (FAILED(source->GetCurFile(&path, nullptr)) || !path) {
		return 0;
	}
	WIN32_FILE_ATTRIBUTE_DATA data = {};
	const BOOL found = GetFileAttributesExW(path, GetFileExInfoStandard, &data);
	CoTaskMemFree(path);
	if (!found || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
		return 0;
	}
	const ULONGLONG size = (static_cast<ULONGLONG>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
	const double rate = static_cast<double>(size) * 8.0 * 10000000.0 / static_cast<double>(duration);
	// A far lower rate is a playlist or disc index rather than the video itself.
	constexpr double lowestPlausibleRate = 20000.0;
	return rate < lowestPlausibleRate ? 0
		: rate >= static_cast<double>(MAXDWORD) ? MAXDWORD : static_cast<DWORD>(rate);
}

// Takes the output pin that feeds the renderer. Prefers the rate a splitter
// reports for the video stream, then the file average; 0 means unknown.
inline DWORD FindUpstreamBitRate(IPin* outputPin)
{
	CComPtr<IPin> output(outputPin);
	LONGLONG duration = 0;

	// Real chains are a few filters long; the limit only guards against loops.
	for (int hop = 0; output && hop < 16; hop++) {
		if (CComQIPtr<IMediaSeeking> seeking(output); seeking) {
			LONGLONG value = 0;
			if (SUCCEEDED(seeking->GetDuration(&value)) && value > 0) {
				duration = value;
			}
		}

		PIN_INFO info = {};
		if (FAILED(output->QueryPinInfo(&info)) || !info.pFilter) {
			return 0;
		}
		CComPtr<IBaseFilter> filter;
		filter.Attach(info.pFilter);
		if (CComQIPtr<IFileSourceFilter> source(filter); source) {
			// A splitter fed by a separate reader may also expose this without a file.
			if (const DWORD rate = FileAverageBitRate(source, duration)) {
				return rate;
			}
		}

		CComPtr<IEnumPins> pins;
		if (FAILED(filter->EnumPins(&pins)) || !pins) {
			return 0;
		}
		CComPtr<IPin> next;
		bool nextIsVideo = false;
		for (CComPtr<IPin> pin; !nextIsVideo && pins->Next(1, &pin, nullptr) == S_OK; pin.Release()) {
			PIN_DIRECTION direction = PINDIR_OUTPUT;
			CComPtr<IPin> peer;
			AM_MEDIA_TYPE mt = {};
			if (FAILED(pin->QueryDirection(&direction)) || direction != PINDIR_INPUT
					|| FAILED(pin->ConnectedTo(&peer)) || !peer
					|| FAILED(pin->ConnectionMediaType(&mt))) {
				continue;
			}
			// Decoders can also have subtitle inputs; only follow the video.
			nextIsVideo = mt.majortype == MEDIATYPE_Video;
			const bool muxed = mt.majortype == MEDIATYPE_Stream;
			const DWORD rate = nextIsVideo ? MediaTypeBitRate(mt) : 0;
			CoTaskMemFree(mt.pbFormat);
			if (mt.pUnk) {
				mt.pUnk->Release();
			}
			if (rate) {
				return rate;
			}
			if (nextIsVideo || muxed) {
				next = peer;
			}
		}
		output = next;
	}
	return 0;
}
