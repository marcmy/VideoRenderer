"""Exercise production Maxine target calculations without a D3D/CUDA device.

--source can point to an older DX11VideoProcessor.cpp to demonstrate the
paused/source versus RIFE anamorphic target discrepancy before the repair.
"""
import argparse
from pathlib import Path


def section(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


def prepare(source, output):
    root = Path(__file__).resolve().parents[2]
    text = source.read_text(encoding="utf-8")
    enums = section((root / "Source/IVideoRenderer.h").read_text(encoding="utf-8"),
                    "enum :int {\n\tSUPERRES_Disable", "enum :int {\n\tMAXINE_PIPELINE_")
    helpers = section(text, "static int NormalizeMaxineOversample(",
                      "static const wchar_t* MaxineOversampleToString(")
    helpers += section(text, "static bool SourceMatchesSuperResLimit(", "const UINT dither_size")
    methods = section(text, "bool CDX11VideoProcessor::GetMaxineVSRTargetSize(",
                      "bool CDX11VideoProcessor::ApplyMaxine(")
    methods += section(text, "bool CDX11VideoProcessor::CanUseNativeMaxineStrength(",
                       "void CDX11VideoProcessor::GetMaxineGpuCapability(")
    cpp = r'''
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include "MAXINE_POLICY"
#include "RIFE_POLICY"
using LONG = int;
using UINT = unsigned int;
constexpr UINT PCIV_NVIDIA = 0x10de;
constexpr uint32_t D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION = 16384;
struct CSize {
    LONG cx=0, cy=0;
    CSize()=default;
    CSize(LONG x, LONG y): cx(x), cy(y) {}
    bool operator==(const CSize&) const = default;
};
struct CRect {
    LONG width, height;
    LONG Width() const { return width; }
    LONG Height() const { return height; }
};
ENUMS
HELPERS
struct NativeStrengthEffect {
    bool CanUseNativeStrength(unsigned mode) const { return MaxineModeSupportsNativeStrength(mode); }
};
class CDX11VideoProcessor {
public:
    NativeStrengthEffect m_MaxineVSR, m_MaxineDeblur;
    int m_iMaxineBlend=MAXINE_BLEND_Maxine;
    bool CanUseNativeMaxineStrength(bool upscaleNeeded) const;
    UINT m_srcRectWidth=720, m_srcRectHeight=480;
    bool m_srcAnamorphic=true;
    UINT m_srcAspectRatioX=180, m_srcAspectRatioY=311;
    int m_iRotation=0;
    int m_iMaxineOperation=MAXINE_OPERATION_Upscale;
    int m_iMaxineSourceMode=MAXINE_SOURCE_Standard, m_iMaxineQuality=MAXINE_QUALITY_High, m_iMaxineAmount=100;
    int m_iMaxineSourceLimit=SUPERRES_1440p;
    int m_iMaxineDenoise=MAXINE_FILTER_Off, m_iMaxineDeblur=MAXINE_FILTER_Off;
    int m_iMaxineScale=MAXINE_SCALE_MatchOutput, m_iMaxineOversample=MAXINE_OVERSAMPLE_Off;
    int m_iMaxineGPU=-1, m_iMaxineAutoBitrate=20;
    uint32_t m_dwSourceBitRate=0;
    UINT m_VendorId=PCIV_NVIDIA;
    bool m_bMaxineOversampleClamped=false, m_bMaxineOversampleGuarded=false, m_bVPUseRTXVideoHDR=false;
    int m_TestGpuCC=86;
    uint64_t m_TestGpuVramBytes=12ull*1024ull*1024ull*1024ull;
    CSize m_DisplaySize{1920,1080};
    std::wstring m_strMaxineVSRStatus;
    bool SourceIsHDR() const { return false; }
    unsigned ResolveMaxineUpscaleMode() const {
        const unsigned q=static_cast<unsigned>(std::clamp(m_iMaxineQuality,
            static_cast<int>(MAXINE_QUALITY_Low), static_cast<int>(MAXINE_QUALITY_Ultra)));
        if (m_iMaxineSourceMode==MAXINE_SOURCE_Bicubic) return 0u;
        if (m_iMaxineSourceMode==MAXINE_SOURCE_HighBitrate) return 15u+q;
        if (m_iMaxineSourceMode==MAXINE_SOURCE_Auto && m_dwSourceBitRate>0
                && static_cast<unsigned long long>(m_dwSourceBitRate)
                    >= static_cast<unsigned long long>(m_iMaxineAutoBitrate)*1000000ull) return 15u+q;
        return q;
    }
    void GetMaxineGpuCapability(int& cc, uint64_t& vram) const {
        cc=m_TestGpuCC; vram=m_TestGpuVramBytes;
    }
    CSize GetRifeSourceContentSize() const {
        const auto size=ResolveRifeContentSize(m_srcRectWidth,m_srcRectHeight,
            m_srcAnamorphic,m_srcAspectRatioX,m_srcAspectRatioY,m_iRotation);
        return {static_cast<int>(size.width),static_cast<int>(size.height)};
    }
    bool GetMaxineVSRTargetSize(const CRect&, CSize&, bool&);
    bool GetMaxineVSRTargetSizeForInput(const CRect&, const CSize&, bool, CSize&, bool&);
};
METHODS
void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
int main() {
    try {
        int cases=0;
        // Full-size RIFE input takes the same resolution-class target as raw
        // (paused) playback, so pausing never switches Maxine on or off.
        for (int rotation : {0,180}) {
            CDX11VideoProcessor renderer; renderer.m_iRotation=rotation;
            CSize paused, playing; bool up=false;
            require(renderer.GetMaxineVSRTargetSize({630,1080},paused,up) && up,
                    "Raw anamorphic Maxine path was ineligible");
            require(renderer.GetMaxineVSRTargetSizeForInput({630,1080},
                    renderer.GetRifeSourceContentSize(),true,playing,up) && up,
                    "RIFE anamorphic Maxine path was ineligible");
            std::cout << "Anamorphic targets: raw " << paused.cx << 'x' << paused.cy
                      << ", RIFE " << playing.cx << 'x' << playing.cy << '\n';
            require(paused==CSize{1080,1865} && playing==paused,
                    "Full-size RIFE Match output must match the paused target");
            ++cases;
        }
        // Quarter turns require targets in each actual input's orientation.
        // Preserve the existing portrait sizing policy for square-pixel video.
        for (int rotation : {90,270}) {
            CDX11VideoProcessor renderer;
            renderer.m_srcRectWidth=1280; renderer.m_srcRectHeight=720;
            renderer.m_srcAnamorphic=false; renderer.m_iRotation=rotation;
            CSize raw, oriented; bool up=false;
            require(renderer.GetMaxineVSRTargetSize({608,1080},raw,up)
                    && raw==CSize{1920,1080}, "Raw rotation target changed");
            require(renderer.GetMaxineVSRTargetSizeForInput({608,1080},
                    renderer.GetRifeSourceContentSize(),true,oriented,up)
                    && up && oriented==CSize{1080,1920},
                    "Full-size rotated RIFE input must take the paused target, oriented");
            ++cases;
        }
        // Ordinary landscape and already-portrait paths retain their targets.
        for (bool portrait : {false,true}) for (int oversample : {100,133,150,200}) {
            CDX11VideoProcessor renderer;
            renderer.m_srcRectWidth=portrait?720:1280;
            renderer.m_srcRectHeight=portrait?1280:720;
            renderer.m_srcAnamorphic=false; renderer.m_iMaxineOversample=oversample;
            CSize raw, oriented; bool up=false;
            const CRect fitted=portrait?CRect{608,1080}:CRect{1920,1080};
            require(renderer.GetMaxineVSRTargetSize(fitted,raw,up), "Raw square-pixel path ineligible");
            require(raw==(portrait?CSize{(1080*oversample+50)/100,(1920*oversample+50)/100}
                                  :CSize{(1920*oversample+50)/100,(1080*oversample+50)/100}),
                    "Existing square-pixel oversampling policy changed");
            // The reported case: 720x1280 on a 1920x1080 display fits 608x1080,
            // yet full-size RIFE input upscales to 1080x1920 exactly as paused.
            require(renderer.GetMaxineVSRTargetSizeForInput(fitted,
                renderer.GetRifeSourceContentSize(),true,oriented,up) && up,
                    "Full-size RIFE input must stay eligible when paused playback is");
            require(oriented==raw, "Full-size RIFE target must match the paused target");
            ++cases;
        }
        // Exact portrait report: display-sized interpolation must not be
        // enlarged to 1080x1922 and then shrunk back for presentation.
        for (int oversample : {100,133,150,200}) {
            CDX11VideoProcessor renderer;
            renderer.m_srcRectWidth=1080; renderer.m_srcRectHeight=1920;
            renderer.m_srcAnamorphic=false; renderer.m_iMaxineOversample=oversample;
            CSize target; bool up=false;
            require(renderer.GetMaxineVSRTargetSizeForInput({608,1080},
                {607,1080},true,target,up) && up,
                "Display-sized RIFE input should upscale to the requested fitted output");
            require(target==CSize{(608*oversample+50)/100,(1080*oversample+50)/100},
                "Portrait RIFE target exceeds fitted output and explicit oversampling"); ++cases;
            if (oversample==100) {
                const auto working=ResolveRifeWorkingSize({1080,1920},{608,1080},
                    RIFE_RESOLUTION_Display,720);
                require(working==RifeSpatialSize{608,1080}, "Display-fit RIFE geometry truncates a half pixel");
                // Standard/High-Bitrate AI modes now run natively at 1:1 without enlarging.
                require(renderer.GetMaxineVSRTargetSizeForInput({608,1080},
                    {static_cast<int>(working.width),static_cast<int>(working.height)},true,target,up)
                    && up && target==CSize{608,1080},
                    "Equal-size AI VSR must run at native 1:1 without enlarging"); ++cases;
                // Bicubic (mode 0) has no AI effect at 1:1 and still bypasses when cleanup is off.
                renderer.m_iMaxineSourceMode=MAXINE_SOURCE_Bicubic;
                require(!renderer.GetMaxineVSRTargetSizeForInput({608,1080},
                    {static_cast<int>(working.width),static_cast<int>(working.height)},true,target,up) && !up,
                    "Equal-size Bicubic output must bypass VSR when cleanup is off"); ++cases;
                renderer.m_iMaxineDenoise=MAXINE_FILTER_Low;
                require(renderer.GetMaxineVSRTargetSizeForInput({608,1080},
                    {608,1080},true,target,up) && !up && target==CSize{608,1080},
                    "Equal-size Bicubic output must preserve selected cleanup passes"); ++cases;
            }
        }
        // Explicit scale is intentionally relative to the actual Maxine input.
        CDX11VideoProcessor renderer;
        renderer.m_iMaxineScale=MAXINE_SCALE_2X;
        CSize target; bool up=false;
        require(renderer.GetMaxineVSRTargetSize({630,1080},target,up)
                && target==CSize{1440,960}, "Explicit raw scale changed"); ++cases;
        require(renderer.GetMaxineVSRTargetSizeForInput({630,1080},
                renderer.GetRifeSourceContentSize(),true,target,up)
                && target==CSize{556,960}, "Explicit RIFE scale changed"); ++cases;
        renderer.m_iMaxineScale=MAXINE_SCALE_MatchOutput;
        renderer.m_iMaxineAmount=0;
        require(!renderer.GetMaxineVSRTargetSize({630,1080},target,up),
                "Zero AI amount must bypass Maxine"); ++cases;
        // Deblur-only with AI amount 0 also bypasses Maxine.
        {
            CDX11VideoProcessor deblur;
            deblur.m_iMaxineOperation=MAXINE_OPERATION_Deblur;
            deblur.m_iMaxineDeblur=MAXINE_FILTER_Ultra;
            deblur.m_iMaxineAmount=0;
            require(!deblur.GetMaxineVSRTargetSize({1920,1080},target,up),
                    "Zero AI amount must bypass Deblur-only"); ++cases;
            deblur.m_iMaxineAmount=50;
            require(deblur.GetMaxineVSRTargetSize({1920,1080},target,up) && target==CSize{720,480},
                    "Non-zero AI amount must keep Deblur-only eligible"); ++cases;
        }
        // The blend setting decides whether Maxine applies the AI amount itself.
        for (int operation : {MAXINE_OPERATION_Upscale, MAXINE_OPERATION_Deblur}) {
            CDX11VideoProcessor blend;
            blend.m_iMaxineOperation=operation;
            if (operation==MAXINE_OPERATION_Deblur) blend.m_iMaxineDeblur=MAXINE_FILTER_High;
            require(blend.CanUseNativeMaxineStrength(true), "Maxine must blend a single pass by default"); ++cases;
            blend.m_iMaxineBlend=MAXINE_BLEND_Renderer;
            require(!blend.CanUseNativeMaxineStrength(true), "Renderer blending must not use SDK strength"); ++cases;
        }
        // Native 1080p -> 1080p works for MatchOutput and explicit 1x scale.
        {
            CDX11VideoProcessor fhd;
            fhd.m_srcRectWidth=1920; fhd.m_srcRectHeight=1080; fhd.m_srcAnamorphic=false;
            fhd.m_iMaxineSourceMode=MAXINE_SOURCE_HighBitrate;
            fhd.m_iMaxineQuality=MAXINE_QUALITY_High;
            require(fhd.GetMaxineVSRTargetSize({1920,1080},target,up) && up && target==CSize{1920,1080},
                    "Native 1080p High-Bitrate High must be eligible at 1:1"); ++cases;
            fhd.m_iMaxineScale=MAXINE_SCALE_1X;
            require(fhd.GetMaxineVSRTargetSize({2560,1440},target,up) && up && target==CSize{1920,1080},
                    "Explicit 1x scale must target native 1080p"); ++cases;
            // M19 oversampling guard on 8 GB Turing (CC 75, 8 GiB): suppresses 1.5x -> 1620p back to 1080p.
            fhd.m_iMaxineScale=MAXINE_SCALE_MatchOutput;
            fhd.m_iMaxineQuality=MAXINE_QUALITY_Ultra; // mode 19
            fhd.m_iMaxineOversample=MAXINE_OVERSAMPLE_1_5X;
            fhd.m_TestGpuCC=75; fhd.m_TestGpuVramBytes=8ull*1024ull*1024ull*1024ull;
            require(fhd.GetMaxineVSRTargetSize({1920,1080},target,up) && up
                    && target==CSize{1920,1080} && fhd.m_bMaxineOversampleGuarded,
                    "M19 oversampling >1080p must be suppressed on 8 GB Turing"); ++cases;
            // Non-M19 (M18) is NOT suppressed on 8 GB Turing.
            fhd.m_iMaxineQuality=MAXINE_QUALITY_High; // mode 18
            require(fhd.GetMaxineVSRTargetSize({1920,1080},target,up) && up
                    && target==CSize{2880,1620} && !fhd.m_bMaxineOversampleGuarded,
                    "M18 oversampling must not be suppressed on 8 GB Turing"); ++cases;
        }
        std::cout << "PASS " << cases << " production Maxine target cases (CPU only)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n'; return 1;
    }
}
'''
    replacements = {
        "MAXINE_POLICY": (root / "Source/MaxineSpatialPolicy.h").as_posix(),
        "RIFE_POLICY": (root / "Source/RifeSpatialPolicy.h").as_posix(),
        "ENUMS": enums, "HELPERS": helpers, "METHODS": methods,
    }
    for key, value in replacements.items():
        cpp = cpp.replace(key, value)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(cpp, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path,
                        default=Path(__file__).resolve().parents[2] / "Source/DX11VideoProcessor.cpp")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    prepare(args.source, args.output)
