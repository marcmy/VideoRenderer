#include <cassert>
#include <iostream>
#include "../../Source/RifeSettingsDialog.cpp"

// The dialog fixture loads only resources. Simulate one supported GPU without CUDA.
bool MaxineSupportsFrameGeneration(int gpuIndex)
{
    return gpuIndex == 0;
}

int wmain(int argc, wchar_t** argv)
{
    assert(argc == 2);
    // Load compiled resources only. No renderer creation, registration or GPU.
    const HMODULE module = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    assert(module);
    const HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(IDD_FRAMEINTERPOLATION), RT_DIALOG);
    assert(resource);
    const auto* resourceTemplate = static_cast<const DLGTEMPLATE*>(LockResource(LoadResource(module, resource)));
    assert(resourceTemplate);
    Settings_t settings;
    assert(!settings.bHdrLocalMeasurePeak);
    assert(settings.iHdrDoviToneMappingType == 6);
    Settings_t defaults;
    defaults.bHdrLocalMeasurePeak = true;
    defaults.iRifeMode = RIFE_MODE_Movie4x;
    defaults.iMaxineAmount = 60;
    defaults.SetMainPageDefault();
    assert(defaults.iHdrDoviToneMappingType == 6);
    assert(!defaults.bHdrLocalMeasurePeak);
    assert(defaults.iRifeMode == RIFE_MODE_Movie4x && defaults.iMaxineAmount == 60);
    assert(settings.iSdrToneMappingType == SDRTM_Metadata);
    assert(settings.iRifeSceneDetection == RIFE_SCENE_SVPflow1);
    assert(settings.iRifeProcessingResolution == RIFE_RESOLUTION_Source);
    assert(settings.iRifeProcessingLimit == 720);
    settings.iRifeMode = RIFE_MODE_Movie4x;
    assert(!settings.bRifePreservePrecision && settings.bRifeFeatureReuse);
    settings.bRifePreservePrecision = settings.bRifeFeatureReuse = true;
    assert(settings.iRifeFlowReuse == RIFE_FLOW_REUSE_Coarse);
    settings.iRifeFlowReuse = RIFE_FLOW_REUSE_Retime;
    assert(settings.bRifeVsrFirst);
    settings.bRifeVsrFirst = false;
    assert(!settings.bRifeOutputSharpen);
    settings.bRifeOutputSharpen = true;
    assert(!settings.bRifeHoldLongGaps);
    settings.bRifeHoldLongGaps = true;
    assert(!settings.bRifeHoldFastMotion && settings.iRifeFastMotionLimit == RIFE_FAST_MOTION_DEF);
    settings.bRifeHoldFastMotion = true;
    settings.iRifeFastMotionLimit = 7;
    const HWND dialog = CreateDialogIndirectParamW(module, resourceTemplate, nullptr, DialogProc,
        reinterpret_cast<LPARAM>(&settings));
    assert(dialog && !IsWindowVisible(dialog));
    assert(SendDlgItemMessageW(dialog, IDC_RIFE_MODEL, CB_GETCOUNT, 0, 0) == 4);
    SelectComboValue(dialog, IDC_RIFE_GPU, 0);
    DialogProc(dialog, WM_COMMAND, MAKEWPARAM(IDC_RIFE_GPU, CBN_SELCHANGE), 0);
    assert(SendDlgItemMessageW(dialog, IDC_RIFE_MODEL, CB_GETCOUNT, 0, 0) == 5);
    SelectComboValue(dialog, IDC_RIFE_MODEL, RIFE_MODEL_MAXINE);
    EnableControls(dialog);
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_GPU_THREADS)));
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_PRESERVE_PRECISION)));
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FLOW_REUSE)));
    SelectComboValue(dialog, IDC_RIFE_GPU, RIFE_GPU_Auto);
    DialogProc(dialog, WM_COMMAND, MAKEWPARAM(IDC_RIFE_GPU, CBN_SELCHANGE), 0);
    assert(SendDlgItemMessageW(dialog, IDC_RIFE_MODEL, CB_GETCOUNT, 0, 0) == 4);
    assert(ComboValue(dialog, IDC_RIFE_MODEL) == RIFE_MODEL_425_LITE);
    assert(IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_PRESERVE_PRECISION)));
    assert(IsDlgButtonChecked(dialog, IDC_RIFE_OUTPUT_SHARPEN) == BST_CHECKED);
    assert(IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_OUTPUT_SHARPEN)));
    assert(IsDlgButtonChecked(dialog, IDC_RIFE_HOLD_LONG_GAPS) == BST_CHECKED);
    assert(IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_HOLD_LONG_GAPS)));
    assert(IsDlgButtonChecked(dialog, IDC_RIFE_HOLD_FAST_MOTION) == BST_CHECKED);
    assert(GetDlgItemInt(dialog, IDC_RIFE_FAST_MOTION_LIMIT, nullptr, FALSE) == 7);
    assert(IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FAST_MOTION_LIMIT)));
    {
        // Unchecking disables the limit but keeps its value for later.
        CheckDlgButton(dialog, IDC_RIFE_HOLD_FAST_MOTION, BST_UNCHECKED);
        DialogProc(dialog, WM_COMMAND, MAKEWPARAM(IDC_RIFE_HOLD_FAST_MOTION, BN_CLICKED), 0);
        assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FAST_MOTION_LIMIT)));
        assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_STATIC_RIFE_FAST_MOTION)));
        Settings_t readback;
        assert(ReadControls(dialog, readback));
        assert(!readback.bRifeHoldFastMotion && readback.iRifeFastMotionLimit == 7);
        CheckDlgButton(dialog, IDC_RIFE_HOLD_FAST_MOTION, BST_CHECKED);
        DialogProc(dialog, WM_COMMAND, MAKEWPARAM(IDC_RIFE_HOLD_FAST_MOTION, BN_CLICKED), 0);
        assert(IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FAST_MOTION_LIMIT)));
        for (const int limit : {RIFE_FAST_MOTION_MIN, 25, RIFE_FAST_MOTION_MAX}) {
            SetDlgItemInt(dialog, IDC_RIFE_FAST_MOTION_LIMIT, limit, FALSE);
            assert(ReadControls(dialog, readback));
            assert(readback.bRifeHoldFastMotion && readback.iRifeFastMotionLimit == limit);
        }
        SetDlgItemInt(dialog, IDC_RIFE_FAST_MOTION_LIMIT, 7, FALSE);
    }
    for (const int model : {RIFE_MODEL_44, RIFE_MODEL_46, RIFE_MODEL_415_LITE, RIFE_MODEL_425_LITE}) {
        SelectComboValue(dialog, IDC_RIFE_MODEL, model);
        EnableControls(dialog);
        assert(!!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FEATURE_REUSE))
            == (model == RIFE_MODEL_415_LITE || model == RIFE_MODEL_425_LITE));
        assert(!!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FLOW_REUSE)) == (model == RIFE_MODEL_425_LITE));
        Settings_t readback;
        assert(ReadControls(dialog, readback));
        assert(readback.bRifePreservePrecision && readback.bRifeFeatureReuse);
        assert(readback.iRifeFlowReuse == RIFE_FLOW_REUSE_Retime);
        assert(!readback.bRifeVsrFirst);
        assert(readback.bRifeOutputSharpen);
        assert(readback.bRifeHoldLongGaps);
        assert(readback.bRifeHoldFastMotion && readback.iRifeFastMotionLimit == 7);
        Settings_t copied;
        CopyRifeSettings(copied, readback);
        assert(RifeSettingsEqual(copied, readback));
        SetControls(dialog, copied);
    }
    const auto sceneFirst = SendDlgItemMessageW(dialog, IDC_RIFE_SCENE_DETECTION, CB_GETITEMDATA, 0, 0);
    assert(sceneFirst == RIFE_SCENE_SVPflow1);
    for (const int mode : {RIFE_SCENE_NVOF, RIFE_SCENE_Image, RIFE_SCENE_Disabled, RIFE_SCENE_SVPflow1}) {
        SelectComboValue(dialog, IDC_RIFE_SCENE_DETECTION, mode);
        assert(ComboValue(dialog, IDC_RIFE_SCENE_DETECTION) == mode);
    }
    SelectComboValue(dialog, IDC_RIFE_SCENE_DETECTION, RIFE_SCENE_SVPflow1);
    for (const int mode : {RIFE_RESOLUTION_Source, RIFE_RESOLUTION_Display, RIFE_RESOLUTION_Limit}) {
        SelectComboValue(dialog, IDC_RIFE_PROCESSING_RESOLUTION, mode);
        EnableControls(dialog);
        assert(ComboValue(dialog, IDC_RIFE_PROCESSING_RESOLUTION) == mode);
        assert(!!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_PROCESSING_LIMIT)) == (mode == RIFE_RESOLUTION_Limit));
        wchar_t selected[80] = {};
        assert(GetWindowTextW(GetDlgItem(dialog, IDC_RIFE_PROCESSING_RESOLUTION), selected, 80) > 0);
        for (const int limit : {64, 540, 720, 1080, 4320}) {
            SetDlgItemInt(dialog, IDC_RIFE_PROCESSING_LIMIT, limit, FALSE);
            Settings_t readback;
            assert(ReadControls(dialog, readback));
            assert(readback.iRifeProcessingResolution == mode && readback.iRifeProcessingLimit == limit);
            Settings_t copied;
            CopyRifeSettings(copied, readback);
            assert(RifeSettingsEqual(copied, readback));
            SetControls(dialog, copied);
            assert(ComboValue(dialog, IDC_RIFE_PROCESSING_RESOLUTION) == mode);
        }
    }
    DialogProc(dialog, WM_COMMAND, MAKEWPARAM(IDC_BUTTON_RIFE_DEFAULTS, BN_CLICKED), 0);
    assert(settings.iRifeSceneDetection == RIFE_SCENE_SVPflow1);
    assert(settings.iRifeProcessingResolution == RIFE_RESOLUTION_Source);
    assert(!settings.bRifePreservePrecision && settings.bRifeFeatureReuse);
    assert(settings.bRifeVsrFirst && IsDlgButtonChecked(dialog, IDC_RIFE_VSR_FIRST) == BST_CHECKED);
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_VSR_FIRST)));
    assert(!settings.bRifeOutputSharpen && IsDlgButtonChecked(dialog, IDC_RIFE_OUTPUT_SHARPEN) == BST_UNCHECKED);
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_OUTPUT_SHARPEN)));
    assert(!settings.bRifeHoldLongGaps && IsDlgButtonChecked(dialog, IDC_RIFE_HOLD_LONG_GAPS) == BST_UNCHECKED);
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_HOLD_LONG_GAPS)));
    assert(!settings.bRifeHoldFastMotion && settings.iRifeFastMotionLimit == RIFE_FAST_MOTION_DEF);
    assert(IsDlgButtonChecked(dialog, IDC_RIFE_HOLD_FAST_MOTION) == BST_UNCHECKED);
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_HOLD_FAST_MOTION)));
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FAST_MOTION_LIMIT)));
    RECT vsrFirst = {}, sharpen = {};
    assert(GetWindowRect(GetDlgItem(dialog, IDC_RIFE_VSR_FIRST), &vsrFirst));
    assert(GetWindowRect(GetDlgItem(dialog, IDC_RIFE_OUTPUT_SHARPEN), &sharpen));
    assert(vsrFirst.right <= sharpen.left);
    {
        // The gap and fast-motion controls share one row without overlapping.
        RECT previous = {};
        for (const int id : {IDC_RIFE_HOLD_LONG_GAPS, IDC_RIFE_HOLD_FAST_MOTION,
                IDC_RIFE_FAST_MOTION_LIMIT, IDC_STATIC_RIFE_FAST_MOTION}) {
            RECT rect = {};
            assert(GetWindowRect(GetDlgItem(dialog, id), &rect));
            assert(previous.right <= rect.left);
            previous = rect;
        }
    }
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FEATURE_REUSE)));
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_FLOW_REUSE)));
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_PRESERVE_PRECISION)));
    assert(!IsWindowEnabled(GetDlgItem(dialog, IDC_RIFE_PROCESSING_RESOLUTION)));
    RECT client = {};
    GetClientRect(dialog, &client);
    for (const int id : {IDC_RIFE_PROCESSING_RESOLUTION, IDC_RIFE_PROCESSING_LIMIT, IDC_RIFE_SCENE_DETECTION,
            IDC_RIFE_RULES_LIST, IDC_RIFE_FEATURE_REUSE, IDC_RIFE_FLOW_REUSE, IDC_RIFE_PRESERVE_PRECISION,
            IDC_RIFE_VSR_FIRST, IDC_RIFE_OUTPUT_SHARPEN, IDC_RIFE_HOLD_LONG_GAPS, IDC_RIFE_HOLD_FAST_MOTION,
            IDC_RIFE_FAST_MOTION_LIMIT, IDC_STATIC_RIFE_FAST_MOTION, IDOK, IDCANCEL, IDC_BUTTON_RIFE_DEFAULTS}) {
        RECT rect = {};
        GetWindowRect(GetDlgItem(dialog, id), &rect);
        MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&rect), 2);
        assert(rect.left >= 0 && rect.top >= 0 && rect.right <= client.right && rect.bottom <= client.bottom);
    }
    const HRSRC mainResource = FindResourceW(module, MAKEINTRESOURCEW(IDD_MAINPROPPAGE), RT_DIALOG);
    assert(mainResource);
    const auto* mainTemplate = static_cast<const DLGTEMPLATE*>(LockResource(LoadResource(module, mainResource)));
    const HWND mainPage = CreateDialogIndirectParamW(module, mainTemplate, dialog,
        [](HWND, UINT, WPARAM, LPARAM) -> INT_PTR { return FALSE; }, 0);
    assert(mainPage && !IsWindowVisible(mainPage));
    for (const int id : {IDC_COMBO_SDRTM, IDC_STATIC_SDRTM, IDC_COMBO_DVTM, IDC_STATIC_DVTM, IDC_CHECK19, IDC_CHECK20,
            IDC_BUTTON_MAXINE, IDC_BUTTON_FRAMEINTERPOLATION}) {
        assert(GetDlgItem(mainPage, id));
    }
    RECT method = {}, nits = {}, swap = {}, rtx = {};
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_COMBO_SDRTM), &method));
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_EDIT1), &nits));
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_COMBO4), &swap));
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_CHECK19), &rtx));
    assert(method.top >= nits.bottom && method.bottom <= swap.top && method.top >= rtx.bottom);
    RECT measured = {}, hdrMode = {}, doviMode = {}, windowsHdr = {}, mainClient = {};
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_CHECK20), &measured));
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_COMBO10), &hdrMode));
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_COMBO_DVTM), &doviMode));
    assert(GetWindowRect(GetDlgItem(mainPage, IDC_COMBO7), &windowsHdr));
    assert(doviMode.top >= hdrMode.bottom && measured.top >= doviMode.bottom && measured.bottom <= windowsHdr.top);
    GetClientRect(mainPage, &mainClient);
    for (const int id : {IDC_CHECK20, IDC_COMBO7, IDC_SLIDER1, IDC_CHECK19, IDC_EDIT1,
            IDC_SLIDER2, IDC_COMBO_SDRTM, IDC_COMBO4, IDC_CHECK16, IDC_BUTTON1, IDC_EDIT2}) {
        RECT rect = {};
        assert(GetWindowRect(GetDlgItem(mainPage, id), &rect));
        MapWindowPoints(nullptr, mainPage, reinterpret_cast<POINT*>(&rect), 2);
        assert(rect.left >= 0 && rect.top >= 0 && rect.right <= mainClient.right && rect.bottom <= mainClient.bottom);
    }
    const HRSRC maxineResource = FindResourceW(module, MAKEINTRESOURCEW(IDD_MAXINESETTINGS), RT_DIALOG);
    assert(maxineResource);
    const HWND maxinePage = CreateDialogIndirectParamW(module,
        static_cast<const DLGTEMPLATE*>(LockResource(LoadResource(module, maxineResource))), dialog,
        [](HWND, UINT, WPARAM, LPARAM) -> INT_PTR { return FALSE; }, 0);
    assert(maxinePage && !IsWindowVisible(maxinePage));
    {
        // AI amount, its unit and the blend method share one row without overlapping.
        RECT previous = {}, scale = {};
        for (const int id : {IDC_MAXINE_AMOUNT, IDC_STATIC_MAXINE_BLEND, IDC_MAXINE_BLEND}) {
            RECT rect = {};
            assert(GetWindowRect(GetDlgItem(maxinePage, id), &rect));
            assert(previous.right <= rect.left);
            previous = rect;
        }
        assert(GetWindowRect(GetDlgItem(maxinePage, IDC_MAXINE_SCALE), &scale));
        assert(previous.right == scale.right && previous.bottom <= scale.top);
    }
    DestroyWindow(maxinePage);
    DestroyWindow(mainPage);
    DestroyWindow(dialog);
    FreeLibrary(module);
    std::cout << "Compiled dialog: selections, defaults, saved-value mapping, limit enablement, bounds and HDR/RTX control layout passed\n";
}
