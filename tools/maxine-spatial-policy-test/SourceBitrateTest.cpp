// CPU-only: walks fake DirectShow chains shaped like real splitter/decoder graphs.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
#include "../../Source/SourceBitrate.h"

namespace {

#define STUB(name, ...) STDMETHODIMP name(__VA_ARGS__) override { return E_NOTIMPL; }

struct Filter;

struct Pin final : IPin, IMediaSeeking {
    Filter* owner = nullptr;
    PIN_DIRECTION direction = PINDIR_INPUT;
    Pin* peer = nullptr;
    GUID major = MEDIATYPE_Video;
    DWORD bitRate = 0;
    LONGLONG duration = 0;

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        *out = iid == IID_IUnknown || iid == IID_IPin ? static_cast<IPin*>(this)
            : iid == IID_IMediaSeeking && duration ? static_cast<void*>(static_cast<IMediaSeeking*>(this)) : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP ConnectedTo(IPin** out) override { *out = peer; return peer ? S_OK : VFW_E_NOT_CONNECTED; }
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* mt) override {
        *mt = {};
        if (!peer) return VFW_E_NOT_CONNECTED;
        mt->majortype = major;
        if (major == MEDIATYPE_Video) {
            mt->formattype = FORMAT_VideoInfo2;
            mt->cbFormat = sizeof(VIDEOINFOHEADER2);
            mt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(mt->cbFormat));
            *reinterpret_cast<VIDEOINFOHEADER2*>(mt->pbFormat) = {};
            reinterpret_cast<VIDEOINFOHEADER2*>(mt->pbFormat)->dwBitRate = bitRate;
        }
        return S_OK;
    }
    STDMETHODIMP QueryPinInfo(PIN_INFO* info) override;
    STDMETHODIMP QueryDirection(PIN_DIRECTION* out) override { *out = direction; return S_OK; }
    STDMETHODIMP GetDuration(LONGLONG* out) override { *out = duration; return S_OK; }
    STUB(Connect, IPin*, const AM_MEDIA_TYPE*) STUB(ReceiveConnection, IPin*, const AM_MEDIA_TYPE*)
    STUB(Disconnect) STUB(QueryId, LPWSTR*) STUB(QueryAccept, const AM_MEDIA_TYPE*)
    STUB(EnumMediaTypes, IEnumMediaTypes**) STUB(QueryInternalConnections, IPin**, ULONG*)
    STUB(EndOfStream) STUB(BeginFlush) STUB(EndFlush) STUB(NewSegment, REFERENCE_TIME, REFERENCE_TIME, double)
    STUB(GetCapabilities, DWORD*) STUB(CheckCapabilities, DWORD*) STUB(IsFormatSupported, const GUID*)
    STUB(QueryPreferredFormat, GUID*) STUB(GetTimeFormat, GUID*) STUB(IsUsingTimeFormat, const GUID*)
    STUB(SetTimeFormat, const GUID*) STUB(GetStopPosition, LONGLONG*) STUB(GetCurrentPosition, LONGLONG*)
    STUB(ConvertTimeFormat, LONGLONG*, const GUID*, LONGLONG, const GUID*)
    STUB(SetPositions, LONGLONG*, DWORD, LONGLONG*, DWORD) STUB(GetPositions, LONGLONG*, LONGLONG*)
    STUB(GetAvailable, LONGLONG*, LONGLONG*) STUB(SetRate, double) STUB(GetRate, double*) STUB(GetPreroll, LONGLONG*)
};

struct PinEnum final : IEnumPins {
    std::vector<Pin*> pins;
    size_t next = 0;
    ULONG refs = 1;
    STUB(QueryInterface, REFIID, void**)
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override { const ULONG left = --refs; if (!left) delete this; return left; }
    STDMETHODIMP Next(ULONG, IPin** out, ULONG*) override {
        if (next == pins.size()) return S_FALSE;
        *out = pins[next++];
        return S_OK;
    }
    STUB(Skip, ULONG) STUB(Reset) STUB(Clone, IEnumPins**)
};

struct Filter final : IBaseFilter, IFileSourceFilter {
    std::vector<Pin*> pins;
    std::wstring file;
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        *out = iid == IID_IUnknown || iid == IID_IBaseFilter ? static_cast<IBaseFilter*>(this)
            : iid == IID_IFileSourceFilter && !file.empty() ? static_cast<void*>(static_cast<IFileSourceFilter*>(this)) : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP EnumPins(IEnumPins** out) override {
        auto* e = new PinEnum; e->pins = pins; *out = e; return S_OK;
    }
    STDMETHODIMP GetCurFile(LPOLESTR* out, AM_MEDIA_TYPE*) override {
        const size_t bytes = (file.size() + 1) * sizeof(wchar_t);
        *out = static_cast<LPOLESTR>(CoTaskMemAlloc(bytes));
        memcpy(*out, file.c_str(), bytes);
        return S_OK;
    }
    STUB(Load, LPCOLESTR, const AM_MEDIA_TYPE*) STUB(GetClassID, CLSID*) STUB(Stop) STUB(Pause)
    STUB(Run, REFERENCE_TIME) STUB(GetState, DWORD, FILTER_STATE*) STUB(SetSyncSource, IReferenceClock*)
    STUB(GetSyncSource, IReferenceClock**) STUB(FindPin, LPCWSTR, IPin**) STUB(QueryFilterInfo, FILTER_INFO*)
    STUB(JoinFilterGraph, IFilterGraph*, LPCWSTR) STUB(QueryVendorInfo, LPWSTR*)
};

STDMETHODIMP Pin::QueryPinInfo(PIN_INFO* info) {
    *info = {}; info->pFilter = owner; info->dir = direction; return S_OK;
}

// source -> decoder -> (renderer). The decoder also has a connected subtitle input.
struct Graph {
    Filter source, decoder;
    Pin sourceOut, subtitleOut, decoderSubtitles, decoderIn, decoderOut, renderer;
    Graph() {
        source.pins = {&subtitleOut, &sourceOut};
        decoder.pins = {&decoderSubtitles, &decoderIn, &decoderOut};
        for (Pin* pin : source.pins) { pin->owner = &source; pin->direction = PINDIR_OUTPUT; }
        for (Pin* pin : decoder.pins) pin->owner = &decoder;
        decoderOut.direction = PINDIR_OUTPUT;
        subtitleOut.major = decoderSubtitles.major = MEDIATYPE_Text;
        Join(subtitleOut, decoderSubtitles); Join(sourceOut, decoderIn); Join(decoderOut, renderer);
    }
    static void Join(Pin& a, Pin& b) { a.peer = &b; b.peer = &a; }
};

} // namespace

int main() {
    wchar_t folder[MAX_PATH], path[MAX_PATH];
    assert(GetTempPathW(MAX_PATH, folder) && GetTempFileNameW(folder, L"mvr", 0, path));
    const HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(file != INVALID_HANDLE_VALUE);
    LARGE_INTEGER size; size.QuadPart = 1000000; // 1 MB over 1 s = 8 Mbps.
    assert(SetFilePointerEx(file, size, nullptr, FILE_BEGIN) && SetEndOfFile(file) && CloseHandle(file));

    { // MP4/AVI: the splitter knows the rate that the decoder drops.
        Graph g; g.decoderIn.bitRate = 7800000; g.source.file = path; g.sourceOut.duration = 10000000;
        assert(FindUpstreamBitRate(&g.decoderOut) == 7800000);
    }
    { // MKV/TS: nobody reports a rate, so use the whole file's average.
        Graph g; g.source.file = path; g.sourceOut.duration = 10000000;
        assert(FindUpstreamBitRate(&g.decoderOut) == 8000000);
    }
    { // A separate file reader feeds the splitter; only the splitter knows the duration.
        Graph g; Filter reader; Pin readerOut, splitterIn;
        readerOut.owner = &reader; readerOut.direction = PINDIR_OUTPUT; splitterIn.owner = &g.source;
        readerOut.major = splitterIn.major = MEDIATYPE_Stream;
        reader.pins = {&readerOut}; reader.file = path; g.source.pins.push_back(&splitterIn);
        Graph::Join(readerOut, splitterIn); g.sourceOut.duration = 10000000;
        assert(FindUpstreamBitRate(&g.decoderOut) == 8000000);
    }
    { // Streams, live sources and playlists stay unknown instead of guessing.
        Graph g; g.source.file = L"https://example.invalid/video"; g.sourceOut.duration = 10000000;
        assert(FindUpstreamBitRate(&g.decoderOut) == 0);
        g.source.file = path; g.sourceOut.duration = 0;
        assert(FindUpstreamBitRate(&g.decoderOut) == 0);
        g.sourceOut.duration = 7200ll * 10000000; // A small index file for a two-hour film.
        assert(FindUpstreamBitRate(&g.decoderOut) == 0);
        assert(FindUpstreamBitRate(nullptr) == 0);
    }
    { // A circular graph must not hang playback.
        Graph g; g.decoderIn.peer = &g.decoderOut;
        assert(FindUpstreamBitRate(&g.decoderOut) == 0);
    }
    DeleteFileW(path);
    std::puts("Source bitrate: splitter value, file average and unknown sources passed");
}
